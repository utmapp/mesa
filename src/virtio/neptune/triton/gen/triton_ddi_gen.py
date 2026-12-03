#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""Generates Triton's DDI translation: the entry points which only convert
their arguments and call the host API, the conversions of the structures they
take, and the unwrapping of the handles.

    triton_ddi_gen.py --outdir DIR

writes, for the D3D10/11 DDI, tritonUnwrap.h, tritonConvert.h, tritonDdiGen.h and
the entry points of each layer as tritonDdiGen_translate.c, _workaround.c and
_winsys.c (LAYER), and for the D3D12 DDI the same with a "12" suffix.  The entry
points are written in the macros of tritonDdiMacros.h.  What cannot be described here
(creating and opening resources, shaders, queries, presentation, anything which keeps
state of its own) stays hand-written, and may still use the generated conversions.

The tables below are the whole input: handles, structures and entry points, once per
DDI (FAMILIES at the end).
"""

import argparse
import json
import os
import re

# ---------------------------------------------------------------------------
# Handles: (DDI handle type, unwrapped type) -> (driver structure, expression).
# The expression sees the driver structure as `p`.  `nullable` handles may
# carry a NULL pDrvPrivate (the runtime unbinds with one).
# ---------------------------------------------------------------------------
UNWRAPS = [
    ("D3D10DDI_HDEVICE", "ID3D11DeviceContext4", "TRITON_DEVICE_CORE", "p->pCtx", False),
    ("D3D10DDI_HDEVICE", "ID3D11Device5", "TRITON_DEVICE_CORE", "p->pDev", False),
    ("D3D10DDI_HRESOURCE", "ID3D11Buffer", "TRITON_RESOURCE_CORE", "(ID3D11Buffer *)p->pResource", True),
    ("D3D10DDI_HRESOURCE", "ID3D11Resource", "TRITON_RESOURCE_CORE", "p->pResource", True),
    ("D3D10DDI_HRENDERTARGETVIEW", "ID3D11RenderTargetView", "TRITON_RTVIEW", "p->pRTV", True),
    ("D3D10DDI_HDEPTHSTENCILVIEW", "ID3D11DepthStencilView", "TRITON_DSVIEW", "p->pDSV", True),
    ("D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView", "TRITON_SRVIEW", "p->pSRV", True),
    ("D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView", "TRITON_UAVIEW", "p->pUAV", True),
    ("D3D10DDI_HSAMPLER", "ID3D11SamplerState", "TRITON_SAMPLER", "p->pState", True),
    ("D3D10DDI_HQUERY", "ID3D11Asynchronous", "TRITON_QUERY", "(ID3D11Asynchronous *)p->pQuery", True),
    ("D3D10DDI_HQUERY", "ID3D11Predicate", "TRITON_QUERY", "(ID3D11Predicate *)p->pQuery", True),
    ("D3D10DDI_HDEPTHSTENCILSTATE", "ID3D11DepthStencilState", "TRITON_DEPTHSTENCILSTATE",
     "p->pState", True),
    ("D3D10DDI_HSHADER", "ID3D11HullShader", "TRITON_SHADER_CORE", "p->u.pHS", True),
    ("D3D10DDI_HSHADER", "ID3D11DomainShader", "TRITON_SHADER_CORE", "p->u.pDS", True),
    ("D3D10DDI_HSHADER", "ID3D11ComputeShader", "TRITON_SHADER_CORE", "p->u.pCS", True),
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
#   ("convert_many", SUFFIX, in, out, count, max)   count is first clamped to max
#   ("convert_opt", SUFFIX, in, out)        in may be NULL; out is a pointer or NULL
#   ("unwrap", HANDLE_TYPE, OUT_TYPE, in, out)
#   ("unwrap_many", HANDLE_TYPE, OUT_TYPE, in, out, count, max)   in may be NULL (unbinds);
#                                           count is first clamped to max
#   ("copy_many_or_zero", TYPE, in, out, count, max)   in may be NULL; count clamped
#   ("range", start, count, max)            slots [start, start + count) of max, start < max
#   ("invoke", OUT_TYPE, handle, method, [args])
#   ("return_invoke", OUT_TYPE, handle, method, [args])   the call's value is the entry point's
#   ("return", expression)                  the last step of an entry point with a value
#   ("convert", SUFFIX, in, out)            in is a structure passed by value
#   ("call", statement)                     a call into the hand-written driver
#   ("convert_enum", SUFFIX, in, out)       in is an enumeration passed by value
#   ("unused_all",)                         every argument
#   ("construct", PRIVATE, handle, name)    the driver structure of a new object, zeroed
#   ("convert_desc", SUFFIX, in, out)       in points to a descriptor structure
#   ("invoke_hr", OUT_TYPE, handle, method, [args])   as "invoke", keeping the result as hr
#   ("on_fail", "create_error", object)     a failed call, or no object after it: log,
#                                           and tell the runtime the creation failed
#   ("on_fail", "log")                      log a failed call
#   ("release", PRIVATE, handle, member, INTERFACE)   let go of an object's host object
#   ("prefix", OLD_STRUCT, in, out)         in points to a later revision of
#                                           OLD_STRUCT, which begins as it does;
#                                           out reads it as OLD_STRUCT.  A fifth
#                                           element names in's structure when
#                                           in is not an argument.
# ---------------------------------------------------------------------------
NO_TILED = "tiled resources are not offered (TiledResourcesTier 0)"

# ---------------------------------------------------------------------------
# Enumerations the DDI and the API number alike: the conversion is a cast,
# and an assertion for every member that the two do number it alike.  Members
# are paired by name, the DDI's prefix (D3D10_DDI_, D3D11_1DDI_, ...) against
# the API's, or as the last element says where the two spell one differently.
# type suffix -> (DDI enumeration, API enumeration, the type the DDI stores
# one as when that is not the enumeration, {DDI member: API member, or None
# for a member the API header does not name})
# ---------------------------------------------------------------------------
ENUMS = {
    "USAGE": ("D3D10_DDI_RESOURCE_USAGE", "D3D11_USAGE", "UINT", {}),
    "BLEND": ("D3D10_DDI_BLEND", "D3D11_BLEND", None, {
        "D3D10_DDI_BLEND_SRC_ALPHASAT": "D3D11_BLEND_SRC_ALPHA_SAT",
        "D3D10_DDI_BLEND_BLEND_FACTOR": "D3D11_BLEND_BLEND_FACTOR",
        "D3D10_DDI_BLEND_INVBLEND_FACTOR": "D3D11_BLEND_INV_BLEND_FACTOR",
        # The kit's d3d11.h has no name for these two; their values go to
        # the host as they are, like the rest.
        "D3D10_DDI_BLEND_ALPHA_FACTOR": None,
        "D3D10_DDI_BLEND_INVALPHA_FACTOR": None,
    }),
    "BLEND_OP": ("D3D10_DDI_BLEND_OP", "D3D11_BLEND_OP", None, {}),
    "LOGIC_OP": ("D3D11_1_DDI_LOGIC_OP", "D3D11_LOGIC_OP", None, {}),
    "COMPARISON_FUNC": ("D3D10_DDI_COMPARISON_FUNC", "D3D11_COMPARISON_FUNC", None, {}),
    "DEPTH_WRITE_MASK": ("D3D10_DDI_DEPTH_WRITE_MASK", "D3D11_DEPTH_WRITE_MASK", None, {}),
    "STENCIL_OP": ("D3D10_DDI_STENCIL_OP", "D3D11_STENCIL_OP", None, {}),
    "FILL_MODE": ("D3D10_DDI_FILL_MODE", "D3D11_FILL_MODE", None, {}),
    "CULL_MODE": ("D3D10_DDI_CULL_MODE", "D3D11_CULL_MODE", None, {}),
    "CONSERVATIVE_RASTERIZATION_MODE": (
        "D3DWDDM2_0DDI_CONSERVATIVE_RASTERIZATION_MODE",
        "D3D11_CONSERVATIVE_RASTERIZATION_MODE", None, {
            "D3DWDDM2_0DDI_CONSERVATIVE_RASTERIZATION_OFF":
                "D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF",
            "D3DWDDM2_0DDI_CONSERVATIVE_RASTERIZATION_ON":
                "D3D11_CONSERVATIVE_RASTERIZATION_MODE_ON",
        }),
    "FILTER": ("D3D10_DDI_FILTER", "D3D11_FILTER", None, {
        # A D3D10 filter which D3D11 dropped.
        "D3D10_DDI_FILTER_TEXT_1BIT": None,
    }),
    "TEXTURE_ADDRESS_MODE": ("D3D10_DDI_TEXTURE_ADDRESS_MODE", "D3D11_TEXTURE_ADDRESS_MODE",
                             None, {"D3D10_DDI_TEXTURE_ADDRESS_MIRRORONCE":
                                    "D3D11_TEXTURE_ADDRESS_MIRROR_ONCE"}),
}

NO_HOST_MEANING = "no meaning for the host"
NO_VIDEO = "video is not offered"
FLAGS12 = {
    "RESOURCE_FLAGS": ("D3D12DDI_RESOURCE_FLAGS_0003", "D3D12_RESOURCE_FLAGS", {
        "types": ("D3D12DDI_RESOURCE_FLAGS_0003", "D3D12_RESOURCE_FLAGS"),
        "alias": {
            "D3D12DDI_RESOURCE_FLAG_0003_NONE": "D3D12_RESOURCE_FLAG_NONE",
            "D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET":
                "D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET",
            "D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL":
                "D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL",
            "D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER":
                "D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER",
            "D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS":
                "D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS",
            "D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS":
                "D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS",
        },
        "dropped": {
            "D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE":
                "the API says the opposite, DENY_SHADER_RESOURCE, and only of a depth "
                "stencil: the description's conversion sets it",
            "D3D12DDI_RESOURCE_FLAG_0020_VIDEO_DECODE_REFERENCE_ONLY": NO_VIDEO,
            "D3D12DDI_RESOURCE_FLAG_0020_CONTENT_PROTECTION":
                "protected content is not offered",
            "D3D12DDI_RESOURCE_FLAG_0041_ONLY_NON_RT_DS_TEXTURE_PLACEMENT": NO_HOST_MEANING,
            "D3D12DDI_RESOURCE_FLAG_0041_ONLY_RT_DS_TEXTURE_PLACEMENT": NO_HOST_MEANING,
            "D3D12DDI_RESOURCE_FLAG_0041_4MB_ALIGNED": NO_HOST_MEANING,
            "D3D12DDI_RESOURCE_FLAG_0073_SAMPLER_FEEDBACK": "sampler feedback is not offered",
            "D3D12DDI_RESOURCE_FLAG_0080_VIDEO_ENCODE_REFERENCE_ONLY": NO_VIDEO,
            "D3D12DDI_RESOURCE_FLAG_0088_RAYTRACING_ACCELERATION_STRUCTURE":
                "raytracing is not offered",
        }}),
}

FLAGS12["DESCRIPTOR_HEAP_FLAGS"] = (
    "D3D12DDI_DESCRIPTOR_HEAP_FLAGS", "D3D12_DESCRIPTOR_HEAP_FLAGS", {
        "types": ("D3D12DDI_DESCRIPTOR_HEAP_FLAGS", "D3D12_DESCRIPTOR_HEAP_FLAGS"),
        "dropped": {"D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE":
                    "the API has no word for it: the host lets every heap be read"}})

# The host's serializer is given the flags of the first root signature
# version and the two which let a shader index the heaps.
NOT_SERIALIZED = "not given to the host's serializer"
FLAGS12["ROOT_SIGNATURE_FLAGS"] = (
    "D3D12DDI_ROOT_SIGNATURE_FLAGS", "D3D12_ROOT_SIGNATURE_FLAGS", {
        "types": ("D3D12DDI_ROOT_SIGNATURE_FLAGS", "D3D12_ROOT_SIGNATURE_FLAGS"),
        "dropped": {
            "D3D12DDI_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE": "raytracing is not offered",
            "D3D12DDI_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS": NOT_SERIALIZED,
            "D3D12DDI_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS": NOT_SERIALIZED,
        }})

ENUMS12 = {
    "ROOT_PARAMETER_TYPE": ("D3D12DDI_ROOT_PARAMETER_TYPE", "D3D12_ROOT_PARAMETER_TYPE",
                            None, {}),
    "SHADER_VISIBILITY": ("D3D12DDI_SHADER_VISIBILITY", "D3D12_SHADER_VISIBILITY", None, {}),
    "DESCRIPTOR_RANGE_TYPE": ("D3D12DDI_DESCRIPTOR_RANGE_TYPE", "D3D12_DESCRIPTOR_RANGE_TYPE",
                              None, {}),
    "DESCRIPTOR_RANGE_FLAGS": ("D3D12DDI_DESCRIPTOR_RANGE_FLAGS",
                               "D3D12_DESCRIPTOR_RANGE_FLAGS", None, {}),
    "ROOT_DESCRIPTOR_FLAGS": ("D3D12DDI_ROOT_DESCRIPTOR_FLAGS", "D3D12_ROOT_DESCRIPTOR_FLAGS",
                              None, {}),
    "STATIC_BORDER_COLOR": ("D3D12DDI_STATIC_BORDER_COLOR", "D3D12_STATIC_BORDER_COLOR",
                            None, {}),
    "DESCRIPTOR_HEAP_TYPE": ("D3D12DDI_DESCRIPTOR_HEAP_TYPE", "D3D12_DESCRIPTOR_HEAP_TYPE",
                             None, {}),
    "QUERY_HEAP_TYPE": ("D3D12DDI_QUERY_HEAP_TYPE", "D3D12_QUERY_HEAP_TYPE", None, {}),
    "RESOURCE_DIMENSION": ("D3D12DDI_RESOURCE_TYPE", "D3D12_RESOURCE_DIMENSION", None, {
        "D3D12DDI_RT_BUFFER": "D3D12_RESOURCE_DIMENSION_BUFFER",
        "D3D12DDI_RT_TEXTURE1D": "D3D12_RESOURCE_DIMENSION_TEXTURE1D",
        "D3D12DDI_RT_TEXTURE2D": "D3D12_RESOURCE_DIMENSION_TEXTURE2D",
        "D3D12DDI_RT_TEXTURE3D": "D3D12_RESOURCE_DIMENSION_TEXTURE3D",
    }),
    "BLEND": ("D3D12DDI_BLEND", "D3D12_BLEND", None, {
        "D3D12DDI_BLEND_SRC_ALPHASAT": "D3D12_BLEND_SRC_ALPHA_SAT",
        "D3D12DDI_BLEND_INVBLEND_FACTOR": "D3D12_BLEND_INV_BLEND_FACTOR",
    }),
    "BLEND_OP": ("D3D12DDI_BLEND_OP", "D3D12_BLEND_OP", None, {}),
    "LOGIC_OP": ("D3D12DDI_LOGIC_OP", "D3D12_LOGIC_OP", None, {}),
    "COMPARISON_FUNC": ("D3D12DDI_COMPARISON_FUNC", "D3D12_COMPARISON_FUNC", None, {}),
    "DEPTH_WRITE_MASK": ("D3D12DDI_DEPTH_WRITE_MASK", "D3D12_DEPTH_WRITE_MASK", None, {}),
    "STENCIL_OP": ("D3D12DDI_STENCIL_OP", "D3D12_STENCIL_OP", None, {}),
    "FILL_MODE": ("D3D12DDI_FILL_MODE", "D3D12_FILL_MODE", None, {}),
    "CULL_MODE": ("D3D12DDI_CULL_MODE", "D3D12_CULL_MODE", None, {}),
    "CONSERVATIVE_RASTERIZATION_MODE": ("D3D12DDI_CONSERVATIVE_RASTERIZATION_MODE",
                                        "D3D12_CONSERVATIVE_RASTERIZATION_MODE", None, {}),
    "FILTER": ("D3D12DDI_FILTER", "D3D12_FILTER", None, {}),
    "BUFFER_SRV_FLAGS": ("D3D12DDI_BUFFER_SRV_FLAGS", "D3D12_BUFFER_SRV_FLAGS", None, {}),
    "BUFFER_UAV_FLAGS": ("D3D12DDI_BUFFER_UAV_FLAGS", "D3D12_BUFFER_UAV_FLAGS", None, {}),
    "DSV_FLAGS": ("D3D12DDI_CREATE_DEPTH_STENCIL_VIEW_FLAGS", "D3D12_DSV_FLAGS", None, {
        "D3D12DDI_CREATE_DSV_FLAG_NONE": "D3D12_DSV_FLAG_NONE",
        "D3D12DDI_CREATE_DSV_FLAG_READ_ONLY_DEPTH": "D3D12_DSV_FLAG_READ_ONLY_DEPTH",
        "D3D12DDI_CREATE_DSV_FLAG_READ_ONLY_STENCIL": "D3D12_DSV_FLAG_READ_ONLY_STENCIL",
        # Both bits.
        "D3D12DDI_CREATE_DSV_FLAG_MASK": None,
    }),
    "TEXTURE_ADDRESS_MODE": ("D3D12DDI_TEXTURE_ADDRESS_MODE", "D3D12_TEXTURE_ADDRESS_MODE",
                             None, {"D3D12DDI_TEXTURE_ADDRESS_MODE_MIRRORONCE":
                                    "D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE"}),
}

# ---------------------------------------------------------------------------
# Conversions by table: the DDI and the API number the values differently,
# or one is a set of flags and the other one value.
# type suffix -> (the type converted from, the type converted to, how,
# [(value from, value to)], the value an unlisted one becomes or None)
#   "value"  the value equal to one listed becomes its counterpart
#   "first"  the first listed flag which is set decides
#   "bits"   every listed flag which is set sets its counterpart
# Every name is checked against the DDI description.
# ---------------------------------------------------------------------------
MAPS = {
    # The D3D10 statistics cover every stream, as the API's of those names.
    "QUERY": ("D3D10DDI_QUERY", "D3D11_QUERY", "value", [
        ("D3D10DDI_QUERY_EVENT", "D3D11_QUERY_EVENT"),
        ("D3D10DDI_QUERY_OCCLUSION", "D3D11_QUERY_OCCLUSION"),
        ("D3D10DDI_QUERY_TIMESTAMP", "D3D11_QUERY_TIMESTAMP"),
        ("D3D10DDI_QUERY_TIMESTAMPDISJOINT", "D3D11_QUERY_TIMESTAMP_DISJOINT"),
        ("D3D10DDI_QUERY_PIPELINESTATS", "D3D11_QUERY_PIPELINE_STATISTICS"),
        ("D3D11DDI_QUERY_PIPELINESTATS", "D3D11_QUERY_PIPELINE_STATISTICS"),
        ("D3D10DDI_QUERY_OCCLUSIONPREDICATE", "D3D11_QUERY_OCCLUSION_PREDICATE"),
        ("D3D10DDI_QUERY_STREAMOUTPUTSTATS", "D3D11_QUERY_SO_STATISTICS"),
        ("D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE", "D3D11_QUERY_SO_OVERFLOW_PREDICATE"),
    ] + [("D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM%d" % i,
          "D3D11_QUERY_SO_STATISTICS_STREAM%d" % i) for i in range(4)]
      + [("D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM%d" % i,
          "D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM%d" % i) for i in range(4)],
              "D3D11_QUERY_EVENT"),
    # The DDI names the kind of work a query or a flush is of by a flag.
    "CONTEXT_TYPE": ("UINT", "D3D11_CONTEXT_TYPE", "value", [
        ("D3DWDDM2_0DDI_CONTEXTTYPE_ALL", "D3D11_CONTEXT_TYPE_ALL"),
        ("D3DWDDM2_0DDI_CONTEXTTYPE_3D", "D3D11_CONTEXT_TYPE_3D"),
        ("D3DWDDM2_0DDI_CONTEXTTYPE_COMPUTE", "D3D11_CONTEXT_TYPE_COMPUTE"),
        ("D3DWDDM2_0DDI_CONTEXTTYPE_COPY", "D3D11_CONTEXT_TYPE_COPY"),
        ("D3DWDDM2_0DDI_CONTEXTTYPE_VIDEO", "D3D11_CONTEXT_TYPE_VIDEO"),
    ], "D3D11_CONTEXT_TYPE_ALL"),
    # What the host says a format can do, in the DDI's words.  Only the bits
    # which mean the same on both sides: for a depth or typeless format the
    # API's target and multisample bits are of depth targets and the DDI's of
    # colour ones, and the caller derives those (tritonCheckFormatSupport).
    "FORMAT_SUPPORT": ("UINT", "UINT", "bits", [
        ("D3D11_FORMAT_SUPPORT_SHADER_SAMPLE", "D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE"),
        ("D3D11_FORMAT_SUPPORT_RENDER_TARGET", "D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET"),
        ("D3D11_FORMAT_SUPPORT_BLENDABLE", "D3D10_DDI_FORMAT_SUPPORT_BLENDABLE"),
        ("D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER", "D3D11_1DDI_FORMAT_SUPPORT_VERTEX_BUFFER"),
        ("D3D11_FORMAT_SUPPORT_SHADER_GATHER", "D3D11_1DDI_FORMAT_SUPPORT_SHADER_GATHER"),
        ("D3D11_FORMAT_SUPPORT_BUFFER", "D3D11_1DDI_FORMAT_SUPPORT_BUFFER"),
    ], None),
    "FORMAT_SUPPORT2": ("UINT", "UINT", "bits", [
        ("D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD", "D3DWDDM2_0DDI_FORMAT_SUPPORT_UAV_READS"),
        ("D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE", "D3D11_1DDI_FORMAT_SUPPORT_UAV_WRITES"),
        ("D3D11_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP",
         "D3D11_1DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP"),
    ], None),
}

MAPS12 = {
    # The API has an UNKNOWN before the DDI's first.
    "CPU_PAGE_PROPERTY": ("D3D12DDI_CPU_PAGE_PROPERTY", "D3D12_CPU_PAGE_PROPERTY", "value", [
        ("D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE", "D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE"),
        ("D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE", "D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE"),
        ("D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK", "D3D12_CPU_PAGE_PROPERTY_WRITE_BACK"),
    ], "D3D12_CPU_PAGE_PROPERTY_UNKNOWN"),
    "MEMORY_POOL": ("D3D12DDI_MEMORY_POOL", "D3D12_MEMORY_POOL", "value", [
        ("D3D12DDI_MEMORY_POOL_L0", "D3D12_MEMORY_POOL_L0"),
        ("D3D12DDI_MEMORY_POOL_L1", "D3D12_MEMORY_POOL_L1"),
    ], "D3D12_MEMORY_POOL_UNKNOWN"),
    # A queue for 3D work takes compute and copy work too and says all
    # three: 3D is asked first.  The host hangs when 3D work goes to a
    # compute queue.
    "COMMAND_LIST_TYPE": ("D3D12DDI_COMMAND_QUEUE_FLAGS", "D3D12_COMMAND_LIST_TYPE", "first", [
        ("D3D12DDI_COMMAND_QUEUE_FLAG_3D", "D3D12_COMMAND_LIST_TYPE_DIRECT"),
        ("D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE", "D3D12_COMMAND_LIST_TYPE_COMPUTE"),
        ("D3D12DDI_COMMAND_QUEUE_FLAG_COPY", "D3D12_COMMAND_LIST_TYPE_COPY"),
    ], "D3D12_COMMAND_LIST_TYPE_DIRECT"),
}

# ---------------------------------------------------------------------------
# Descriptor structures.  A member of the API's structure takes the DDI
# member of its name ("rename" says another), converted as its type asks: a
# scalar is copied, an enumeration goes through its conversion above, a
# structure through its own, an array member by member.  "override" gives a
# member an expression of `in` instead.  Every member of the DDI's structure
# which no member of the API's takes is in "dropped" with the reason; one in
# neither fails the generation.  "after" is C which adjusts `out` once the
# members are set.
# type suffix -> {...}; a structure another holds comes before it.
# ---------------------------------------------------------------------------
# The DDI can turn the stencil of one face off, the API cannot: a face which
# is off never fails and keeps what is there.
def face_off(api, face, enable):
    return ["if (in->StencilEnable && !in->%s) {" % enable,
            "    out->%s.StencilFailOp = out->%s.StencilDepthFailOp =" % (face, face),
            "        out->%s.StencilPassOp = %s_STENCIL_OP_KEEP;" % (face, api),
            "    out->%s.StencilFunc = %s_COMPARISON_%sALWAYS;"
            % (face, api, "FUNC_" if api == "D3D12" else ""),
            "}"]


LIBRARY_REFERENCE = ("a library holds no compiled state: the shader is made "
                     "from its bytecode")

# A sampler's: the API takes 1 to 16 and the runtime hands on what the
# application gave where the filter does not read it.
MAX_ANISOTROPY = {"MaxAnisotropy": "in->MaxAnisotropy < 1 ? 1 : "
                                   "in->MaxAnisotropy > 16 ? 16 : in->MaxAnisotropy"}

DESCS = {
    "RENDER_TARGET_BLEND_DESC1": {"ddi": "D3D11_1_DDI_RENDER_TARGET_BLEND_DESC",
                                  "api": "D3D11_RENDER_TARGET_BLEND_DESC1"},
    "BLEND_DESC1": {"ddi": "D3D11_1_DDI_BLEND_DESC", "api": "D3D11_BLEND_DESC1"},
    "DEPTH_STENCILOP_DESC": {"ddi": "D3D10_DDI_DEPTH_STENCILOP_DESC",
                             "api": "D3D11_DEPTH_STENCILOP_DESC"},
    "DEPTH_STENCIL_DESC": {
        "ddi": "D3D10_DDI_DEPTH_STENCIL_DESC", "api": "D3D11_DEPTH_STENCIL_DESC",
        "dropped": {"FrontEnable": "read below", "BackEnable": "read below"},
        "after": face_off("D3D11", "FrontFace", "FrontEnable") +
                 face_off("D3D11", "BackFace", "BackEnable")},
    "RASTERIZER_DESC2": {
        "ddi": "D3DWDDM2_0DDI_RASTERIZER_DESC", "api": "D3D11_RASTERIZER_DESC2",
        "rename": {"ConservativeRaster": "ConservativeRasterizationMode"}},
    "SAMPLER_DESC": {
        "ddi": "D3D10_DDI_SAMPLER_DESC", "api": "D3D11_SAMPLER_DESC",
        "override": MAX_ANISOTROPY},
}

# The descriptions of a resource, one per dimension, from the one structure
# the DDI creates every resource with.  The size is that of the first mip.
def mip0(member):
    return "in->pMipInfoList ? in->pMipInfoList[0].%s : 0" % member


RESOURCE_FLAGS11 = {"Usage": ("convert", "USAGE", "Usage"),
                    "BindFlags": ("convert", "RESOURCE_BIND", "BindFlags"),
                    "CPUAccessFlags": ("convert", "CPU_ACCESS", "MapFlags"),
                    "MiscFlags": ("convert", "RESOURCE_MISC", "MiscFlags")}
NOT_OF_DESC = {"pInitialDataUP": "the creation is given the initial data beside this",
               "ResourceDimension": "the caller chose this conversion by it",
               "pPrimaryDesc": "the creation of a primary reads it",
               "DecoderBufferType": NO_VIDEO,
               "TextureLayout": "the host lays its textures out itself"}
NOT_A_BUFFER = "of a buffer"
NO_SAMPLES = "a texture of this dimension is not multisampled"


def resource_desc(api, override, unused):
    return {"ddi": "D3D11DDIARG_CREATERESOURCE", "api": api,
            "override": dict(RESOURCE_FLAGS11, **override),
            "dropped": dict(NOT_OF_DESC, **unused)}


# The DDI's one flag of a query is the API's of the same meaning.
DESCS["QUERY_DESC1"] = {
    "ddi": "D3DWDDM2_0DDIARG_CREATEQUERY", "api": "D3D11_QUERY_DESC1",
    "override": {"MiscFlags": "in->MiscFlags & D3D10DDI_QUERY_MISCFLAG_PREDICATEHINT ? "
                              "D3D11_QUERY_MISC_PREDICATEHINT : 0",
                 "ContextType": ("convert", "CONTEXT_TYPE", "ContextType")}}

DESCS.update({
    "BUFFER_DESC": resource_desc(
        "D3D11_BUFFER_DESC",
        # A buffer's width is its size in bytes.
        {"ByteWidth": mip0("TexelWidth"), "StructureByteStride": "in->ByteStride"},
        {"Format": "a buffer has none", "SampleDesc": "a buffer has none",
         "MipLevels": "a buffer has none", "ArraySize": "a buffer has none"}),
    "TEXTURE1D_DESC": resource_desc(
        "D3D11_TEXTURE1D_DESC", {"Width": mip0("TexelWidth")},
        {"SampleDesc": NO_SAMPLES, "ByteStride": NOT_A_BUFFER}),
    "TEXTURE2D_DESC": resource_desc(
        "D3D11_TEXTURE2D_DESC",
        {"Width": mip0("TexelWidth"), "Height": mip0("TexelHeight")},
        {"ByteStride": NOT_A_BUFFER}),
    "TEXTURE3D_DESC": resource_desc(
        "D3D11_TEXTURE3D_DESC",
        {"Width": mip0("TexelWidth"), "Height": mip0("TexelHeight"),
         "Depth": mip0("TexelDepth")},
        {"SampleDesc": NO_SAMPLES, "ArraySize": "a volume is not an array",
         "ByteStride": NOT_A_BUFFER}),
})
# A cube is a 2D array which says it is one; six faces when the runtime
# gives no count.
DESCS["TEXTURECUBE_DESC"] = dict(
    resource_desc("D3D11_TEXTURE2D_DESC",
                  {"Width": mip0("TexelWidth"), "Height": mip0("TexelHeight"),
                   "ArraySize": "in->ArraySize ? in->ArraySize : 6"},
                  {"ByteStride": NOT_A_BUFFER}),
    after=["out->MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;"])

BUFFER12 = "in->ResourceType == D3D12DDI_RT_BUFFER"

ONE_NODE = "0"      # one adapter behind the device

# Structures the DDI and the API lay out alike, of which arrays are handed
# on by a cast: an assertion that they are the same size, and the generation
# fails unless their members are the same.
CASTS12 = [("D3D12DDI_SAMPLE_POSITION", "D3D12_SAMPLE_POSITION"),
           ("D3D12DDI_CPU_DESCRIPTOR_HANDLE", "D3D12_CPU_DESCRIPTOR_HANDLE"),
           ("D3D12DDI_VIEWPORT", "D3D12_VIEWPORT")]

DESCS12 = {
    # The parts of a root signature.  A parameter is one of three by its
    # type, and its table points into an array the creation lays out
    # (tritonPipeline12.c).
    "DESCRIPTOR_RANGE1": {"ddi": "D3D12DDI_DESCRIPTOR_RANGE_0013",
                          "api": "D3D12_DESCRIPTOR_RANGE1"},
    "ROOT_CONSTANTS": {"ddi": "D3D12DDI_ROOT_CONSTANTS", "api": "D3D12_ROOT_CONSTANTS"},
    "ROOT_DESCRIPTOR1": {"ddi": "D3D12DDI_ROOT_DESCRIPTOR_0013",
                         "api": "D3D12_ROOT_DESCRIPTOR1"},
    "STATIC_SAMPLER_DESC": {"ddi": "D3D12DDI_STATIC_SAMPLER",
                            "api": "D3D12_STATIC_SAMPLER_DESC",
                            "override": MAX_ANISOTROPY},
    # Every heap is a custom heap of the host's: the DDI gives the pool and
    # the page property the runtime worked out of the application's type.
    "HEAP_PROPERTIES": {
        "ddi": "D3D12DDIARG_CREATEHEAP_0001", "api": "D3D12_HEAP_PROPERTIES",
        "rename": {"MemoryPoolPreference": "MemoryPool"},
        "override": {"Type": "D3D12_HEAP_TYPE_CUSTOM", "CreationNodeMask": ONE_NODE,
                     "VisibleNodeMask": ONE_NODE},
        "dropped": {"ByteSize": "the heap's description takes it",
                    "Alignment": "the heap's description takes it",
                    "Flags": "the heap's description takes them",
                    "CreationNodeMask": "one adapter behind the device",
                    "VisibleNodeMask": "one adapter behind the device"}},
    # D3D12DDI_RECT and D3D12_RECT are both RECT.
    "DISCARD_REGION": {"ddi": "D3D12DDIARG_DISCARD_RESOURCE_0003",
                       "api": "D3D12_DISCARD_REGION",
                       "override": {"pRects": "in->pRects"}},
    "QUERY_HEAP_DESC": {"ddi": "D3D12DDIARG_CREATE_QUERY_HEAP_0001",
                        "api": "D3D12_QUERY_HEAP_DESC", "override": {"NodeMask": ONE_NODE},
                        "dropped": {"NodeMask": "one adapter behind the device"}},
    "DESCRIPTOR_HEAP_DESC": {"ddi": "D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001",
                             "api": "D3D12_DESCRIPTOR_HEAP_DESC",
                             "override": {"NodeMask": ONE_NODE},
                             "dropped": {"NodeMask": "one adapter behind the device"}},
    # A buffer is one row of bytes whatever the runtime left in the members
    # it does not read for one, and no texture has a zero extent or no
    # sample.  The host lays a texture out itself unless the runtime asks
    # for rows: the two 64 KB tiled layouts are a reserved resource's, whose
    # creation gives the host's description that layout itself.
    "RESOURCE_DESC": {
        "ddi": "D3D12DDIARG_CREATERESOURCE_0003", "api": "D3D12_RESOURCE_DESC",
        "override": {
            "Dimension": ("convert", "RESOURCE_DIMENSION", "ResourceType"),
            "Alignment": "0",
            "Height": BUFFER12 + " || !in->Height ? 1 : in->Height",
            "DepthOrArraySize": BUFFER12 + " || !in->DepthOrArraySize ? 1 : "
                                "in->DepthOrArraySize",
            "MipLevels": BUFFER12 + " ? 1 : in->MipLevels",
            "Format": BUFFER12 + " ? DXGI_FORMAT_UNKNOWN : in->Format",
            "Layout": BUFFER12 + " || in->Layout == D3D12DDI_TL_ROW_MAJOR ? "
                      "D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN",
            "Flags": ("convert", "RESOURCE_FLAGS", "Flags"),
        },
        "dropped": {
            "ReuseBufferGPUVA": "the host places its buffers itself",
            "InitialResourceState": "the creation is given the state beside this",
            "pRowMajorLayout": "the host lays its textures out itself",
        },
        "after": [
            "if (!out->SampleDesc.Count)",
            "    out->SampleDesc.Count = 1;",
            "if ((in->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) &&",
            "    !(in->Flags & D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE))",
            "    out->Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;",
        ]},
    "RENDER_TARGET_BLEND_DESC": {"ddi": "D3D12DDI_RENDER_TARGET_BLEND_DESC",
                                 "api": "D3D12_RENDER_TARGET_BLEND_DESC"},
    "BLEND_DESC": {"ddi": "D3D12DDI_BLEND_DESC_0010", "api": "D3D12_BLEND_DESC",
                   "dropped": {"LibraryReference": LIBRARY_REFERENCE}},
    "DEPTH_STENCILOP_DESC": {"ddi": "D3D12DDI_DEPTH_STENCILOP_DESC",
                             "api": "D3D12_DEPTH_STENCILOP_DESC"},
    "DEPTH_STENCIL_DESC": {
        "ddi": "D3D12DDI_DEPTH_STENCIL_DESC_0025", "api": "D3D12_DEPTH_STENCIL_DESC",
        "dropped": {"FrontEnable": "the API's StencilEnable is for both faces",
                    "BackEnable": "the API's StencilEnable is for both faces",
                    "LibraryReference": LIBRARY_REFERENCE,
                    "DepthBoundsTestEnable": "the pipeline's creation reads it"}},
    "RASTERIZER_DESC": {
        "ddi": "D3D12DDI_RASTERIZER_DESC_0010", "api": "D3D12_RASTERIZER_DESC",
        "rename": {"ConservativeRaster": "ConservativeRasterizationMode"},
        "dropped": {"ScissorEnable": "a D3D12 pipeline always scissors",
                    "LibraryReference": LIBRARY_REFERENCE}},
    "SAMPLER_DESC": {"ddi": "D3D12DDI_SAMPLER_DESC", "api": "D3D12_SAMPLER_DESC",
                     "override": MAX_ANISOTROPY},
}

# ---------------------------------------------------------------------------
# View descriptions.  The DDI names the dimension of the resource and has one
# member of a union per dimension; the API names the dimension of the view
# and has one member per that.  Which view a resource's dimension makes
# depends on the resource (an array, multisampled), so a conversion takes
# what "params" declares besides the two structures, and an arm's condition
# is C over them and `in`.
#
# An arm: (the DDI's dimension, condition or None, the API's dimension, the
# API's member, the DDI's member, {API member's field: the DDI member's
# field, or None for one left zero}, [the DDI member's fields this view has
# no use for]).  A field of the API's member takes the DDI's of its name
# unless the map says otherwise; one with no source, and one of the DDI's
# which goes nowhere and is not listed, fail the generation.  The arms of
# one dimension are tried in order, and its last has no condition.
# "default" is the dimension an unknown one is read as; without it the
# conversion returns FALSE for one.
# ---------------------------------------------------------------------------
def view_arms(dims, array1, array2, ms, cube_array=None, kind="RTV", plane=True, api12=False):
    """The arms the four view kinds share.  kind: RTV, DSV, UAV or SRV."""
    D = dims
    srv = kind == "SRV"
    slices = ["FirstArraySlice", "ArraySize"]
    arms = []
    arms += [(D["1D"], array1, "TEXTURE1DARRAY", "Texture1DArray", "Tex1D", {}, []),
             (D["1D"], None, "TEXTURE1D", "Texture1D", "Tex1D", {}, slices)]
    lod = ["ResourceMinLODClamp"] if srv and api12 else []
    mips = (["MostDetailedMip", "MipLevels"] if srv else ["MipSlice"])
    planes = ["PlaneSlice"] if plane else []
    if ms:
        arms += [(D["2D"], "(%s) && (%s)" % (ms, array2), "TEXTURE2DMSARRAY",
                  "Texture2DMSArray", "Tex2D", {}, mips + planes + lod),
                 (D["2D"], ms, "TEXTURE2DMS", "Texture2DMS", "Tex2D",
                  {"UnusedField_NothingToDefine": None}, mips + planes + lod + slices)]
    arms += [(D["2D"], array2, "TEXTURE2DARRAY", "Texture2DArray", "Tex2D", {}, []),
             (D["2D"], None, "TEXTURE2D", "Texture2D", "Tex2D", {}, slices)]
    if kind != "DSV":
        arms += [(D["3D"], None, "TEXTURE3D", "Texture3D", "Tex3D",
                  {} if srv else {"FirstWSlice": "FirstW"}, [])]
    if srv:
        arms += [(D["CUBE"], cube_array, "TEXTURECUBEARRAY", "TextureCubeArray", "TexCube",
                  {}, []),
                 (D["CUBE"], None, "TEXTURECUBE", "TextureCube", "TexCube", {},
                  ["First2DArrayFace", "NumCubes"])]
    elif kind != "UAV":
        # There is no cube view of these kinds: the faces are array slices.
        arms += [(D["CUBE"], None, "TEXTURE2DARRAY", "Texture2DArray", "TexCube",
                  {"PlaneSlice": None} if plane else {}, [])]
    return arms


DIMS11 = {"1D": "D3D10DDIRESOURCE_TEXTURE1D", "2D": "D3D10DDIRESOURCE_TEXTURE2D",
          "3D": "D3D10DDIRESOURCE_TEXTURE3D", "CUBE": "D3D10DDIRESOURCE_TEXTURECUBE"}
VIEW_PARAMS11 = "UINT ArraySize, UINT SampleCount"
ARRAY11, MS11 = "ArraySize > 1", "SampleCount > 1"

VIEWS = {
    "RENDER_TARGET_VIEW_DESC1": {
        "ddi": "D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW",
        "api": "D3D11_RENDER_TARGET_VIEW_DESC1", "dim": "D3D11_RTV_DIMENSION_",
        "params": VIEW_PARAMS11,
        "arms": [("D3D10DDIRESOURCE_BUFFER", None, "BUFFER", "Buffer", "Buffer", {}, [])] +
                view_arms(DIMS11, ARRAY11, ARRAY11, MS11)},
    "SHADER_RESOURCE_VIEW_DESC1": {
        "ddi": "D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW",
        "api": "D3D11_SHADER_RESOURCE_VIEW_DESC1", "dim": "D3D11_SRV_DIMENSION_",
        "params": VIEW_PARAMS11,
        "arms": [("D3D10DDIRESOURCE_BUFFER", None, "BUFFER", "Buffer", "Buffer", {}, []),
                 ("D3D11DDIRESOURCE_BUFFEREX", None, "BUFFEREX", "BufferEx", "BufferEx",
                  {}, [])] +
                view_arms(DIMS11, ARRAY11, ARRAY11, MS11, "ArraySize > 6", kind="SRV")},
    "DEPTH_STENCIL_VIEW_DESC": {
        "ddi": "D3D11DDIARG_CREATEDEPTHSTENCILVIEW",
        "api": "D3D11_DEPTH_STENCIL_VIEW_DESC", "dim": "D3D11_DSV_DIMENSION_",
        "params": VIEW_PARAMS11,
        "arms": view_arms(DIMS11, ARRAY11, ARRAY11, MS11, kind="DSV", plane=False)},
    "UNORDERED_ACCESS_VIEW_DESC1": {
        "ddi": "D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW",
        "api": "D3D11_UNORDERED_ACCESS_VIEW_DESC1", "dim": "D3D11_UAV_DIMENSION_",
        "params": VIEW_PARAMS11,
        # The runtime names a raw or structured buffer by either dimension.
        # There is no cube UAV and no cube member: a cube's faces are the 2D
        # array they are.  A dimension without an arm is refused.
        "arms": [("D3D10DDIRESOURCE_BUFFER", None, "BUFFER", "Buffer", "Buffer", {}, []),
                 ("D3D11DDIRESOURCE_BUFFEREX", None, "BUFFER", "Buffer", "Buffer", {}, [])] +
                view_arms(DIMS11, ARRAY11, ARRAY11, None, kind="UAV") +
                [(DIMS11["CUBE"], None, "TEXTURE2DARRAY", "Texture2DArray", "Tex2D", {}, [])]},
}

# D3D12: whether a view is an array view is asked of the resource, or of the
# view's own range when there is none (a null view): triton12ArrayView in translate/tritonCore12.h.
DIMS12 = {"1D": "D3D12DDI_RD_TEXTURE1D", "2D": "D3D12DDI_RD_TEXTURE2D",
          "3D": "D3D12DDI_RD_TEXTURE3D", "CUBE": "D3D12DDI_RD_TEXTURECUBE"}
VIEW_PARAMS12 = "const TRITON12_RESOURCE_CORE *r"
ARRAY12_1 = "triton12ArrayView(r, in->Tex1D.ArraySize, in->Tex1D.FirstArraySlice)"
ARRAY12_2 = "triton12ArrayView(r, in->Tex2D.ArraySize, in->Tex2D.FirstArraySlice)"
CUBES12 = "triton12CubeArrayView(r, in->TexCube.NumCubes, in->TexCube.First2DArrayFace)"
MS12 = "r && r->Desc.SampleDesc.Count > 1"

VIEWS12 = {
    "RENDER_TARGET_VIEW_DESC": {
        "ddi": "D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002",
        "api": "D3D12_RENDER_TARGET_VIEW_DESC", "dim": "D3D12_RTV_DIMENSION_",
        "params": VIEW_PARAMS12, "default": DIMS12["2D"],
        "arms": [("D3D12DDI_RD_BUFFER", None, "BUFFER", "Buffer", "Buffer", {}, [])] +
                view_arms(DIMS12, ARRAY12_1, ARRAY12_2, MS12)},
    "SHADER_RESOURCE_VIEW_DESC": {
        "ddi": "D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002",
        "api": "D3D12_SHADER_RESOURCE_VIEW_DESC", "dim": "D3D12_SRV_DIMENSION_",
        "params": VIEW_PARAMS12, "default": DIMS12["2D"],
        "arms": [("D3D12DDI_RD_BUFFER", None, "BUFFER", "Buffer", "Buffer", {}, [])] +
                view_arms(DIMS12, ARRAY12_1, ARRAY12_2, MS12, CUBES12, kind="SRV",
                          api12=True)},
    "DEPTH_STENCIL_VIEW_DESC": {
        "ddi": "D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW",
        "api": "D3D12_DEPTH_STENCIL_VIEW_DESC", "dim": "D3D12_DSV_DIMENSION_",
        "params": VIEW_PARAMS12, "default": DIMS12["2D"],
        "arms": view_arms(DIMS12, ARRAY12_1, ARRAY12_2, MS12, kind="DSV", plane=False)},
    "UNORDERED_ACCESS_VIEW_DESC": {
        "ddi": "D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002",
        "api": "D3D12_UNORDERED_ACCESS_VIEW_DESC", "dim": "D3D12_UAV_DIMENSION_",
        "params": VIEW_PARAMS12, "default": DIMS12["2D"],
        # The counter is a second resource of the call, not of the description.
        "arms": [("D3D12DDI_RD_BUFFER", None, "BUFFER", "Buffer", "Buffer", {},
                  ["hDrvCounterResource"])] +
                view_arms(DIMS12, ARRAY12_1, ARRAY12_2, None, kind="UAV")},
}

# ---------------------------------------------------------------------------
# Flag sets, converted bit by bit: the DDI and the API do not always give a
# flag the same bit (D3D11_DDI_BIND_UNORDERED_ACCESS is 0x100,
# D3D11_BIND_UNORDERED_ACCESS 0x80; 0x80 is the DDI's BIND_PRESENT).  Members
# are paired by name as above, or by "alias"; a DDI member with no API
# counterpart, or one the host is not to be given, is in "dropped" with the
# reason, and "masks" are the members which name several bits.  A member in
# none of them fails the generation.
# type suffix -> (DDI enumeration, API enumeration, {...})
# ---------------------------------------------------------------------------
FLAGS = {
    "RESOURCE_BIND": ("D3D10_DDI_RESOURCE_BIND_FLAG", "D3D11_BIND_FLAG", {
        "masks": ["D3D10_DDI_BIND_PIPELINE_MASK", "D3D10_DDI_BIND_MASK",
                  "D3D11_DDI_BIND_PIPELINE_MASK", "D3D11_DDI_BIND_MASK"],
        "dropped": {
            "D3D10_DDI_BIND_PRESENT": "a back buffer: RENDER_TARGET covers what the host needs",
            "D3D11_DDI_BIND_CAPTURE": NO_HOST_MEANING,
        }}),
    "RESOURCE_MISC": ("D3D10_DDI_RESOURCE_MISC_FLAG", "D3D11_RESOURCE_MISC_FLAG", {
        "alias": {"D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP": "D3D11_RESOURCE_MISC_GENERATE_MIPS"},
        "dropped": {
            "D3D10_DDI_RESOURCE_MISC_DISCARD_ON_PRESENT": NO_HOST_MEANING,
            "D3D10_DDI_RESOURCE_MISC_REMOTE": NO_HOST_MEANING,
            "D3D11_1DDI_RESOURCE_MISC_RESTRICTED_CONTENT": "protected content is not offered",
            "D3D11_1DDI_RESOURCE_MISC_RESTRICT_SHARED_RESOURCE_DRIVER":
                "protected content is not offered",
            "D3DWDDM1_3DDI_RESOURCE_MISC_CROSS_ADAPTER": NO_HOST_MEANING,
            "D3DWDDM1_3DDI_RESOURCE_MISC_TILED": NO_TILED,
            "D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL": NO_TILED,
            "D3DWDDM2_0DDI_RESOURCE_MISC_HW_PROTECTED": "protected content is not offered",
            "D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE": NO_HOST_MEANING,
            "D3DWDDM2_0DDI_RESOURCE_MISC_CONTAINS_HW_PROTECTED":
                "protected content is not offered",
            "D3DWDDM3_2DDI_RESOURCE_MISC_NO_SHADER_ACCESS": NO_HOST_MEANING,
            "D3DWDDM2_5DDI_RESOURCE_MISC_PHYSICALLY_CONTIGUOUS": NO_HOST_MEANING,
        }}),
    # The DDI's map flags of a resource are the API's CPU access flags.
    "CPU_ACCESS": ("D3D10_DDI_CPU_ACCESS", "D3D11_CPU_ACCESS_FLAG", {
        "masks": ["D3D10_DDI_CPU_ACCESS_MASK"]}),
}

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
      ("call", "tritonMarkWrittenRtv(hDevice, hRenderTargetView)"),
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
      ("call", "tritonMarkWrittenUav(hDevice, hUnorderedAccessView)"),
      ("invoke", CTX, "hDevice", "ClearUnorderedAccessViewUint", ["View", "Values"])]),

    ("ClearUAVFloat",
     [HDEV, "hUnorderedAccessView",
      "Values"],
     [("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "hUnorderedAccessView", "View"),
      ("call", "tritonMarkWrittenUav(hDevice, hUnorderedAccessView)"),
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
      ("call", "tritonMarkWrittenSrv(hDevice, hShaderResourceView)"),
      ("invoke", CTX, "hDevice", "GenerateMips", ["View"])]),

    ("CsSetUAVs",
     [HDEV, "StartSlot", "NumViews",
      "phViews",
      "pUAVInitialCounts"],
     [("range", "StartSlot", "NumViews", "D3D11_1_UAV_SLOT_COUNT"),
      ("unwrap_many", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "phViews", "Views", "NumViews", "D3D11_1_UAV_SLOT_COUNT"),
      # Written by the dispatches which follow, as far as the next flush
      # takes what was written.
      ("call", "tritonMarkWrittenUavs(hDevice, phViews, NumViews)"),
      ("invoke", CTX, "hDevice", "CSSetUnorderedAccessViews",
       ["StartSlot", "NumViews", "Views", "pUAVInitialCounts"])]),

    ("ResourceUpdateSubresourceUP_11_1",
     [HDEV, "hDstResource", "DstSubresource",
      "pDstBox", "pSysMemUP",
      "RowPitch", "DepthPitch", "CopyFlags"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("convert_opt", "BOX", "pDstBox", "DstBox"),
      ("call", "tritonMarkWrittenResource(hDevice, hDstResource)"),
      ("invoke", CTX, "hDevice", "UpdateSubresource1",
       ["Dst", "DstSubresource", "DstBox", "pSysMemUP", "RowPitch", "DepthPitch",
        COPY_FLAGS])]),

    ("ResourceCopy",
     [HDEV, "hDstResource", "hSrcResource"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("call", "tritonMarkWrittenResource(hDevice, hDstResource)"),
      ("invoke", CTX, "hDevice", "CopyResource", ["Dst", "Src"])]),

    ("ResourceCopyRegion_11_1",
     [HDEV, "hDstResource", "DstSubresource",
      "DstX", "DstY", "DstZ",
      "hSrcResource", "SrcSubresource",
      "pSrcBox", "CopyFlags"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("convert_opt", "BOX", "pSrcBox", "SrcBox"),
      ("call", "tritonMarkWrittenResource(hDevice, hDstResource)"),
      ("invoke", CTX, "hDevice", "CopySubresourceRegion1",
       ["Dst", "DstSubresource", "DstX", "DstY", "DstZ", "Src", "SrcSubresource",
        "SrcBox", COPY_FLAGS])]),

    ("ResourceResolveSubresource",
     [HDEV, "hDstResource", "DstSubresource",
      "hSrcResource", "SrcSubresource",
      "ResolveFormat"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("call", "tritonMarkWrittenResource(hDevice, hDstResource)"),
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
    # The domain shader is remembered for the geometry shader made of it
    # when stream output is bound with none (tritonShader.c).
    ("DsSetShader",
     [HDEV, "hShader"],
     [("call", "TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate"),
      ("call", "pD->pCurrentDS = (PTRITON_SHADER)hShader.pDrvPrivate"),
      ("unwrap", "D3D10DDI_HSHADER", "ID3D11DomainShader", "hShader", "Shader"),
      ("invoke", CTX, "hDevice", "DSSetShader", ["Shader", "NULL", "0"]),
      ("call", "tritonBindSoOnlyGS(pD)")]),

    ("ResourceUnmap",
     [HDEV, "hResource", "Subresource"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hResource", "Resource"),
      ("skip_if", "!Resource", "A resource the host never made has nothing mapped."),
      ("invoke", CTX, "hDevice", "Unmap", ["Resource", "Subresource"])]),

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

# ---------------------------------------------------------------------------
# Objects.  The size of an object's driver structure does not depend on what
# it is created with; one whose creation is a conversion and one call, and
# whose destruction is letting go of the host object, has both here.
# ---------------------------------------------------------------------------
def size_of(name, private):
    return (name, None, [("unused_all",), ("return", "sizeof(%s)" % private)])


DEV = "ID3D11Device5"
FUNCS += [
    size_of("CalcPrivateResourceSize", "TRITON_RESOURCE"),
    size_of("CalcPrivateOpenedResourceSize", "TRITON_RESOURCE"),
    size_of("CalcPrivateSRVSize_WDDM2_0", "TRITON_SRVIEW"),
    size_of("CalcPrivateRenderTargetViewSize_WDDM2_0", "TRITON_RTVIEW"),
    size_of("CalcPrivateDSVSize", "TRITON_DSVIEW"),
    size_of("CalcPrivateUAVSize_WDDM2_0", "TRITON_UAVIEW"),
    size_of("CalcPrivateElementLayoutSize", "TRITON_ELEMENTLAYOUT"),
    size_of("CalcPrivateShaderSize", "TRITON_SHADER"),
    size_of("CalcPrivateTessellationShaderSize", "TRITON_SHADER"),
    size_of("CalcPrivateGSWithSOSize", "TRITON_SHADER"),
    size_of("CalcPrivateQuerySize_WDDM2_0", "TRITON_QUERY"),
    size_of("CalcPrivateBlendStateSize", "TRITON_BLENDSTATE"),
    size_of("CalcPrivateDepthStencilStateSize", "TRITON_DEPTHSTENCILSTATE"),
    size_of("CalcPrivateRasterizerStateSize_WDDM2_0", "TRITON_RASTERIZERSTATE"),
    size_of("CalcPrivateSamplerSize", "TRITON_SAMPLER"),

    # Shader cache sessions.  The runtime drives them only when the driver
    # asks for a cache of the runtime's (D3DWDDM2_2DDICAPS_SHADERCACHE, which
    # is answered FALSE: the host compiles the shaders and keeps its own
    # caches), but the slots are called all the same.  The size is the
    # smallest which is not zero.
    ("CalcPrivateShaderCacheSessionSize", None,
     [("unused_all",), ("return", "sizeof(void *)")]),
    ("CreateShaderCacheSession", None, [("unused_all",)]),
    ("DestroyShaderCacheSession", None, [("unused_all",)]),
    ("SetShaderCacheSession", None, [("unused_all",)]),

    # Its destruction is by hand: the device remembers the bound one.
    ("CreateBlendState", [HDEV, "pDesc", "hState", "hRTState"],
     [("unused", "hRTState"), ("construct", "TRITON_BLENDSTATE", "hState", "s"),
      ("convert_desc", "BLEND_DESC1", "pDesc", "Desc"),
      ("invoke_hr", DEV, HDEV, "CreateBlendState1", ["&Desc", "&s->pState"]),
      ("on_fail", "create_error", "s->pState")]),

    ("CreateDepthStencilState", [HDEV, "pDesc", "hState", "hRTState"],
     [("unused", "hRTState"), ("construct", "TRITON_DEPTHSTENCILSTATE", "hState", "s"),
      ("convert_desc", "DEPTH_STENCIL_DESC", "pDesc", "Desc"),
      ("invoke_hr", DEV, HDEV, "CreateDepthStencilState", ["&Desc", "&s->pState"]),
      ("on_fail", "create_error", "s->pState")]),
    ("DestroyDepthStencilState", [HDEV, "hState"],
     [("unused", "hDevice"),
      ("release", "TRITON_DEPTHSTENCILSTATE", "hState", "pState", "ID3D11DepthStencilState")]),

    ("CreateRasterizerState_WDDM2_0", [HDEV, "pDesc", "hState", "hRTState"],
     [("unused", "hRTState"), ("construct", "TRITON_RASTERIZERSTATE", "hState", "s"),
      # The forced sample count decides whether a pixel shader bound with
      # this state has its coverage input patched.
      ("call", "s->ForcedSampleCount = pDesc->ForcedSampleCount"),
      ("convert_desc", "RASTERIZER_DESC2", "pDesc", "Desc"),
      ("invoke_hr", DEV, HDEV, "CreateRasterizerState2", ["&Desc", "&s->pState"]),
      ("on_fail", "create_error", "s->pState")]),
    ("DestroyRasterizerState", [HDEV, "hState"],
     [("unused", "hDevice"),
      ("release", "TRITON_RASTERIZERSTATE", "hState", "pState", "ID3D11RasterizerState2")]),

    ("CreateSampler", [HDEV, "pDesc", "hSampler", "hRTSampler"],
     [("unused", "hRTSampler"), ("construct", "TRITON_SAMPLER", "hSampler", "s"),
      ("convert_desc", "SAMPLER_DESC", "pDesc", "Desc"),
      ("invoke_hr", DEV, HDEV, "CreateSamplerState", ["&Desc", "&s->pState"]),
      ("on_fail", "create_error", "s->pState")]),
    ("DestroySampler", [HDEV, "hSampler"],
     [("unused", "hDevice"),
      ("release", "TRITON_SAMPLER", "hSampler", "pState", "ID3D11SamplerState")]),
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
    ("D3D12DDI_HDEVICE", "ID3D12Device14", "TRITON12_DEVICE_CORE", "p->pDev", False),
    ("D3D12DDI_HRESOURCE", "ID3D12Resource", "TRITON12_RESOURCE_CORE", "p->pResource", True),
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
     [("invoke", LIST, "hList", "IASetPrimitiveTopology", ["(D3D12_PRIMITIVE_TOPOLOGY)Topo"])]),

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
      ("call", "t12ListView((PTRITON12_LIST)hList.pDrvPrivate, TRITON12_SHADOW_RTV, 0, &Cpu)"),
      ("invoke", LIST, "hList", "ClearRenderTargetView",
       ["Cpu", "Color", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("ClearDepthStencilView",
     [HLIST, "View", "Flags", "Depth",
      "Stencil", "NumRects", "pRects"],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "View", "Cpu"),
      ("call", "t12ListView((PTRITON12_LIST)hList.pDrvPrivate, TRITON12_SHADOW_DSV, 0, &Cpu)"),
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
     [("invoke", LIST, "hList", "DrawIndexedInstanced",
       ["IndexCount", "InstanceCount", "StartIndex", "BaseVertex", "StartInstance"])]),

    ("Dispatch", [HLIST, "X", "Y", "Z"],
     [("invoke", LIST, "hList", "Dispatch", ["X", "Y", "Z"])]),

    # A copy or a resolve names its destination for the list's submission
    # (t12ListWrote): it may write a surface the kernel shows with no
    # barrier to say so (implicit promotion from COMMON).
    ("ResourceCopy", [HLIST, "hDst", "hSrc"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDst", "Dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hSrc", "Src"),
      ("call", "t12ListWrote((PTRITON12_LIST)hList.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)hDst.pDrvPrivate, FALSE)"),
      ("invoke", LIST, "hList", "CopyResource", ["Dst", "Src"])]),

    ("ResourceResolveSubresource",
     [HLIST, "hDst", "DstSub", "hSrc",
      "SrcSub", "Format"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDst", "Dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hSrc", "Src"),
      ("call", "t12ListWrote((PTRITON12_LIST)hList.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)hDst.pDrvPrivate, FALSE)"),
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
      ("call", "t12ListView((PTRITON12_LIST)hList.pDrvPrivate, TRITON12_SHADOW_UAV, 0, &Cpu)"),
      ("invoke", LIST, "hList", "ClearUnorderedAccessViewUint",
       ["Gpu", "Cpu", "Resource", "Values", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("ClearUnorderedAccessViewFloat",
     [HLIST, "GpuHandle",
      "CpuHandle", "hResource",
      "Values", "NumRects", "pRects"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hResource", "Resource"),
      ("convert", "GPU_DESCRIPTOR_HANDLE", "GpuHandle", "Gpu"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "CpuHandle", "Cpu"),
      ("call", "t12ListView((PTRITON12_LIST)hList.pDrvPrivate, TRITON12_SHADOW_UAV, 0, &Cpu)"),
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

# ---------------------------------------------------------------------------
# D3D12: the revisions of the DDI.  A later revision of an entry point adds a
# handle the driver has no use for, or members at the end of a structure
# which it reads the beginning of: each is the earlier one, called.
# ---------------------------------------------------------------------------
NO_PROTECTED = ("unused", "hSession")       # protected resources are not offered
RES_0003 = ("prefix", "D3D12DDIARG_CREATERESOURCE_0003", "pRes", "Res")
FUNCS12 += [
    ("CalcPrivateOpenedHeapAndResourceSizes0043", ["hDevice", "pOpen", "hSession"],
     [NO_PROTECTED,
      ("return", "t12CalcPrivateOpenedHeapAndResourceSizes(hDevice, pOpen)")]),
    ("OpenHeapAndResource0043",
     ["hDevice", "pOpen", "hHeap", "hRTResource", "hSession", "hResource"],
     [NO_PROTECTED,
      ("return", "t12OpenHeapAndResource(hDevice, pOpen, hHeap, hRTResource, hResource)")]),
    # 0075 adds the mip region of sampler feedback, which is not offered.
    ("CalcPrivateHeapAndResourceSizes0075", ["hDevice", "pHeap", "pRes", "hSession"],
     [NO_PROTECTED, RES_0003,
      ("return", "t12CalcPrivateHeapAndResourceSizes(hDevice, pHeap, Res)")]),
    ("CreateHeapAndResource0075",
     ["hDevice", "pHeap", "hHeap", "hRTResource", "pRes", "pClearValues", "hSession",
      "hResource"],
     [NO_PROTECTED, RES_0003,
      ("return", "t12CreateHeapAndResource(hDevice, pHeap, hHeap, hRTResource, Res,\n"
                 "                                    pClearValues, hResource)")]),
    ("CheckResourceAllocationInfo0075",
     ["hDevice", "pRes", "Flags", "AlignmentRestriction", "VisibleNodeMask", "pInfo"],
     [RES_0003,
      ("call", "t12CheckResourceAllocationInfo(hDevice, Res, Flags, AlignmentRestriction,\n"
               "                                   VisibleNodeMask, pInfo)")]),
    # 0075 adds the mesh and amplification shaders, which the creation reads
    # from the later structure when it is given one.
    ("CalcPrivatePipelineStateSize0075", ["hDevice", "pArgs"],
     [("prefix", "D3D12DDIARG_CREATE_PIPELINE_STATE_0010", "pArgs", "Args"),
      ("return", "t12CalcPrivatePipelineStateSize(hDevice, Args)")]),
    ("CreatePipelineState0075", ["hDevice", "pArgs", "hPipelineState", "hRTPipelineState"],
     [("prefix", "D3D12DDIARG_CREATE_PIPELINE_STATE_0010", "pArgs", "Args"),
      ("return", "t12CreatePipelineStateImpl(hDevice, Args, pArgs, hPipelineState,\n"
                 "                                      hRTPipelineState)")]),
    # 0026 gives the shader's union a member for a mesh shader.
    ("CreateGsWithSo0026", ["hDevice", "pArgs", "hShader"],
     [("prefix", "D3D12DDIARG_CREATE_SHADER_0010", "&pArgs->CreateShader", "Shader",
       "D3D12DDIARG_CREATE_SHADER_0026"),
      ("call", "t12CreateGsWithSoCommon(hDevice, Shader, pArgs->pOutputStreamDecl,\n"
               "                            pArgs->NumEntries, pArgs->BufferStridesInBytes,\n"
               "                            pArgs->NumStrides, pArgs->RasterizedStream, hShader)")]),
]

FUNCS12 += [
    ("CopyBufferRegion", [HLIST, "Dst", "Src", "SrcBytes"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "Dst.BaseAddress.UMD.hResource",
       "DstRes"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "Src.BaseAddress.UMD.hResource",
       "SrcRes"),
      ("call", "t12ListWrote((PTRITON12_LIST)hList.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)Dst.BaseAddress.UMD.hResource.pDrvPrivate, FALSE)"),
      ("invoke", LIST, "hList", "CopyBufferRegion",
       ["DstRes", "Dst.BaseAddress.UMD.Offset", "SrcRes", "Src.BaseAddress.UMD.Offset",
        "SrcBytes"])]),

    ("DiscardResource", [HLIST, "hResource", "pArgs"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hResource", "Resource"),
      ("skip_if", "!Resource", "A resource the host never made has nothing to discard."),
      ("call", "t12ListWrote((PTRITON12_LIST)hList.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)hResource.pDrvPrivate, FALSE)"),
      ("convert_opt", "DISCARD_REGION", "pArgs", "Region"),
      ("invoke", LIST, "hList", "DiscardResource", ["Resource", "Region"])]),

    ("OMSetDepthBounds", [HLIST, "Min", "Max"],
     [("invoke", LIST, "hList", "OMSetDepthBounds", ["Min", "Max"])]),

    ("SetSamplePositions", [HLIST, "NumSamplesPerPixel", "NumPixels", "pPositions"],
     [("invoke", LIST, "hList", "SetSamplePositions",
       ["NumSamplesPerPixel", "NumPixels", "(D3D12_SAMPLE_POSITION *)pPositions"])]),

    ("DispatchMesh", [HLIST, "X", "Y", "Z"],
     [("invoke", LIST, "hList", "DispatchMesh", ["X", "Y", "Z"])]),

    # A descriptor handle holds the host's value (STRUCTS12).
    ("CopyDescriptors",
     ["hDevice", "NumDest", "pDestStarts", "pDestSizes", "NumSrc", "pSrcStarts",
      "pSrcSizes", "Type"],
     [("convert_enum", "DESCRIPTOR_HEAP_TYPE", "Type", "HeapType"),
      ("call", "t12ShadowCopy(triton12Core(hDevice), NumDest, (const SIZE_T *)pDestStarts, "
               "pDestSizes, NumSrc, (const SIZE_T *)pSrcStarts, pSrcSizes, HeapType)"),
      ("invoke", DEV12, "hDevice", "CopyDescriptors",
       ["NumDest", "(const D3D12_CPU_DESCRIPTOR_HANDLE *)pDestStarts", "pDestSizes",
        "NumSrc", "(const D3D12_CPU_DESCRIPTOR_HANDLE *)pSrcStarts", "pSrcSizes",
        "HeapType"])]),

    ("CopyDescriptorsSimple", ["hDevice", "Num", "Dest", "Src", "Type"],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "Dest", "ApiDest"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "Src", "ApiSrc"),
      ("convert_enum", "DESCRIPTOR_HEAP_TYPE", "Type", "HeapType"),
      ("call", "t12ShadowCopy(triton12Core(hDevice), 1, &ApiDest.ptr, &Num, 1, &ApiSrc.ptr, "
               "&Num, HeapType)"),
      ("invoke", DEV12, "hDevice", "CopyDescriptorsSimple",
       ["Num", "ApiDest", "ApiSrc", "HeapType"])]),

    ("CreateSampler", ["hDevice", "pArgs", "Dest"],
     [("skip_if", "!pArgs->pSamplerDesc", "Nothing to make a sampler of."),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "Dest", "ApiDest"),
      ("convert_desc", "SAMPLER_DESC", "pArgs->pSamplerDesc", "Desc"),
      ("invoke", DEV12, "hDevice", "CreateSampler", ["&Desc", "ApiDest"])]),

    size_of("CalcPrivateShaderSize", "TRITON12_SHADER"),
    size_of("CalcPrivateMeshShaderSize", "TRITON12_SHADER"),
    size_of("CalcPrivateGsWithSoSize", "TRITON12_SHADER"),
    size_of("CalcPrivateGsWithSoSize0026", "TRITON12_SHADER"),
    size_of("CalcPrivateElementLayoutSize", "TRITON12_ELAYOUT"),
    size_of("CalcPrivateBlendStateSize", "TRITON12_BLEND"),
    size_of("CalcPrivateDepthStencilStateSize", "TRITON12_DS"),
    size_of("CalcPrivateDepthStencilStateSize0025", "TRITON12_DS"),
    size_of("CalcPrivateRasterizerStateSize", "TRITON12_RASTER"),
    size_of("CalcPrivateRootSignatureSize", "TRITON12_ROOTSIG"),
    size_of("CalcPrivatePipelineStateSize", "TRITON12_PSO"),
    size_of("CalcPrivateCommandAllocatorSize", "TRITON12_ALLOCATOR"),
    size_of("CalcPrivateCommandPoolSize", "TRITON12_POOL"),
    size_of("CalcPrivateCommandRecorderSize", "TRITON12_RECORDER"),
    size_of("CalcPrivateCommandListSize", "TRITON12_LIST"),
    size_of("CalcPrivateCommandListSize0040", "TRITON12_LIST"),
    size_of("CalcPrivateQueryHeapSize", "TRITON12_QUERYHEAP"),
    ("CreateQueryHeap", ["hDevice", "pArgs", "hQueryHeap"],
     [("construct", "TRITON12_QUERYHEAP", "hQueryHeap", "q"),
      ("convert_desc", "QUERY_HEAP_DESC", "pArgs", "Desc"),
      ("invoke_hr", DEV12, "hDevice", "CreateQueryHeap",
       ["&Desc", "&IID_ID3D12QueryHeap", "(void **)&q->pHeap"]),
      ("on_fail", "log"), ("return", "hr")]),
    ("DestroyQueryHeap", ["hDevice", "hQueryHeap"],
     [("unused", "hDevice"),
      ("release", "TRITON12_QUERYHEAP", "hQueryHeap", "pHeap", "ID3D12QueryHeap")]),

    size_of("CalcPrivateDescriptorHeapSize", "TRITON12_DESCRIPTOR_HEAP"),
    ("CreateDescriptorHeap", ["hDevice", "pArgs", "hDescriptorHeap"],
     [("construct", "TRITON12_DESCRIPTOR_HEAP", "hDescriptorHeap", "h"),
      ("convert_desc", "DESCRIPTOR_HEAP_DESC", "pArgs", "Desc"),
      ("invoke_hr", DEV12, "hDevice", "CreateDescriptorHeap",
       ["&Desc", "&IID_ID3D12DescriptorHeap", "(void **)&h->pHeap"]),
      ("on_fail", "log"),
      ("call", "t12HeapShadowInit(triton12Core(hDevice), h, Desc.Type, Desc.NumDescriptors, "
               "(Desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0)"),
      ("return", "hr")]),
    ("DestroyDescriptorHeap", ["hDevice", "hDescriptorHeap"],
     [("call", "t12HeapShadowFini(triton12Core(hDevice), "
               "(PTRITON12_DESCRIPTOR_HEAP)hDescriptorHeap.pDrvPrivate)"),
      ("release", "TRITON12_DESCRIPTOR_HEAP", "hDescriptorHeap", "pHeap",
       "ID3D12DescriptorHeap")]),

    size_of("CalcPrivateFenceSize", "TRITON12_FENCE"),
    # A fence is the runtime's: a kernel monitored fence it keeps the value
    # of, signals and waits for with packets on the queue's kernel context.
    # The driver has nothing to keep for one, on the host or here.
    ("CreateFence", ["hDevice", "hFence", "pArgs"],
     [("unused", "hDevice"), ("unused", "pArgs"),
      ("construct", "TRITON12_FENCE", "hFence", "f"),
      ("unused", "f"),
      ("return", "S_OK")]),
    ("DestroyFence", ["hDevice", "hFence"],
     [("unused", "hDevice"), ("unused", "hFence")]),
]

# A depth stencil state of the 0022 table has no depth bounds test.
UPCONVERTS12 = {
    "DEPTH_STENCIL_DESC_0025": ("D3D12DDI_DEPTH_STENCIL_DESC_0010",
                                "D3D12DDI_DEPTH_STENCIL_DESC_0025",
                                {"DepthBoundsTestEnable": "FALSE"}),
}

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
# D3D12: the entry points of the device table (the others are the list's).
SLOTS12 = {"GetDescriptorSizeInBytes": (TABLE12_DEVICE, "pfnGetDescriptorSizeInBytes")}
SLOTS.update({
    "CalcPrivateSRVSize_WDDM2_0": (None, "pfnCalcPrivateShaderResourceViewSize"),
    "CalcPrivateRenderTargetViewSize_WDDM2_0": (None, "pfnCalcPrivateRenderTargetViewSize"),
    "CalcPrivateDSVSize": (None, "pfnCalcPrivateDepthStencilViewSize"),
    "CalcPrivateUAVSize_WDDM2_0": (None, "pfnCalcPrivateUnorderedAccessViewSize"),
    "CalcPrivateGSWithSOSize": (None, "pfnCalcPrivateGeometryShaderWithStreamOutput"),
    "CalcPrivateQuerySize_WDDM2_0": (None, "pfnCalcPrivateQuerySize"),
    "CalcPrivateRasterizerStateSize_WDDM2_0": (None, "pfnCalcPrivateRasterizerStateSize"),
    "CreateRasterizerState_WDDM2_0": (None, "pfnCreateRasterizerState"),
})
OLD12 = "D3D12DDI_DEVICE_FUNCS_CORE_0022"
SLOTS12.update({
    "CalcPrivateShaderSize": (OLD12, "pfnCalcPrivateShaderSize"),
    "CalcPrivateMeshShaderSize": (TABLE12_DEVICE, "pfnCalcPrivateMeshShaderSize"),
    "CalcPrivateGsWithSoSize": (OLD12, "pfnCalcPrivateGeometryShaderWithStreamOutput"),
    "CalcPrivateGsWithSoSize0026": (TABLE12_DEVICE,
                                    "pfnCalcPrivateGeometryShaderWithStreamOutput"),
    "CalcPrivateElementLayoutSize": (TABLE12_DEVICE, "pfnCalcPrivateElementLayoutSize"),
    "CalcPrivateBlendStateSize": (TABLE12_DEVICE, "pfnCalcPrivateBlendStateSize"),
    "CalcPrivateDepthStencilStateSize": (OLD12, "pfnCalcPrivateDepthStencilStateSize"),
    "CalcPrivateDepthStencilStateSize0025": (TABLE12_DEVICE,
                                             "pfnCalcPrivateDepthStencilStateSize"),
    "CalcPrivateRasterizerStateSize": (TABLE12_DEVICE, "pfnCalcPrivateRasterizerStateSize"),
    "CalcPrivateRootSignatureSize": (TABLE12_DEVICE, "pfnCalcPrivateRootSignatureSize"),
    "CalcPrivatePipelineStateSize": (OLD12, "pfnCalcPrivatePipelineStateSize"),
    "CalcPrivateCommandAllocatorSize": ("D3D12DDI_DEVICE_FUNCS_CORE_0022",
                                        "pfnCalcPrivateCommandAllocatorSize"),
    "CalcPrivateCommandListSize": ("D3D12DDI_DEVICE_FUNCS_CORE_0022",
                                   "pfnCalcPrivateCommandListSize"),
    "CalcPrivateCommandListSize0040": (TABLE12_DEVICE, "pfnCalcPrivateCommandListSize"),
    "CalcPrivateCommandPoolSize": (TABLE12_DEVICE, "pfnCalcPrivateCommandPoolSize"),
    "CalcPrivateCommandRecorderSize": (TABLE12_DEVICE, "pfnCalcPrivateCommandRecorderSize"),
})
for name_ in ("CopyDescriptors", "CopyDescriptorsSimple", "CreateSampler",
              "CalcPrivateQueryHeapSize", "CreateQueryHeap", "DestroyQueryHeap",
              "CalcPrivateDescriptorHeapSize", "CreateDescriptorHeap",
              "DestroyDescriptorHeap", "CalcPrivateFenceSize", "CreateFence",
              "DestroyFence"):
    SLOTS12[name_] = (TABLE12_DEVICE, "pfn" + name_)
for name_, slot_ in (
        ("CalcPrivateOpenedHeapAndResourceSizes0043", "CalcPrivateOpenedHeapAndResourceSizes"),
        ("OpenHeapAndResource0043", "OpenHeapAndResource"),
        ("CalcPrivateHeapAndResourceSizes0075", "CalcPrivateHeapAndResourceSizes"),
        ("CreateHeapAndResource0075", "CreateHeapAndResource"),
        ("CheckResourceAllocationInfo0075", "CheckResourceAllocationInfo"),
        ("CalcPrivatePipelineStateSize0075", "CalcPrivatePipelineStateSize"),
        ("CreatePipelineState0075", "CreatePipelineState"),
        ("CreateGsWithSo0026", "CreateGeometryShaderWithStreamOutput")):
    SLOTS12[name_] = (TABLE12_DEVICE, "pfn" + slot_)

# ---------------------------------------------------------------------------
# The layer each generated entry point is of: translation unless it is here.
# The kernel side owns the size of an object which has a kernel part, and an
# entry point which only hands on to one of its own.  No generated entry
# point is the workaround code's, whose file is empty but for its includes.
# ---------------------------------------------------------------------------
LAYERS = ("translate", "workaround", "winsys")
LAYER = {
    "": {"CalcPrivateResourceSize": "winsys", "CalcPrivateOpenedResourceSize": "winsys"},
    "12": {"CalcPrivateOpenedHeapAndResourceSizes0043": "winsys",
           "OpenHeapAndResource0043": "winsys",
           "CalcPrivateHeapAndResourceSizes0075": "winsys",
           "CreateHeapAndResource0075": "winsys"},
}
# The entry points written by hand which are the winsys's own: what the
# kernel side and the D3D implementation underneath decide (creating, opening
# and destroying resources and the device, flushing, submitting, presenting,
# residency).  The translation's fills leave their slots NULL, and the winsys
# fills them afterwards with the fills generated into its own file (the
# "...Winsys" fills), as with the generated entry points of LAYER's winsys:
# the translation and workaround libraries name none of them, so another
# winsys links them and fills its own.
WINSYS = {
    "": {"tritonCreateResource", "tritonOpenResource", "tritonDestroyResource",
         "tritonDestroyDevice", "tritonFlush_WDDM2_0", "tritonAcquireResource",
         "tritonReleaseResource"},
    "12": {"t12CalcPrivateCommandQueueSize0050", "t12CreateCommandQueue0050",
           "t12DestroyCommandQueue", "t12DestroyHeapAndResource", "t12MakeResident",
           "t12Evict", "t12OfferResources", "t12ReclaimResources",
           "t12CheckResourceAllocationHandle", "t12GetPresentPrivateDriverDataSize",
           "t12Present0051", "t12ExecuteCommandLists", "t12SignalFence",
           "t12WaitForFence", "t12UpdateTileMappings", "t12CopyTileMappings"},
}
# What a layer's generated code includes.
LAYER_INCLUDE = {
    "": {"translate": "tritonCore.h", "workaround": "tritonWa.h", "winsys": "tritonDevice.h"},
    "12": {"translate": "tritonCore12.h", "workaround": "tritonWa12.h",
           "winsys": "tritonDevice12.h"},
}

FAMILIES = [
    ("", "triton", UNWRAPS, STRUCTS, FUNCS, TABLE),
    ("12", "t12", UNWRAPS12, STRUCTS12, FUNCS12, TABLE12),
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
NO_DEFERRED = ("deferred contexts and command lists are not offered "
               "(D3D11DDICAPS_THREADING)")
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
    "pfnCalcPrivatePipelineLibrarySize": "t12CalcPrivatePipelineLibrarySize",
    "pfnCreatePipelineLibrary": "t12CreatePipelineLibrary",
    "pfnDestroyPipelineLibrary": "t12DestroyPipelineLibrary",
    "pfnAddPipelineStateToLibrary": "t12AddPipelineStateToLibrary",
    "pfnCalcSerializedLibrarySize": "t12CalcSerializedLibrarySize",
    "pfnSerializeLibrary": "t12SerializeLibrary",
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


def gen_tables(ddi, sfx, tables, classes, generated, stub_prefix, hit, gen_pfn,
               winsys):
    """The stubs, the fills and the prototypes of the hand-written entry
    points of one family: (header text, the translation's source text, the
    winsys's source text).  A slot whose entry point is the winsys's
    (`winsys`) is NULL in the translation's fill and filled by the winsys's
    fill of the same table."""
    CAST_LAYOUTS.clear()
    types = {t: dict(ddi["tables"][t]) for t, _, _ in tables}
    protos, order = {}, []
    stubs, stub_text = {}, []
    fills = []
    for table, fill, entries in tables:
        sized = table == TABLE12_DXGI
        lines = []
        wlines = []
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
                elif detail in gen_pfn and (gen_pfn[detail]["ret"], gen_pfn[detail]["params"]) != \
                        (pfn["ret"], pfn["params"]):
                    # The same of a generated entry point, whose type is that
                    # of the slot its table entry names.
                    prefix_compatible(ddi, detail, gen_pfn[detail], pfn)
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
            mine = lines
            if kind in ("hand", "generated") and detail in winsys:
                assert not sized
                lines.append("    t->%-45s = NULL; /* the winsys's */" % slot)
                mine = wlines
            if sized:
                mine.append("    if (offsetof(%s, %s) + sizeof(void *) <= size) t->%s = %s;"
                            % (table, slot, slot, value))
            else:
                mine.append("    t->%-45s = %s;" % (slot, value))
        fills.append((table, fill, sized, lines, wlines))

    g = guard("DDI_TABLES", sfx)
    head = ["#ifndef %s\n#define %s\n" % (g, g),
            "/* The entry points written by hand, each with the type of its slot. */"]
    for name in order:
        head.append(proto_of(protos[name], name) + ";")
    head.append("\n/* The fills: every slot of a table, by name, the winsys's own NULL;\n"
                " * and the winsys's fills, of its slots alone, which a winsys calls\n"
                " * after the translation's (or fills those slots itself). */")
    for table, fill, sized, _, wl in fills:
        head.append("void %s(%s *t%s);" % (fill, table, ", SIZE_T size" if sized else ""))
        if wl:
            head.append("void %sWinsys(%s *t);" % (fill, table))
    head.append("\n#endif /* %s */\n" % g)

    body = ["/* ---------- stubs ---------- */\n"]
    if sfx:
        body.append("#define T12_STUB_HIT(slot) do { static LONG once_; \\\n"
                    "        if (!InterlockedExchange(&once_, 1)) \\\n"
                    "            TR_LOG(\"12.STUB[%s] hit\", slot); } while (0)\n")
    body += stub_text
    body.append("/* ---------- tables ---------- */\n")
    wbody = ["/* ---------- the winsys's slots of the tables ---------- */\n"]
    for table, fill, sized, lines, wl in fills:
        body.append("void\n%s(%s *t%s)\n{" % (fill, table, ", SIZE_T size" if sized else ""))
        body.extend(lines)
        body.append("}\n")
        if wl:
            wbody.append("void\n%sWinsys(%s *t)\n{" % (fill, table))
            wbody.extend(wl)
            wbody.append("}\n")
    # What the fills take from ddi.json: the layouts their casts rely on, and
    # that each table has exactly the slots named.
    body.append("/* ---------- layouts the fills rely on ---------- */\n")
    body += layout_asserts(ddi, CAST_LAYOUTS)
    body += ["C_ASSERT(sizeof(%s) == %d * sizeof(void *));" % (t, len(ddi["tables"][t]))
             for t, _, _ in tables]
    body.append("")
    return "\n".join(head), "\n".join(body), "\n".join(wbody)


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


def typed(ddi, table, funcs, slots_of):
    """The entry points with their arguments as (type, name), the types taken
    from the DDI description."""
    out = []
    for name, args, body in funcs:
        tbl, slot = slots_of.get(name, (None, "pfn" + name))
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
        if args is None:
            args = ["a%d" % i for i in range(len(pfn["params"]))]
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


DDI_PREFIX = r"^D3D(10|11)(_\d)?_?DDI_|^D3DWDDM\d_\dDDI_|^D3D12DDI_"


def api_member(ddi, name, api_enum, alias):
    """The API enumeration's member a DDI member is, by name."""
    import re
    if name in alias:
        want = alias[name]
    else:
        # A DDI member may carry the revision which added it (_0013_).
        want = api_enum[:api_enum.index("_") + 1] + re.sub(
            r"_00\d\d(?=_)", "", re.sub(DDI_PREFIX, "", name))
    members = dict(ddi["enums"][api_enum])
    return want if want in members else None


def gen_enums(ddi, enums, flag_sets):
    out = []
    for suffix, (ddi_enum, api_enum, stored, alias) in enums.items():
        api = dict(ddi["enums"][api_enum])
        out.append("static inline void\nconvert_%s(const %s *in, %s *out)\n{\n"
                   "    *out = (%s)*in;\n}"
                   % (suffix, stored or ddi_enum, api_enum, api_enum))
        for member, value in ddi["enums"][ddi_enum]:
            if member in alias and alias[member] is None:
                continue
            other = api_member(ddi, member, api_enum, alias)
            if other is None or api[other] != value:
                raise SystemExit("triton_ddi_gen: %s: %s is not a member of %s with the "
                                 "same value" % (suffix, member, api_enum))
            out.append("C_ASSERT((int)%s == (int)%s);" % (member, other))
        out.append("")
    for suffix, (ddi_enum, api_enum, how) in flag_sets.items():
        tin, tout = how.get("types", ("UINT", "UINT"))
        out.append("static inline void\nconvert_%s(const %s *in, %s *out)\n{\n"
                   "    UINT flags = 0;" % (suffix, tin, tout))
        notes = []
        for member, _ in ddi["enums"][ddi_enum]:
            if member in how.get("masks", ()):
                continue
            if member in how.get("dropped", {}):
                notes.append("    /* %s: %s */" % (member, how["dropped"][member]))
                continue
            other = api_member(ddi, member, api_enum, how.get("alias", {}))
            if other is None:
                raise SystemExit("triton_ddi_gen: %s: %s has no counterpart in %s and is "
                                 "not dropped" % (suffix, member, api_enum))
            if _ == 0:
                continue
            out.append("    if (*in & %s)\n        flags |= %s;" % (member, other))
        out.extend(notes)
        out.append("    *out = %sflags;\n}\n" % ("" if tout == "UINT" else "(%s)" % tout))
    return out


SCALARS = {"BOOL", "INT", "UINT", "UINT8", "UINT16", "UINT64", "FLOAT", "DXGI_FORMAT"}
# Structures the DDI and the API share.
SAME = {"DXGI_SAMPLE_DESC"}


def gen_descs(ddi, enums, descs, flag_pairs=None):
    """The conversions of the descriptor structures."""
    by_enum = {(d, a): sfx for sfx, (d, a, stored, _) in enums.items() if stored is None}
    by_enum.update(flag_pairs or {})
    by_struct = {}
    for sfx, v in descs.items():
        by_struct.setdefault((v["ddi"], v["api"]), sfx)
    out = []
    done = set()
    for suffix, how in descs.items():
        src = {name: (typ, n) for name, typ, n in ddi["structs"][how["ddi"]]}
        rename, override = how.get("rename", {}), how.get("override", {})
        dropped = how.get("dropped", {})
        used = set()
        body = []
        for name, typ, n in ddi["structs"][how["api"]]:
            where = "triton_ddi_gen: %s.%s" % (how["api"], name)
            if name in override and isinstance(override[name], tuple):
                _, sfx, from_ = override[name]
                body.append("    convert_%s(&in->%s, &out->%s);" % (sfx, from_, name))
                used.add(from_)
                continue
            if name in override:
                body.append("    out->%s = %s;" % (name, override[name]))
                used.update(m for m in src
                            if re.search(r"\bin->%s\b" % re.escape(m), override[name]))
                continue
            from_ = rename.get(name, name)
            if from_ not in src:
                raise SystemExit("%s: %s has no %s" % (where, how["ddi"], from_))
            used.add(from_)
            styp, sn = src[from_]
            if sn != n:
                raise SystemExit("%s: [%s] against the DDI's [%s]" % (where, n, sn))
            el = "[i]" if n else ""
            if styp == typ and (typ in SCALARS or typ in SAME):
                line = "out->%s%s = in->%s%s;" % (name, el, from_, el)
            elif (styp, typ) in by_enum or (styp, typ) in by_struct:
                sfx = by_enum.get((styp, typ)) or by_struct[(styp, typ)]
                if (styp, typ) in by_struct and sfx not in done:
                    raise SystemExit("%s: %s is declared after it" % (where, sfx))
                line = "convert_%s(&in->%s%s, &out->%s%s);" % (sfx, from_, el, name, el)
            else:
                raise SystemExit("%s: no conversion from %s to %s" % (where, styp, typ))
            if n:
                body.append("    for (UINT i = 0; i < %s; i++)\n        %s" % (n, line))
            else:
                body.append("    " + line)
        for name in src:
            if name in used:
                continue
            if name not in dropped:
                raise SystemExit("triton_ddi_gen: %s.%s goes nowhere in %s and is not "
                                 "dropped" % (how["ddi"], name, how["api"]))
            body.append("    /* %s: %s */" % (name, dropped[name]))
        for name in dropped:
            if name not in src or name in used:
                raise SystemExit("triton_ddi_gen: %s: dropped %s is not a member left over"
                                 % (how["ddi"], name))
        body += ["    " + line for line in how.get("after", ())]
        out.append("static inline void\nconvert_%s(const %s *in, %s *out)\n{\n%s\n}\n"
                   % (suffix, how["ddi"], how["api"], "\n".join(body)))
        done.add(suffix)
    return out


def gen_upconverts(ddi, ups):
    """An older revision of a DDI structure to a later one: the members they
    share copied, those the later one adds given what the table says."""
    out = []
    for suffix, (old, new, added) in ups.items():
        have = {name: (typ, n) for name, typ, n in ddi["structs"][old]}
        body = []
        for name, typ, n in ddi["structs"][new]:
            if name in have:
                if have[name] != (typ, n):
                    raise SystemExit("triton_ddi_gen: %s.%s changed type since %s"
                                     % (new, name, old))
                if n:
                    body.append("    memcpy(out->%s, in->%s, sizeof(out->%s));"
                                % (name, name, name))
                else:
                    body.append("    out->%s = in->%s;" % (name, name))
            elif name in added:
                body.append("    out->%s = %s;" % (name, added[name]))
            else:
                raise SystemExit("triton_ddi_gen: %s.%s is not in %s and has no value"
                                 % (new, name, old))
        for name in list(have) + list(added):
            if (name in have) == (name in added) or \
                    name not in {f for f, _, _ in ddi["structs"][new]}:
                raise SystemExit("triton_ddi_gen: %s: %s of %s is not accounted for"
                                 % (suffix, name, old))
        out.append("static inline void\nupconvert_%s(const %s *in, %s *out)\n{\n%s\n}\n"
                   % (suffix, old, new, "\n".join(body)))
    return out


def flat_fields(ddi, struct):
    """A structure's members by name, those of its anonymous unions with them."""
    out = {}
    for name, typ, n in ddi["structs"][struct]:
        if name == "" and isinstance(typ, dict):
            for uname, utyp, un in typ["fields"]:
                out[uname] = (utyp, un, True)
        else:
            out[name] = (typ, n, False)
    return out


def first_fields(ddi, struct):
    """A structure's members, an anonymous union counted as its first."""
    out = []
    for name, typ, n in ddi["structs"][struct]:
        if name == "" and isinstance(typ, dict):
            name, typ, n = typ["fields"][0]
        out.append((name, typ, n))
    return out


def gen_views(ddi, enums, views):
    by_enum = {(d, a): sfx for sfx, (d, a, stored, _) in enums.items() if stored is None}
    out = []
    for suffix, how in views.items():
        errors = []
        ddi_top = {n: t for n, t, _ in ddi["structs"][how["ddi"]] if n}
        ddi_arms = dict((n, t) for n, t, _ in
                        next(t for n, t, _ in ddi["structs"][how["ddi"]] if n == "")["fields"])
        api_arms = dict((n, t) for n, t, _ in
                        next(t for n, t, _ in ddi["structs"][how["api"]] if n == "")["fields"])
        body = ["    memset(out, 0, sizeof(*out));"]

        def assign(dst, src, typ, styp, where):
            if typ == styp and typ in SCALARS:
                return "%s = %s;" % (dst, src)
            if (styp, typ) in by_enum:
                return "convert_%s(&%s, &%s);" % (by_enum[(styp, typ)], src, dst)
            errors.append("%s: no conversion from %s to %s" % (where, styp, typ))
            return ""

        for name, typ, _ in ddi["structs"][how["api"]]:
            if name in ("", "ViewDimension"):
                continue
            if name not in ddi_top:
                errors.append("%s has no %s" % (how["ddi"], name))
                continue
            body.append("    " + assign("out->" + name, "in->" + name, typ, ddi_top[name],
                                        how["api"] + "." + name))
        body.append("    switch (in->ResourceDimension) {")
        groups = []
        for arm in how["arms"]:
            if not groups or groups[-1][0] != arm[0]:
                groups.append((arm[0], []))
            groups[-1][1].append(arm)
        if len({g[0] for g in groups}) != len(groups):
            errors.append("the arms of one dimension are not together")
        for dim, arms in groups:
            body.append("    case %s:" % dim)
            if dim == how.get("default"):
                body.append("    default:")
            if arms[-1][1] is not None or any(a[1] is None for a in arms[:-1]):
                errors.append("%s: the last arm, and it alone, has no condition" % dim)
            for k, (_, when, api_dim, api_arm, ddi_arm, fmap, drop) in enumerate(arms):
                where = "%s.%s" % (how["api"], api_arm)
                if api_arm not in api_arms or ddi_arm not in ddi_arms:
                    errors.append("%s from %s: no such member" % (where, ddi_arm))
                    continue
                lines = ["out->ViewDimension = %s%s;" % (how["dim"], api_dim)]
                src = flat_fields(ddi, ddi_arms[ddi_arm])
                used = set()
                for name, typ, n in first_fields(ddi, api_arms[api_arm]):
                    from_ = fmap.get(name, name)
                    if name in fmap and from_ is None:
                        continue
                    if from_ not in src:
                        errors.append("%s.%s: %s has no %s" % (where, name, ddi_arm, from_))
                        continue
                    used.add(from_)
                    lines.append(assign("out->%s.%s" % (api_arm, name),
                                        "in->%s.%s" % (ddi_arm, from_), typ, src[from_][0],
                                        where + "." + name))
                # A member of a union stands for the others of it.
                rest = [m for m, (_, _, in_union) in src.items()
                        if m not in used and not in_union]
                for m in rest:
                    if m not in drop:
                        errors.append("%s: %s.%s goes nowhere and is not listed"
                                      % (where, ddi_arm, m))
                for m in drop:
                    if m not in rest:
                        errors.append("%s: %s.%s is listed and is not left over"
                                      % (where, ddi_arm, m))
                head = ("        if (%s) {" % when if k == 0 and when else
                        "        } else if (%s) {" % when if when else
                        "        } else {" if k else None)
                pad = "            " if len(arms) > 1 else "        "
                if head:
                    body.append(head)
                body += [pad + line for line in lines]
            if len(arms) > 1:
                body.append("        }")
            body.append("        return TRUE;")
        if "default" not in how:
            body.append("    default:\n        return FALSE;")
        body.append("    }")
        if errors:
            raise SystemExit("\n".join("triton_ddi_gen: %s: %s" % (suffix, e) for e in errors))
        out.append("static inline BOOL\nconvert_%s(const %s *in, %s, %s *out)\n{\n%s\n}\n"
                   % (suffix, how["ddi"], how["params"], how["api"], "\n".join(body)))
    return out


def gen_maps(ddi, maps):
    known = set(ddi["consts"])
    for members in ddi["enums"].values():
        known.update(m for m, _ in members)
    out = []
    for suffix, (tin, tout, how, pairs, default) in maps.items():
        for name in [n for pair in pairs for n in pair] + ([default] if default else []):
            if name not in known:
                raise SystemExit("triton_ddi_gen: %s: the DDI description has no %s"
                                 % (suffix, name))
        body = []
        if how == "value":
            body.append("    switch (*in) {")
            for a, b in pairs:
                body.append("    case %s:\n        *out = %s;\n        break;" % (a, b))
            body.append("    default:\n        *out = %s;\n        break;\n    }" % default)
        elif how == "first":
            for k, (a, b) in enumerate(pairs):
                body.append("    %sif (*in & %s)\n        *out = %s;"
                            % ("else " if k else "", a, b))
            body.append("    else\n        *out = %s;" % default)
        elif how == "bits":
            body.append("    %s bits = 0;" % tout)
            for a, b in pairs:
                body.append("    if (*in & %s)\n        bits |= %s;" % (a, b))
            body.append("    *out = bits;")
        else:
            raise ValueError(how)
        out.append("static inline void\nconvert_%s(const %s *in, %s *out)\n{\n%s\n}\n"
                   % (suffix, tin, tout, "\n".join(body)))
    return out


def gen_convert(ddi, sfx, structs):
    g = guard("CONVERT", sfx)
    out = [HEADER, "#ifndef %s\n#define %s\n" % (g, g)]
    enums, flag_sets, descs, views = ((ENUMS12, FLAGS12, DESCS12, VIEWS12) if sfx else
                                      (ENUMS, FLAGS, DESCS, VIEWS))
    out += gen_enums(ddi, enums, flag_sets)
    maps = MAPS12 if sfx else MAPS
    out += gen_maps(ddi, maps)
    for suffix, (inp, outp, fields) in structs.items():
        out.append("static inline void\nconvert_%s(const %s_%s *in, %s_%s *out)\n{"
                   % (suffix, inp, suffix, outp, suffix))
        width = max(len(f) for f in fields)
        for f in fields:
            out.append("    out->%-*s = in->%s;" % (width, f, f))
        out.append("}\n")
    for a, b in (CASTS12 if sfx else ()):
        if ddi["structs"][a] != ddi["structs"][b]:
            raise SystemExit("triton_ddi_gen: %s and %s do not have the same members" % (a, b))
        out.append("C_ASSERT(sizeof(%s) == sizeof(%s));" % (a, b))
    out.append("")
    out += gen_upconverts(ddi, UPCONVERTS12 if sfx else {})
    typed_pairs = {how["types"]: sfx_ for sfx_, (_, _, how) in flag_sets.items()
                   if "types" in how}
    typed_pairs.update({(tin, tout): sfx_ for sfx_, (tin, tout, _, _, _) in maps.items()
                        if tin != "UINT"})
    out += gen_descs(ddi, enums, descs, typed_pairs)
    out += gen_views(ddi, enums, views)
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


def gen_funcs(ddi, sfx, prefix, include, unwraps, structs, funcs):
    unwrap_handles = {(h, t) for h, t, _, _, _ in unwraps}
    prefixes = set()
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
        clamped = set()

        def clamp(count, mx):
            # The arrays the steps fill are on the stack, `max` long, and the
            # invoke passes the count on: a count over it is clamped rather
            # than trusted, once per entry point.
            if count not in clamped:
                clamped.add(count)
                out.append("    if (%s > %s)\n        %s = %s;" % (count, mx, count, mx))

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
                clamp(count, mx)
                out.append("    CONVERT_MANY(%s, %s, %s, %s, %s, %s,\n                 %s);"
                           % (suffix, inp, outp, inn, outn, count, mx))
            elif kind == "convert_opt":
                _, suffix, inn, outn = step
                descs = DESCS12 if sfx else DESCS
                if suffix in descs:
                    api = descs[suffix]["api"]
                    call = "convert_%s(%s, &%s_)" % (suffix, inn, outn)
                else:
                    inp, outp, _ = structs[suffix]
                    api = "%s_%s" % (outp, suffix)
                    call = "CONVERT_DISPATCH(%s, %s, %s, %s, &%s_)" % (suffix, inp, outp,
                                                                      inn, outn)
                out.append("    %s %s_ = { 0 };" % (api, outn))
                out.append("    const %s *%s = NULL;" % (api, outn))
                out.append("    if (%s) {\n        %s;\n        %s = &%s_;\n    }"
                           % (inn, call, outn, outn))
            elif kind == "convert_enum":
                _, suffix, inn, outn = step
                api = (ENUMS12 if sfx else ENUMS)[suffix][1]
                out.append("    %s %s;\n    convert_%s(&%s, &%s);" % (api, outn, suffix, inn, outn))
            elif kind == "unwrap":
                _, handle, typ, inn, outn = step
                assert (handle, typ) in unwrap_handles, (handle, typ)
                out.append("    %s *%s = UNWRAP(%s, %s);" % (typ, outn, typ, inn))
            elif kind == "unwrap_many":
                _, handle, typ, inn, outn, count, mx = step
                assert (handle, typ) in unwrap_handles, (handle, typ)
                clamp(count, mx)
                out.append("    UNWRAP_MANY(%s, %s, %s, %s, %s,\n                %s);"
                           % (handle, typ, inn, outn, count, mx))
            elif kind == "copy_many_or_zero":
                _, typ, inn, outn, count, mx = step
                clamp(count, mx)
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
            elif kind == "unused_all":
                out.append("    %s" % " ".join("(void)%s;" % n for _, n in args))
            elif kind == "construct":
                _, private, handle, var = step
                out.append("    %s *%s = (%s *)%s.pDrvPrivate;\n    memset(%s, 0, sizeof(*%s));"
                           % (private, var, private, handle, var, var))
            elif kind == "convert_desc":
                _, suffix, inn, outn = step
                api = (DESCS12 if sfx else DESCS)[suffix]["api"]
                out.append("    %s %s = { 0 };\n    convert_%s(%s, &%s);"
                           % (api, outn, suffix, inn, outn))
            elif kind == "invoke_hr":
                _, typ, handle, method, margs = step
                out.append("    HRESULT hr = INVOKE(%s);"
                           % ", ".join([typ, handle, method] + margs))
            elif kind == "on_fail":
                if step[1] == "create_error":
                    # A host object which is not there is a failure whatever
                    # the call said.
                    obj = step[2]
                    out.append('    if (FAILED(hr) || !%s) {\n        TR_LOG("%s: failed 0x%%08lx", hr);\n'
                               '        %s = NULL;\n'
                               '        tritonSetCreateError((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,\n'
                               '                             FAILED(hr) ? hr : E_FAIL);\n'
                               '    }' % (obj, name, obj))
                elif step[1] == "log":
                    out.append('    TR_LOG_HR(hr, "12.%s: 0x%%08lx", (unsigned long)hr);' % name)
                else:
                    raise ValueError(step[1])
            elif kind == "release":
                _, private, handle, member, iface = step
                if private.startswith("TRITON12_"):
                    # What a list may name is not released under the host's
                    # queue (t12Settle).
                    out.append("    t12Settle(hDevice);")
                out.append("    %s *p_ = (%s *)%s.pDrvPrivate;\n    if (p_ && p_->%s) {\n"
                           "        %s_Release(p_->%s);\n        p_->%s = NULL;\n    }"
                           % (private, private, handle, member, iface, member, member))
            elif kind == "prefix":
                old, inn, outn = step[1:4]
                new = step[4] if len(step) > 4 else next(
                    t for t, n in args if n == inn).replace("const ", "").strip(" *")
                if not begins(ddi["structs"][old], ddi["structs"][new]):
                    raise SystemExit("triton_ddi_gen: %s: %s is not how %s begins"
                                     % (name, old, new))
                prefixes.add((old, new))
                out.append("    const %s *%s = (const %s *)%s;" % (old, outn, old, inn))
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
    if prefixes:
        out.append("/* ---------- layouts the prefix casts rely on ---------- */\n")
        out += layout_asserts(ddi, prefixes) + [""]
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
    families = [(sfx, prefix, unwraps, structs,
                 typed(ddi, table, funcs, SLOTS12 if sfx else SLOTS))
                for sfx, prefix, unwraps, structs, funcs, table in FAMILIES]
    gen_pfn = {sfx: {prefix + name: {"ret": ret, "params": [t for t, _ in args]}
                     for name, args, _, ret in funcs}
               for sfx, prefix, _, _, funcs in families}
    def winsys_of(sfx, prefix):
        return WINSYS[sfx] | {prefix + n for n, l in LAYER[sfx].items() if l == "winsys"}
    tables = {
        "": gen_tables(ddi, "", tables11, classes11, generated11, "tritonStub",
                       'TR_STUB("%s")', gen_pfn[""], winsys_of("", "triton")),
        "12": gen_tables(ddi, "12", tables12, classes12, generated12, "t12stub_",
                         'T12_STUB_HIT("%s")', gen_pfn["12"], winsys_of("12", "t12")),
    }
    with open(os.path.join(a.outdir, "triton_ddi_coverage.txt"), "w") as f:
        f.write(gen_coverage([classes11, classes12]))
    for sfx, prefix, unwraps, structs, funcs in families:
        head, body, wbody = tables[sfx]
        outputs = [("tritonUnwrap%s.h" % sfx, gen_unwrap(sfx, unwraps)),
                   ("tritonConvert%s.h" % sfx, gen_convert(ddi, sfx, structs)),
                   ("tritonDdiGen%s.h" % sfx, gen_protos(sfx, prefix, funcs) + head)]
        unknown = set(LAYER[sfx]) - {name for name, _, _, _ in funcs}
        if unknown:
            raise SystemExit("triton_ddi_gen: LAYER names no entry point: %s" % sorted(unknown))
        for layer in LAYERS:
            mine = [f for f in funcs if LAYER[sfx].get(f[0], "translate") == layer]
            # The table fills go with the translation, but for the slots of the
            # winsys's entry points, which go with the winsys.
            text = gen_funcs(ddi, sfx, prefix, LAYER_INCLUDE[sfx][layer], unwraps, structs,
                             mine) + {"translate": body, "winsys": wbody}.get(layer, "")
            outputs.append(("tritonDdiGen%s_%s.c" % (sfx, layer), text))
        for fname, text in outputs:
            with open(os.path.join(a.outdir, fname), "w") as f:
                f.write(text)


if __name__ == "__main__":
    main()
