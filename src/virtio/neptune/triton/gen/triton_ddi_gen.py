#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""Generate Triton's DDI entry points, structure conversions and handle accessors.

    triton_ddi_gen.py --outdir DIR -- <clang and driver compilation flags>

Read the SDK headers through ddi_headers.py. For each DDI family, emit the
unwrap, conversion and entry point headers and separate source files for
the translation and winsys layers. D3D12 output files use the 12 suffix.

The tables in FAMILIES describe calls that translate arguments and invoke
the host API. Stateful operations such as resource creation, queries and
presentation use handwritten entry points and can reuse the conversions.
"""

import argparse
import os
import re

import ddi_headers

# ---------------------------------------------------------------------------
# Handles: (DDI handle type, unwrapped type) -> (driver structure, expression).
# The expression sees the driver structure as `p`.  `nullable` handles may
# carry a NULL pDrvPrivate (the runtime unbinds with one).
# ---------------------------------------------------------------------------
UNWRAPS = [
    ("D3D10DDI_HDEVICE", "ID3D11DeviceContext4", "TRITON_DEVICE_CORE", "p->context", False),
    ("D3D10DDI_HDEVICE", "ID3D11Device5", "TRITON_DEVICE_CORE", "p->device", False),
    ("D3D10DDI_HRESOURCE", "ID3D11Buffer", "TRITON_RESOURCE_CORE", "(ID3D11Buffer *)p->resource", True),
    ("D3D10DDI_HRESOURCE", "ID3D11Resource", "TRITON_RESOURCE_CORE", "p->resource", True),
    ("D3D10DDI_HRENDERTARGETVIEW", "ID3D11RenderTargetView", "TRITON_VIEW", "(ID3D11RenderTargetView *)p->rtv", True),
    ("D3D10DDI_HDEPTHSTENCILVIEW", "ID3D11DepthStencilView", "TRITON_VIEW", "p->dsv", True),
    ("D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView", "TRITON_VIEW", "(ID3D11ShaderResourceView *)p->srv", True),
    ("D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView", "TRITON_VIEW", "(ID3D11UnorderedAccessView *)p->uav", True),
    ("D3D10DDI_HSAMPLER", "ID3D11SamplerState", "TRITON_SAMPLER", "p->state", True),
    ("D3D10DDI_HQUERY", "ID3D11Asynchronous", "TRITON_QUERY", "(ID3D11Asynchronous *)p->query", True),
    ("D3D10DDI_HQUERY", "ID3D11Predicate", "TRITON_QUERY", "(ID3D11Predicate *)p->query", True),
    ("D3D10DDI_HDEPTHSTENCILSTATE", "ID3D11DepthStencilState", "TRITON_DEPTHSTENCILSTATE",
     "p->state", True),
    ("D3D10DDI_HSHADER", "ID3D11HullShader", "TRITON_SHADER", "p->hs", True),
    ("D3D10DDI_HSHADER", "ID3D11ComputeShader", "TRITON_SHADER", "p->cs", True),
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
# those of the DDI table slot the entry point goes in: "pfn" + name.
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
    # Translate only format bits with matching semantics.
    # triton_check_format_support handles render targets and multisampling
    # separately for depth and typeless formats.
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
    # A graphics queue also supports compute and copy operations.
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

# Clamp anisotropy to the API range of 1 through 16. The runtime can pass
# arbitrary values when the filter ignores this field.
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
               "TextureLayout": "host selects the texture layout"}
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
# Represent a cube as a flagged 2D array. Default to six faces when the
# runtime omits the count.
DESCS["TEXTURECUBE_DESC"] = dict(
    resource_desc("D3D11_TEXTURE2D_DESC",
                  {"Width": mip0("TexelWidth"), "Height": mip0("TexelHeight"),
                   "ArraySize": "in->ArraySize ? in->ArraySize : 6"},
                  {"ByteStride": NOT_A_BUFFER}),
    after=["out->MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;"])

BUFFER12 = "in->ResourceType == D3D12DDI_RT_BUFFER"

ONE_NODE = "0"      # single-adapter device

# Structures the DDI and the API lay out alike, of which arrays are handed
# on by a cast: an assertion that they are the same size, and the generation
# fails unless their members are the same.
CASTS12 = [("D3D12DDI_SAMPLE_POSITION", "D3D12_SAMPLE_POSITION"),
           ("D3D12DDI_CPU_DESCRIPTOR_HANDLE", "D3D12_CPU_DESCRIPTOR_HANDLE"),
           ("D3D12DDI_VIEWPORT", "D3D12_VIEWPORT")]

DESCS12 = {
    # The parts of a root signature.  A parameter is one of three by its
    # type, and its table points into an array the creation lays out
    # (triton_pipeline12.c).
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
        "dropped": {"ByteSize": "included in the heap description",
                    "Alignment": "included in the heap description",
                    "Flags": "included in the heap description",
                    "CreationNodeMask": "single-adapter device",
                    "VisibleNodeMask": "single-adapter device"}},
    # D3D12DDI_RECT and D3D12_RECT are both RECT.
    "DISCARD_REGION": {"ddi": "D3D12DDIARG_DISCARD_RESOURCE_0003",
                       "api": "D3D12_DISCARD_REGION",
                       "override": {"pRects": "in->pRects"}},
    "QUERY_HEAP_DESC": {"ddi": "D3D12DDIARG_CREATE_QUERY_HEAP_0001",
                        "api": "D3D12_QUERY_HEAP_DESC", "override": {"NodeMask": ONE_NODE},
                        "dropped": {"NodeMask": "single-adapter device"}},
    "DESCRIPTOR_HEAP_DESC": {"ddi": "D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001",
                             "api": "D3D12_DESCRIPTOR_HEAP_DESC",
                             "override": {"NodeMask": ONE_NODE},
                             "dropped": {"NodeMask": "single-adapter device"}},
    # Treat buffers as one row of bytes regardless of the texture fields.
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
            "ReuseBufferGPUVA": "host controls buffer placement",
            "InitialResourceState": "the creation is given the state beside this",
            "pRowMajorLayout": "host selects the texture layout",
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
    """Return the union cases shared by RTV, DSV, UAV and SRV descriptors."""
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
# view's own range when there is none (a null view): triton12_array_view in translate/triton_core12.h.
DIMS12 = {"1D": "D3D12DDI_RD_TEXTURE1D", "2D": "D3D12DDI_RD_TEXTURE2D",
          "3D": "D3D12DDI_RD_TEXTURE3D", "CUBE": "D3D12DDI_RD_TEXTURECUBE"}
VIEW_PARAMS12 = "const TRITON12_RESOURCE_CORE *r"
ARRAY12_1 = "triton12_array_view(r, in->Tex1D.ArraySize, in->Tex1D.FirstArraySlice)"
ARRAY12_2 = "triton12_array_view(r, in->Tex2D.ArraySize, in->Tex2D.FirstArraySlice)"
CUBES12 = "triton12_cube_array_view(r, in->TexCube.NumCubes, in->TexCube.First2DArrayFace)"
MS12 = "r && r->desc.SampleDesc.Count > 1"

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
            "D3D10_DDI_BIND_PRESENT": "RENDER_TARGET suffices for back buffers",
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

HDEV = "device"
CTX = "ID3D11DeviceContext4"
VP_MAX = "D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE"
# D3D11_1_DDI_COPY_FLAGS has TILEABLE, which D3D11_COPY_FLAGS does not.
COPY_FLAGS = "copy_flags & (D3D11_COPY_NO_OVERWRITE | D3D11_COPY_DISCARD)"

# Resolve shader and blend state dependencies at draw time.
PREPARE_DRAW = ("call", "triton_prepare_draw(device)")

FUNCS = [
    ("SetViewports",
     [HDEV, "num_viewports", "clear_viewports",
      "ddi_viewports"],
     [("unused", "clear_viewports"),
      ("convert_many", "VIEWPORT", "ddi_viewports", "viewports", "num_viewports", VP_MAX),
      ("invoke", CTX, "device", "RSSetViewports", ["num_viewports", "viewports"])]),

    ("SetScissorRects",
     [HDEV, "num_rects", "clear_rects",
      "ddi_rects"],
     [("unused", "clear_rects"),
      ("convert_many", "RECT", "ddi_rects", "rects", "num_rects", VP_MAX),
      ("invoke", CTX, "device", "RSSetScissorRects", ["num_rects", "rects"])]),

    ("IaSetTopology",
     [HDEV, "topology"],
     [("skip_if", "topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_UNDEFINED",
       "The runtime may pass UNDEFINED during teardown; D3D11 rejects it."),
      ("invoke", CTX, "device", "IASetPrimitiveTopology",
       ["(D3D11_PRIMITIVE_TOPOLOGY)topology"])]),

    ("IaSetVertexBuffers",
     [HDEV, "start_slot", "num_buffers",
      "buffer_handles",
      "strides", "offsets"],
     [("range", "start_slot", "num_buffers", "D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT"),
      ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "buffer_handles", "buffers",
       "num_buffers", "D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT"),
      ("invoke", CTX, "device", "IASetVertexBuffers",
       ["start_slot", "num_buffers", "buffers", "strides", "offsets"])]),

    ("IaSetIndexBuffer",
     [HDEV, "buffer_handle", "format",
      "offset"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "buffer_handle", "buffer"),
      ("invoke", CTX, "device", "IASetIndexBuffer", ["buffer", "format", "offset"])]),

    ("Draw",
     [HDEV, "vertex_count", "start_vertex_location"],
     [PREPARE_DRAW,
      ("invoke", CTX, "device", "Draw", ["vertex_count", "start_vertex_location"])]),

    ("DrawIndexed",
     [HDEV, "index_count", "start_index_location",
      "base_vertex_location"],
     [PREPARE_DRAW,
      ("invoke", CTX, "device", "DrawIndexed",
       ["index_count", "start_index_location", "base_vertex_location"])]),

    ("DrawInstanced",
     [HDEV, "vertex_count_per_instance", "instance_count",
      "start_vertex_location", "start_instance_location"],
     [PREPARE_DRAW,
      ("invoke", CTX, "device", "DrawInstanced",
       ["vertex_count_per_instance", "instance_count", "start_vertex_location",
        "start_instance_location"])]),

    ("DrawIndexedInstanced",
     [HDEV, "index_count_per_instance", "instance_count",
      "start_index_location", "base_vertex_location",
      "start_instance_location"],
     [PREPARE_DRAW,
      ("invoke", CTX, "device", "DrawIndexedInstanced",
       ["index_count_per_instance", "instance_count", "start_index_location",
        "base_vertex_location", "start_instance_location"])]),

    ("DrawAuto", [HDEV],
     [PREPARE_DRAW,
      ("invoke", CTX, "device", "DrawAuto", [])]),

    ("DrawInstancedIndirect",
     [HDEV, "buffer_for_args", "offset"],
     [PREPARE_DRAW,
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "buffer_for_args", "buffer"),
      ("invoke", CTX, "device", "DrawInstancedIndirect", ["buffer", "offset"])]),

    ("DrawIndexedInstancedIndirect",
     [HDEV, "buffer_for_args", "offset"],
     [PREPARE_DRAW,
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "buffer_for_args", "buffer"),
      ("invoke", CTX, "device", "DrawIndexedInstancedIndirect", ["buffer", "offset"])]),

    ("Dispatch",
     [HDEV, "X", "Y", "Z"],
     [("invoke", CTX, "device", "Dispatch", ["X", "Y", "Z"])]),

    ("DispatchIndirect",
     [HDEV, "buffer_for_args", "offset"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "buffer_for_args", "buffer"),
      ("invoke", CTX, "device", "DispatchIndirect", ["buffer", "offset"])]),

    ("SoSetTargets",
     [HDEV, "num_buffers", "clear_targets",
      "buffer_handles", "ddi_offsets"],
     # ClearTargets counts slots to unbind after NumBuffers.
     [("unused", "clear_targets"),
      ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "buffer_handles", "buffers",
       "num_buffers", "D3D11_SO_BUFFER_SLOT_COUNT"),
      ("copy_many_or_zero", "UINT", "ddi_offsets", "offsets", "num_buffers",
       "D3D11_SO_BUFFER_SLOT_COUNT"),
      ("invoke", CTX, "device", "SOSetTargets", ["num_buffers", "buffers", "offsets"])]),

    ("ClearRenderTargetView",
     [HDEV, "render_target_view", "color_rgba"],
     [("unwrap", "D3D10DDI_HRENDERTARGETVIEW", "ID3D11RenderTargetView",
       "render_target_view", "view"),
      ("call", "triton_mark_written_rtv(device, render_target_view)"),
      ("invoke", CTX, "device", "ClearRenderTargetView", ["view", "color_rgba"])]),

    ("ClearDepthStencilView",
     [HDEV, "depth_stencil_view", "flags",
      "depth", "stencil"],
     # The DDI's clear flags have the layout of D3D11_CLEAR_DEPTH/_STENCIL.
     [("unwrap", "D3D10DDI_HDEPTHSTENCILVIEW", "ID3D11DepthStencilView",
       "depth_stencil_view", "view"),
      ("invoke", CTX, "device", "ClearDepthStencilView",
       ["view", "flags", "depth", "stencil"])]),

    ("ClearUnorderedAccessViewUint",
     [HDEV, "unordered_access_view",
      "values"],
     [("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "unordered_access_view", "view"),
      ("call", "triton_mark_written_uav(device, unordered_access_view)"),
      ("invoke", CTX, "device", "ClearUnorderedAccessViewUint", ["view", "values"])]),

    ("ClearUnorderedAccessViewFloat",
     [HDEV, "unordered_access_view",
      "values"],
     [("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "unordered_access_view", "view"),
      ("call", "triton_mark_written_uav(device, unordered_access_view)"),
      ("invoke", CTX, "device", "ClearUnorderedAccessViewFloat", ["view", "values"])]),

    ("CopyStructureCount",
     [HDEV, "dst_buffer", "dst_aligned_byte_offset",
      "src_view"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "dst_buffer", "buffer"),
      ("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "src_view", "view"),
      ("invoke", CTX, "device", "CopyStructureCount",
       ["buffer", "dst_aligned_byte_offset", "view"])]),

    ("GenMips",
     [HDEV, "shader_resource_view"],
     [("unwrap", "D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView",
       "shader_resource_view", "view"),
      ("call", "triton_mark_written_srv(device, shader_resource_view)"),
      ("invoke", CTX, "device", "GenerateMips", ["view"])]),

    ("CsSetUnorderedAccessViews",
     [HDEV, "start_slot", "num_views",
      "view_handles",
      "uav_initial_counts"],
     [("range", "start_slot", "num_views", "D3D11_1_UAV_SLOT_COUNT"),
      ("unwrap_many", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "view_handles", "views", "num_views", "D3D11_1_UAV_SLOT_COUNT"),
      # Written by the dispatches which follow, as far as the next flush
      # takes what was written.
      ("call", "triton_mark_written_uavs(device, view_handles, num_views)"),
      ("invoke", CTX, "device", "CSSetUnorderedAccessViews",
       ["start_slot", "num_views", "views", "uav_initial_counts"])]),

    ("ResourceUpdateSubresourceUP",
     [HDEV, "dst_resource", "dst_subresource",
      "ddi_dst_box", "sys_mem_up",
      "row_pitch", "depth_pitch", "copy_flags"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "dst_resource", "dst"),
      ("convert_opt", "BOX", "ddi_dst_box", "dst_box"),
      ("call", "triton_mark_written_resource(device, dst_resource)"),
      ("invoke", CTX, "device", "UpdateSubresource1",
       ["dst", "dst_subresource", "dst_box", "sys_mem_up", "row_pitch", "depth_pitch",
        COPY_FLAGS])]),

    ("ResourceCopy",
     [HDEV, "dst_resource", "src_resource"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "dst_resource", "dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "src_resource", "src"),
      ("call", "triton_mark_written_resource(device, dst_resource)"),
      ("invoke", CTX, "device", "CopyResource", ["dst", "src"])]),

    ("ResourceCopyRegion",
     [HDEV, "dst_resource", "dst_subresource",
      "dst_x", "dst_y", "dst_z",
      "src_resource", "src_subresource",
      "ddi_src_box", "copy_flags"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "dst_resource", "dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "src_resource", "src"),
      ("convert_opt", "BOX", "ddi_src_box", "src_box"),
      ("call", "triton_mark_written_resource(device, dst_resource)"),
      ("invoke", CTX, "device", "CopySubresourceRegion1",
       ["dst", "dst_subresource", "dst_x", "dst_y", "dst_z", "src", "src_subresource",
        "src_box", COPY_FLAGS])]),

    ("ResourceResolveSubresource",
     [HDEV, "dst_resource", "dst_subresource",
      "src_resource", "src_subresource",
      "resolve_format"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "dst_resource", "dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "src_resource", "src"),
      ("call", "triton_mark_written_resource(device, dst_resource)"),
      ("invoke", CTX, "device", "ResolveSubresource",
       ["dst", "dst_subresource", "src", "src_subresource", "resolve_format"])]),

    ("QueryBegin",
     [HDEV, "query_handle"],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Asynchronous", "query_handle", "query"),
      ("invoke", CTX, "device", "Begin", ["query"])]),

    ("QueryEnd",
     [HDEV, "query_handle"],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Asynchronous", "query_handle", "query"),
      ("invoke", CTX, "device", "End", ["query"])]),

    ("SetPredication",
     [HDEV, "query", "predicate_value"],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Predicate", "query", "predicate"),
      ("invoke", CTX, "device", "SetPredication", ["predicate", "predicate_value"])]),

    ("SetResourceMinLOD",
     [HDEV, "resource_handle", "min_lod"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "resource_handle", "resource"),
      ("invoke", CTX, "device", "SetResourceMinLOD", ["resource", "min_lod"])]),

    ("SetDepthStencilState",
     [HDEV, "state_handle", "stencil_ref"],
     [("unwrap", "D3D10DDI_HDEPTHSTENCILSTATE", "ID3D11DepthStencilState", "state_handle", "state"),
      ("invoke", CTX, "device", "OMSetDepthStencilState", ["state", "stencil_ref"])]),

    # The other stages keep state for the input layout, stream output or TIR.
    ("HsSetShader",
     [HDEV, "shader_handle"],
     [("unwrap", "D3D10DDI_HSHADER", "ID3D11HullShader", "shader_handle", "shader"),
      ("invoke", CTX, "device", "HSSetShader", ["shader", "NULL", "0"])]),

    ("CsSetShader",
     [HDEV, "shader_handle"],
     [("unwrap", "D3D10DDI_HSHADER", "ID3D11ComputeShader", "shader_handle", "shader"),
      ("invoke", CTX, "device", "CSSetShader", ["shader", "NULL", "0"])]),
]

FUNCS += [
    # The domain shader is remembered for the geometry shader made of it
    # when stream output is bound with none (triton_shader.c).
    ("ResourceUnmap",
     [HDEV, "resource_handle", "subresource"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "resource_handle", "resource"),
      ("skip_if", "!resource", "Skip Unmap if host resource creation failed."),
      ("invoke", CTX, "device", "Unmap", ["resource", "subresource"])]),

    ("ResourceIsStagingBusy", [HDEV, "resource"],
     [("unused", "device"), ("unused", "resource"),
      # Report idle here and let Map enforce DONOTWAIT. A speculative Map
      # would reuse storage that can still belong to the application.
      ("return", "FALSE")]),

    ("RetrieveShaderComment", [HDEV, "shader", "buffer", "character_count"],
     [("unused", "device"), ("unused", "shader"),
      # Return an empty shader description.
      ("call", "if (character_count && *character_count && buffer)\n        buffer[0] = L'\\0'"),
      ("call", "if (character_count)\n        *character_count = 1"),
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
    size_of("CalcPrivateShaderResourceViewSize", "TRITON_VIEW"),
    size_of("CalcPrivateRenderTargetViewSize", "TRITON_VIEW"),
    size_of("CalcPrivateDepthStencilViewSize", "TRITON_VIEW"),
    size_of("CalcPrivateUnorderedAccessViewSize", "TRITON_VIEW"),
    size_of("CalcPrivateElementLayoutSize", "TRITON_ELEMENT_LAYOUT"),
    size_of("CalcPrivateShaderSize", "TRITON_SHADER"),
    size_of("CalcPrivateTessellationShaderSize", "TRITON_SHADER"),
    size_of("CalcPrivateGeometryShaderWithStreamOutput", "TRITON_SHADER"),
    size_of("CalcPrivateQuerySize", "TRITON_QUERY"),
    size_of("CalcPrivateBlendStateSize", "TRITON_BLENDSTATE"),
    size_of("CalcPrivateDepthStencilStateSize", "TRITON_DEPTHSTENCILSTATE"),
    size_of("CalcPrivateRasterizerStateSize", "TRITON_RASTERIZERSTATE"),
    size_of("CalcPrivateSamplerSize", "TRITON_SAMPLER"),

    # The runtime can call shader cache slots even when
    # RequestRuntimeShaderCache is false. The host owns the cache, so provide
    # only the minimum nonzero session size.
    ("CalcPrivateShaderCacheSessionSize", None,
     [("unused_all",), ("return", "sizeof(void *)")]),
    ("CreateShaderCacheSession", None, [("unused_all",)]),
    ("DestroyShaderCacheSession", None, [("unused_all",)]),
    ("SetShaderCacheSession", None, [("unused_all",)]),

    # Its destruction is by hand: the device remembers the bound one.
    ("CreateBlendState", [HDEV, "ddi_desc", "state", "rt_state"],
     [("unused", "rt_state"), ("construct", "TRITON_BLENDSTATE", "state", "s"),
      ("convert_desc", "BLEND_DESC1", "ddi_desc", "desc"),
      ("invoke_hr", DEV, HDEV, "CreateBlendState1", ["&desc", "&s->state"]),
      ("on_fail", "create_error", "s->state")]),

    ("CreateDepthStencilState", [HDEV, "ddi_desc", "state", "rt_state"],
     [("unused", "rt_state"), ("construct", "TRITON_DEPTHSTENCILSTATE", "state", "s"),
      ("convert_desc", "DEPTH_STENCIL_DESC", "ddi_desc", "desc"),
      ("invoke_hr", DEV, HDEV, "CreateDepthStencilState", ["&desc", "&s->state"]),
      ("on_fail", "create_error", "s->state")]),
    ("DestroyDepthStencilState", [HDEV, "state"],
     [("unused", "device"),
      ("release", "TRITON_DEPTHSTENCILSTATE", "state", "state", "ID3D11DepthStencilState")]),

    ("CreateRasterizerState", [HDEV, "ddi_desc", "state", "rt_state"],
     [("unused", "rt_state"), ("construct", "TRITON_RASTERIZERSTATE", "state", "s"),
      # The forced sample count decides whether a pixel shader bound with
      # this state has its coverage input patched.
      ("call", "s->forced_sample_count = ddi_desc->ForcedSampleCount"),
      ("convert_desc", "RASTERIZER_DESC2", "ddi_desc", "desc"),
      ("invoke_hr", DEV, HDEV, "CreateRasterizerState2", ["&desc", "&s->state"]),
      ("on_fail", "create_error", "s->state")]),
    ("DestroyRasterizerState", [HDEV, "state"],
     [("unused", "device"),
      ("release", "TRITON_RASTERIZERSTATE", "state", "state", "ID3D11RasterizerState2")]),

    ("CreateSampler", [HDEV, "ddi_desc", "sampler", "rt_sampler"],
     [("unused", "rt_sampler"), ("construct", "TRITON_SAMPLER", "sampler", "s"),
      ("convert_desc", "SAMPLER_DESC", "ddi_desc", "desc"),
      ("invoke_hr", DEV, HDEV, "CreateSamplerState", ["&desc", "&s->state"]),
      ("on_fail", "create_error", "s->state")]),
    ("DestroySampler", [HDEV, "sampler"],
     [("unused", "device"),
      ("release", "TRITON_SAMPLER", "sampler", "state", "ID3D11SamplerState")]),
]

# The same entry point for each shader stage.
STAGES = [("Vs", "VS"), ("Ps", "PS"), ("Gs", "GS"), ("Hs", "HS"), ("Ds", "DS"), ("Cs", "CS")]

CB_MAX = "D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT"

for ddi, api in STAGES:
    # The form since D3D11.1, which has a range of constants for each buffer.
    FUNCS.append((
        ddi + "SetConstantBuffers",
        [HDEV, "start_slot", "num_buffers",
         "buffer_handles",
         "first_constant", "num_constants"],
        [("range", "start_slot", "num_buffers", CB_MAX),
         ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "buffer_handles", "buffers",
          "num_buffers", CB_MAX),
         ("invoke", CTX, "device", api + "SetConstantBuffers1",
          ["start_slot", "num_buffers", "buffers", "first_constant", "num_constants"])]))
    FUNCS.append((
        ddi + "SetShaderResources",
        [HDEV, "start_slot", "num_views",
         "view_handles"],
        [("range", "start_slot", "num_views", "D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT"),
         ("unwrap_many", "D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView",
          "view_handles", "views", "num_views", "D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT"),
         ("invoke", CTX, "device", api + "SetShaderResources",
          ["start_slot", "num_views", "views"])]))
    FUNCS.append((
        ddi + "SetSamplers",
        [HDEV, "start_slot", "num_samplers",
         "sampler_handles"],
        [("range", "start_slot", "num_samplers", "D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT"),
         ("unwrap_many", "D3D10DDI_HSAMPLER", "ID3D11SamplerState",
          "sampler_handles", "samplers", "num_samplers", "D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT"),
         ("invoke", CTX, "device", api + "SetSamplers",
          ["start_slot", "num_samplers", "samplers"])]))

# ---------------------------------------------------------------------------
# D3D12: the command list.  The handle of a list is never NULL, and neither is
# its host list while the runtime records into it.
# ---------------------------------------------------------------------------
UNWRAPS12 = [
    ("D3D12DDI_HCOMMANDLIST", "ID3D12GraphicsCommandList10", "TRITON12_LIST", "p->list", False),
    ("D3D12DDI_HDEVICE", "ID3D12Device14", "TRITON12_DEVICE_CORE", "p->device", False),
    ("D3D12DDI_HRESOURCE", "ID3D12Resource", "TRITON12_RESOURCE_CORE", "p->resource", True),
    ("D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "TRITON12_QUERYHEAP", "p->heap", True),
    # Their driver structures are private to triton_pipeline12.c.
    ("D3D12DDI_HPIPELINESTATE", "ID3D12PipelineState", None, "triton12_pso(h)", True),
    ("D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", None, "triton12_root_sig(h)", True),
]

# The descriptor handles hold a host address: copied as they are.
STRUCTS12 = {
    "CPU_DESCRIPTOR_HANDLE": ("D3D12DDI", "D3D12", ["ptr"]),
    "GPU_DESCRIPTOR_HANDLE": ("D3D12DDI", "D3D12", ["ptr"]),
}

HLIST = "list"
LIST = "ID3D12GraphicsCommandList10"

FUNCS12 = [
    ("OmSetBlendFactor", [HLIST, "blend_factor"],
     [("invoke", LIST, "list", "OMSetBlendFactor", ["blend_factor"])]),

    ("OmSetStencilRef", [HLIST, "stencil_ref"],
     [("invoke", LIST, "list", "OMSetStencilRef", ["stencil_ref"])]),

    ("SetPipelineState", [HLIST, "pso_handle"],
     [("unwrap", "D3D12DDI_HPIPELINESTATE", "ID3D12PipelineState", "pso_handle", "pso"),
      # The runtime can pass NULL during ClearState. Skip SetPipelineState in
      # that case. A draw or dispatch requires a subsequent valid binding.
      ("skip_if", "!pso", "ClearState without a pipeline state: nothing to set."),
      ("invoke", LIST, "list", "SetPipelineState", ["pso"])]),

    ("SetGraphicsRootSignature", [HLIST, "rs"],
     [("skip_if", "!rs.pDrvPrivate",
       "ClearState supplies a null root signature that the host cannot bind."),
      ("unwrap", "D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", "rs", "root_sig"),
      ("invoke", LIST, "list", "SetGraphicsRootSignature", ["root_sig"])]),

    ("SetComputeRootSignature", [HLIST, "rs"],
     [("skip_if", "!rs.pDrvPrivate",
       "ClearState supplies a null root signature that the host cannot bind."),
      ("unwrap", "D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", "rs", "root_sig"),
      ("invoke", LIST, "list", "SetComputeRootSignature", ["root_sig"])]),

    ("IaSetTopology", [HLIST, "topo"],
     [("invoke", LIST, "list", "IASetPrimitiveTopology", ["(D3D12_PRIMITIVE_TOPOLOGY)topo"])]),

    ("RsSetViewports", [HLIST, "count", "viewports"],
     [("skip_if", "!count || !viewports", "Nothing to set."),
      ("invoke", LIST, "list", "RSSetViewports",
       ["count", "(const D3D12_VIEWPORT *)viewports"])]),

    ("RsSetScissorRects", [HLIST, "count", "rects"],
     [("skip_if", "!count || !rects", "Nothing to set."),
      ("invoke", LIST, "list", "RSSetScissorRects", ["count", "(const D3D12_RECT *)rects"])]),

    ("ClearRenderTargetView",
     [HLIST, "view", "color",
      "num_rects", "rects"],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "view", "cpu"),
      ("call", "t12_list_view((PTRITON12_LIST)list.pDrvPrivate, TRITON12_SHADOW_RTV, 0, &cpu)"),
      ("invoke", LIST, "list", "ClearRenderTargetView",
       ["cpu", "color", "num_rects", "(const D3D12_RECT *)rects"])]),

    ("ClearDepthStencilView",
     [HLIST, "view", "flags", "depth",
      "stencil", "num_rects", "rects"],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "view", "cpu"),
      ("call", "t12_list_view((PTRITON12_LIST)list.pDrvPrivate, TRITON12_SHADOW_DSV, 0, &cpu)"),
      ("invoke", LIST, "list", "ClearDepthStencilView",
       ["cpu", "(D3D12_CLEAR_FLAGS)flags", "depth", "stencil", "num_rects",
        "(const D3D12_RECT *)rects"])]),

    ("DrawInstanced",
     [HLIST, "vertex_count_per_instance", "instance_count",
      "start_vertex_location", "start_instance_location"],
     [("invoke", LIST, "list", "DrawInstanced",
       ["vertex_count_per_instance", "instance_count", "start_vertex_location",
        "start_instance_location"])]),

    ("DrawIndexedInstanced",
     [HLIST, "index_count", "instance_count", "start_index",
      "base_vertex", "start_instance"],
     [("invoke", LIST, "list", "DrawIndexedInstanced",
       ["index_count", "instance_count", "start_index", "base_vertex", "start_instance"])]),

    ("Dispatch", [HLIST, "X", "Y", "Z"],
     [("invoke", LIST, "list", "Dispatch", ["X", "Y", "Z"])]),

    # A copy or a resolve names its destination for the list's submission
    # (t12_list_wrote): it may write a surface the kernel shows with no
    # barrier to say so (implicit promotion from COMMON).
    ("ResourceCopy", [HLIST, "dst_handle", "src_handle"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "dst_handle", "dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "src_handle", "src"),
      ("call", "t12_list_wrote((PTRITON12_LIST)list.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)dst_handle.pDrvPrivate, FALSE)"),
      ("invoke", LIST, "list", "CopyResource", ["dst", "src"])]),

    ("ResourceResolveSubresource",
     [HLIST, "dst_handle", "dst_sub", "src_handle",
      "src_sub", "format"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "dst_handle", "dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "src_handle", "src"),
      ("call", "t12_list_wrote((PTRITON12_LIST)list.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)dst_handle.pDrvPrivate, FALSE)"),
      ("invoke", LIST, "list", "ResolveSubresource", ["dst", "dst_sub", "src", "src_sub", "format"])]),

    # The views hold host GPU addresses in structures laid out as the API's.
    ("IASetIndexBuffer", [HLIST, "desc"],
     [("invoke", LIST, "list", "IASetIndexBuffer", ["(const D3D12_INDEX_BUFFER_VIEW *)desc"])]),

    ("IASetVertexBuffers",
     [HLIST, "start_slot", "num_views",
      "views"],
     [("invoke", LIST, "list", "IASetVertexBuffers",
       ["start_slot", "num_views", "(const D3D12_VERTEX_BUFFER_VIEW *)views"])]),

    ("SOSetTargets",
     [HLIST, "start_slot", "num_views",
      "views"],
     [("invoke", LIST, "list", "SOSetTargets",
       ["start_slot", "num_views", "(const D3D12_STREAM_OUTPUT_BUFFER_VIEW *)views"])]),

    ("ClearUnorderedAccessViewUint",
     [HLIST, "gpu_handle",
      "cpu_handle", "resource_handle",
      "values", "num_rects", "rects"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "resource_handle", "resource"),
      ("convert", "GPU_DESCRIPTOR_HANDLE", "gpu_handle", "gpu"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "cpu_handle", "cpu"),
      ("call", "t12_list_view((PTRITON12_LIST)list.pDrvPrivate, TRITON12_SHADOW_UAV, 0, &cpu)"),
      ("invoke", LIST, "list", "ClearUnorderedAccessViewUint",
       ["gpu", "cpu", "resource", "values", "num_rects", "(const D3D12_RECT *)rects"])]),

    ("ClearUnorderedAccessViewFloat",
     [HLIST, "gpu_handle",
      "cpu_handle", "resource_handle",
      "values", "num_rects", "rects"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "resource_handle", "resource"),
      ("convert", "GPU_DESCRIPTOR_HANDLE", "gpu_handle", "gpu"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "cpu_handle", "cpu"),
      ("call", "t12_list_view((PTRITON12_LIST)list.pDrvPrivate, TRITON12_SHADOW_UAV, 0, &cpu)"),
      ("invoke", LIST, "list", "ClearUnorderedAccessViewFloat",
       ["gpu", "cpu", "resource", "values", "num_rects", "(const D3D12_RECT *)rects"])]),

    ("BeginQuery",
     [HLIST, "heap_handle", "type", "index"],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "heap_handle", "heap"),
      ("invoke", LIST, "list", "BeginQuery", ["heap", "(D3D12_QUERY_TYPE)type", "index"])]),

    ("EndQuery",
     [HLIST, "heap_handle", "type", "index"],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "heap_handle", "heap"),
      ("invoke", LIST, "list", "EndQuery", ["heap", "(D3D12_QUERY_TYPE)type", "index"])]),

    ("ResolveQueryData",
     [HLIST, "heap_handle", "type", "start",
      "count", "dest_handle", "offset"],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "heap_handle", "heap"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "dest_handle", "dest"),
      ("invoke", LIST, "list", "ResolveQueryData",
       ["heap", "(D3D12_QUERY_TYPE)type", "start", "count", "dest", "offset"])]),

    # A NULL buffer turns predication off.
    ("SetPredication",
     [HLIST, "buffer_handle", "offset",
      "op"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "buffer_handle", "buffer"),
      ("invoke", LIST, "list", "SetPredication", ["buffer", "offset", "(D3D12_PREDICATION_OP)op"])]),

    ("ExecuteBundle", [HLIST, "bundle_handle"],
     [("unwrap", "D3D12DDI_HCOMMANDLIST", LIST, "bundle_handle", "bundle"),
      ("invoke", LIST, "list", "ExecuteBundle", ["(ID3D12GraphicsCommandList *)bundle"])]),
]

DEV12 = "ID3D12Device14"

FUNCS12 += [
    # Answered from the client's own table after the first one.
    ("GetDescriptorSizeInBytes", ["device", "type"],
     [("return_invoke", DEV12, "device", "GetDescriptorHandleIncrementSize",
       ["(D3D12_DESCRIPTOR_HEAP_TYPE)type"])]),
]

# ---------------------------------------------------------------------------
# D3D12: the revisions of the DDI.  A later revision of an entry point adds a
# handle the driver has no use for, or members at the end of a structure
# which it reads the beginning of: each is the earlier one, called.
# ---------------------------------------------------------------------------
NO_PROTECTED = ("unused", "session")       # protected resources are not offered
RES_0003 = ("prefix", "D3D12DDIARG_CREATERESOURCE_0003", "ddi_res", "res")
FUNCS12 += [
    ("CalcPrivateOpenedHeapAndResourceSizes", ["device", "open", "session"],
     [NO_PROTECTED,
      ("return", "t12_calc_private_opened_heap_and_resource_sizes_impl(device, open)")]),
    ("OpenHeapAndResource",
     ["device", "open", "heap", "rt_resource", "session", "resource"],
     [NO_PROTECTED,
      ("return", "t12_open_heap_and_resource_impl(device, open, heap, rt_resource, resource)")]),
    # 0075 adds the mip region of sampler feedback, which is not offered.
    ("CalcPrivateHeapAndResourceSizes", ["device", "heap", "ddi_res", "session"],
     [NO_PROTECTED, RES_0003,
      ("return", "t12_calc_private_heap_and_resource_sizes_impl(device, heap, res)")]),
    ("CreateHeapAndResource",
     ["device", "heap", "heap_handle", "rt_resource", "ddi_res", "clear_values", "session",
      "resource"],
     [NO_PROTECTED, RES_0003,
      ("return", "t12_create_heap_and_resource_impl(device, heap, heap_handle, rt_resource, res,\n"
                 "                                    clear_values, resource)")]),
    ("CheckResourceAllocationInfo",
     ["device", "ddi_res", "flags", "alignment_restriction", "visible_node_mask", "info"],
     [RES_0003,
      ("call", "t12_check_resource_allocation_info_impl(device, res, flags, alignment_restriction,\n"
               "                                   visible_node_mask, info)")]),
    # 0075 adds the mesh and amplification shaders, which the creation reads
    # from the later structure.
    ("CreatePipelineState", ["device", "ddi_args", "pipeline_state", "rt_pipeline_state"],
     [("prefix", "D3D12DDIARG_CREATE_PIPELINE_STATE_0010", "ddi_args", "args"),
      ("return", "t12_create_pipeline_state_impl(device, args, ddi_args, pipeline_state,\n"
                 "                                      rt_pipeline_state)")]),
    # 0026 gives the shader's union a member for a mesh shader.
    ("CreateGeometryShaderWithStreamOutput", ["device", "args", "shader_handle"],
     [("prefix", "D3D12DDIARG_CREATE_SHADER_0010", "&args->CreateShader", "shader",
       "D3D12DDIARG_CREATE_SHADER_0026"),
      ("call", "t12_create_gs_with_so_common(device, shader, args->pOutputStreamDecl,\n"
               "                            args->NumEntries, args->BufferStridesInBytes,\n"
               "                            args->NumStrides, args->RasterizedStream, shader_handle)")]),
]

FUNCS12 += [
    ("CopyBufferRegion", [HLIST, "dst", "src", "src_bytes"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "dst.BaseAddress.UMD.hResource",
       "dst_res"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "src.BaseAddress.UMD.hResource",
       "src_res"),
      ("call", "t12_list_wrote((PTRITON12_LIST)list.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)dst.BaseAddress.UMD.hResource.pDrvPrivate, FALSE)"),
      ("invoke", LIST, "list", "CopyBufferRegion",
       ["dst_res", "dst.BaseAddress.UMD.Offset", "src_res", "src.BaseAddress.UMD.Offset",
        "src_bytes"])]),

    ("DiscardResource", [HLIST, "resource_handle", "args"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "resource_handle", "resource"),
      ("skip_if", "!resource", "Skip the discard if host resource creation failed."),
      ("call", "t12_list_wrote((PTRITON12_LIST)list.pDrvPrivate, "
               "(TRITON12_RESOURCE_CORE *)resource_handle.pDrvPrivate, FALSE)"),
      ("convert_opt", "DISCARD_REGION", "args", "region"),
      ("invoke", LIST, "list", "DiscardResource", ["resource", "region"])]),

    ("OMSetDepthBounds", [HLIST, "min", "max"],
     [("invoke", LIST, "list", "OMSetDepthBounds", ["min", "max"])]),

    ("SetSamplePositions", [HLIST, "num_samples_per_pixel", "num_pixels", "positions"],
     [("invoke", LIST, "list", "SetSamplePositions",
       ["num_samples_per_pixel", "num_pixels", "(D3D12_SAMPLE_POSITION *)positions"])]),

    ("DispatchMesh", [HLIST, "X", "Y", "Z"],
     [("invoke", LIST, "list", "DispatchMesh", ["X", "Y", "Z"])]),

    # A descriptor handle holds the host's value (STRUCTS12).
    ("CopyDescriptors",
     ["device", "num_dest", "dest_starts", "dest_sizes", "num_src", "src_starts",
      "src_sizes", "type"],
     [("convert_enum", "DESCRIPTOR_HEAP_TYPE", "type", "heap_type"),
      ("call", "t12_shadow_copy(triton12_core(device), num_dest, (const SIZE_T *)dest_starts, "
               "dest_sizes, num_src, (const SIZE_T *)src_starts, src_sizes, heap_type)"),
      ("invoke", DEV12, "device", "CopyDescriptors",
       ["num_dest", "(const D3D12_CPU_DESCRIPTOR_HANDLE *)dest_starts", "dest_sizes",
        "num_src", "(const D3D12_CPU_DESCRIPTOR_HANDLE *)src_starts", "src_sizes",
        "heap_type"])]),

    ("CopyDescriptorsSimple", ["device", "num", "dest", "src", "type"],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "dest", "api_dest"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "src", "api_src"),
      ("convert_enum", "DESCRIPTOR_HEAP_TYPE", "type", "heap_type"),
      ("call", "t12_shadow_copy(triton12_core(device), 1, &api_dest.ptr, &num, 1, &api_src.ptr, "
               "&num, heap_type)"),
      ("invoke", DEV12, "device", "CopyDescriptorsSimple",
       ["num", "api_dest", "api_src", "heap_type"])]),

    ("CreateSampler", ["device", "args", "dest"],
     [("skip_if", "!args->pSamplerDesc", "Creating a sampler requires a description."),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "dest", "api_dest"),
      ("convert_desc", "SAMPLER_DESC", "args->pSamplerDesc", "desc"),
      ("invoke", DEV12, "device", "CreateSampler", ["&desc", "api_dest"])]),

    size_of("CalcPrivateShaderSize", "TRITON12_SHADER"),
    size_of("CalcPrivateMeshShaderSize", "TRITON12_SHADER"),
    size_of("CalcPrivateGeometryShaderWithStreamOutput", "TRITON12_SHADER"),
    size_of("CalcPrivateElementLayoutSize", "TRITON12_ELAYOUT"),
    size_of("CalcPrivateBlendStateSize", "TRITON12_BLEND"),
    size_of("CalcPrivateDepthStencilStateSize", "TRITON12_DS"),
    size_of("CalcPrivateRasterizerStateSize", "TRITON12_RASTER"),
    size_of("CalcPrivateRootSignatureSize", "TRITON12_ROOTSIG"),
    size_of("CalcPrivatePipelineStateSize", "TRITON12_PSO"),
    size_of("CalcPrivateCommandPoolSize", "TRITON12_POOL"),
    size_of("CalcPrivateCommandRecorderSize", "TRITON12_RECORDER"),
    size_of("CalcPrivateCommandListSize", "TRITON12_LIST"),
    size_of("CalcPrivateQueryHeapSize", "TRITON12_QUERYHEAP"),
    ("CreateQueryHeap", ["device", "args", "query_heap"],
     [("construct", "TRITON12_QUERYHEAP", "query_heap", "q"),
      ("convert_desc", "QUERY_HEAP_DESC", "args", "desc"),
      ("invoke_hr", DEV12, "device", "CreateQueryHeap",
       ["&desc", "&IID_ID3D12QueryHeap", "(void **)&q->heap"]),
      ("on_fail", "log"), ("return", "hr")]),
    ("DestroyQueryHeap", ["device", "query_heap"],
     [("unused", "device"),
      ("release", "TRITON12_QUERYHEAP", "query_heap", "heap", "ID3D12QueryHeap")]),

    size_of("CalcPrivateDescriptorHeapSize", "TRITON12_DESCRIPTOR_HEAP"),
    ("CreateDescriptorHeap", ["device", "args", "descriptor_heap"],
     [("construct", "TRITON12_DESCRIPTOR_HEAP", "descriptor_heap", "h"),
      ("convert_desc", "DESCRIPTOR_HEAP_DESC", "args", "desc"),
      ("invoke_hr", DEV12, "device", "CreateDescriptorHeap",
       ["&desc", "&IID_ID3D12DescriptorHeap", "(void **)&h->heap"]),
      ("on_fail", "log"),
      ("call", "t12_heap_shadow_init(triton12_core(device), h, desc.Type, desc.NumDescriptors, "
               "(desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0)"),
      ("return", "hr")]),
    ("DestroyDescriptorHeap", ["device", "descriptor_heap"],
     [("call", "t12_heap_shadow_fini(triton12_core(device), "
               "(PTRITON12_DESCRIPTOR_HEAP)descriptor_heap.pDrvPrivate)"),
      ("release", "TRITON12_DESCRIPTOR_HEAP", "descriptor_heap", "heap",
       "ID3D12DescriptorHeap")]),

    size_of("CalcPrivateFenceSize", "TRITON12_FENCE"),
    # The runtime owns the monitored fence and submits signals and waits on
    # the kernel context. No separate host fence is needed for this object.
    ("CreateFence", ["device", "fence", "args"],
     [("unused", "device"), ("unused", "args"),
      ("construct", "TRITON12_FENCE", "fence", "f"),
      ("unused", "f"),
      ("return", "S_OK")]),
    ("DestroyFence", ["device", "fence"],
     [("unused", "device"), ("unused", "fence")]),
]

for kind in ("Compute", "Graphics"):
    FUNCS12.append((
        "Set" + kind + "RootDescriptorTable",
        [HLIST, "index", "base"],
        [("convert", "GPU_DESCRIPTOR_HANDLE", "base", "gpu"),
         ("invoke", LIST, "list", "Set" + kind + "RootDescriptorTable", ["index", "gpu"])]))
    FUNCS12.append((
        "Set" + kind + "Root32BitConstant",
        [HLIST, "index", "data", "offset"],
        [("invoke", LIST, "list", "Set" + kind + "Root32BitConstant", ["index", "data", "offset"])]))
    FUNCS12.append((
        "Set" + kind + "Root32BitConstants",
        [HLIST, "index", "num", "data", "offset"],
        [("invoke", LIST, "list", "Set" + kind + "Root32BitConstants",
          ["index", "num", "data", "offset"])]))
    for view in ("ConstantBufferView", "ShaderResourceView", "UnorderedAccessView"):
        FUNCS12.append((
            "Set" + kind + "Root" + view,
            [HLIST, "index", "va"],
            [("invoke", LIST, "list", "Set" + kind + "Root" + view, ["index", "va"])]))

# Per DDI: (output suffix, entry point prefix, header it needs, tables).
# ---------------------------------------------------------------------------
# The DDI tables each family's entry points go in: the slot of one is "pfn" +
# its name, in the first of the tables which has it.
# ---------------------------------------------------------------------------
TABLE = ["D3DWDDM2_2DDI_DEVICEFUNCS"]
TABLE12 = ["D3D12DDI_COMMAND_LIST_FUNCS_3D_0074", "D3D12DDI_DEVICE_FUNCS_CORE_0080"]

# ---------------------------------------------------------------------------
# The layer each generated entry point is of: translation unless it is here.
# The kernel side owns the size of an object which has a kernel part, and an
# entry point which only hands on to one of its own.
# ---------------------------------------------------------------------------
LAYERS = ("translate", "winsys")
LAYER = {
    "": {"CalcPrivateResourceSize": "winsys", "CalcPrivateOpenedResourceSize": "winsys"},
    "12": {"CalcPrivateOpenedHeapAndResourceSizes": "winsys",
           "OpenHeapAndResource": "winsys",
           "CalcPrivateHeapAndResourceSizes": "winsys",
           "CreateHeapAndResource": "winsys"},
}
# Leave platform-specific slots NULL in the translation tables. Generate
# separate winsys initializers for device and resource lifetime, submission,
# presentation and residency so the translation libraries can link against
# another winsys.
WINSYS = {
    "": {"triton_create_resource", "triton_open_resource", "triton_destroy_resource",
         "triton_destroy_device", "triton_flush", "triton_acquire_resource",
         "triton_release_resource"},
    "12": {"t12_calc_private_command_queue_size", "t12_create_command_queue",
           "t12_destroy_command_queue", "t12_destroy_heap_and_resource", "t12_make_resident",
           "t12_evict", "t12_offer_resources", "t12_reclaim_resources",
           "t12_check_resource_allocation_handle", "t12_get_present_private_driver_data_size",
           "t12_present", "t12_execute_command_lists", "t12_signal_fence",
           "t12_wait_for_fence", "t12_update_tile_mappings", "t12_copy_tile_mappings"},
}
# Headers required by each layer's generated code.
LAYER_INCLUDE = {
    "": {"translate": "triton_core.h", "winsys": "triton_device.h"},
    "12": {"translate": "triton_core12.h", "winsys": "triton_device12.h"},
}

FAMILIES = [
    ("", "triton", UNWRAPS, STRUCTS, FUNCS, TABLE),
    ("12", "t12", UNWRAPS12, STRUCTS12, FUNCS12, TABLE12),
]


# ---------------------------------------------------------------------------
# Slots.  A slot of a DDI table the driver fills has an entry point which is
# generated here (FUNCS), a stub (STUBBED, with the reason), NULL on purpose
# (LEFT_NULL), for a slot the runtime tests for NULL, or an entry point
# written by hand, which is every other.  The report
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

# The D3D10/11 device tables the driver fills (triton_select_versions offers
# 2.0 to 2.3; 2.3 has the 2.2 table).
TABLES11 = ["D3DWDDM2_0DDI_DEVICEFUNCS", "D3DWDDM2_1DDI_DEVICEFUNCS",
            "D3DWDDM2_2DDI_DEVICEFUNCS"]
STUBBED = {
    "pfnRelocateDeviceFuncs": "driver retains no table pointers",
    "pfnSetTextFilterSize": "the D3D10 text filter has no host equivalent",
    "pfnUpdateTileMappings": NO_TILED,
    "pfnCopyTileMappings": NO_TILED,
    "pfnCopyTiles": NO_TILED,
    "pfnUpdateTiles": NO_TILED,
    "pfnTiledResourceBarrier": NO_TILED,
    "pfnResizeTilePool": NO_TILED,
    # The driver leaves deferred context recording to the runtime. Provide
    # diagnostic stubs for unexpected calls.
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

# Generate D3D12 tables for the newest supported interface revision.
TABLES12 = ["D3D12DDI_DEVICE_FUNCS_CORE_0080", "D3D12DDI_COMMAND_LIST_FUNCS_3D_0074",
            "D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001",
            "D3D12DDI_EXTENDED_FEATURES_FUNCS_0021"]
TABLE12_DXGI = "DXGI1_6_1_DDI_BASE_FUNCTIONS"
STUBBED12 = {
    "pfnRetrieveShaderComment": "shader comments are not kept",
    "pfnGetDebugAllocationInfo": "no debug allocation information",
    "pfnBlt": "the D3D12 runtime presents with pfnPresent",
}


# ---------------------------------------------------------------------------
# An entry point is named after its slot: triton + the slot's name for D3D11,
# t12 for D3D12, whether it is generated or written by hand.  A slot which is
# not generated, stubbed or left NULL is written by hand, and one nobody
# wrote does not link.  The prototypes are not written anywhere:
# triton_ddi_gen*.h declares each from the type of its slot, so one which does
# not match its slot does not compile.
#
# These slots have the entry point of another.
# ---------------------------------------------------------------------------
SHARED = {
    "pfnDefaultConstantBufferUpdateSubresourceUP": "pfnResourceUpdateSubresourceUP",
    "pfnDynamicIABufferMapNoOverwrite": "pfnResourceMap",
    "pfnDynamicConstantBufferMapDiscard": "pfnResourceMap",
    "pfnDynamicIABufferMapDiscard": "pfnResourceMap",
    "pfnDynamicResourceMapDiscard": "pfnResourceMap",
    "pfnStagingResourceMap": "pfnResourceMap",
    "pfnDynamicConstantBufferMapNoOverwrite": "pfnResourceMap",
    "pfnDynamicIABufferUnmap": "pfnResourceUnmap",
    "pfnDynamicConstantBufferUnmap": "pfnResourceUnmap",
    "pfnDynamicResourceUnmap": "pfnResourceUnmap",
    "pfnStagingResourceUnmap": "pfnResourceUnmap",
    "pfnResourceConvert": "pfnResourceCopy",
    "pfnResourceConvertRegion": "pfnResourceCopyRegion",
}
SHARED12 = {
    "pfnCalcPrivateTessellationShaderSize": "pfnCalcPrivateShaderSize",
}


def snake(name):
    """CreateShaderResourceView -> create_shader_resource_view"""
    name = re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", name)
    return re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1_\2", name).lower()


def symbol(prefix, name):
    """Derive the entry point name from a slot without its pfn prefix."""
    return "%s_%s" % (prefix, snake(name))


def tables_of(ddi):
    """List tables from oldest to newest for each family. The first slot
    using an entry point determines its prototype."""
    def entries(table, prefix, shared):
        return {slot: symbol(prefix, shared.get(slot, slot)[3:]) for slot, _ in ddi["tables"][table]}

    d3d11 = [(table, "triton_fill_%s_device_funcs" % table[3:].replace("DDI_DEVICEFUNCS", "").lower(),
              entries(table, "triton", SHARED)) for table in TABLES11]
    d3d12 = [(table, fill, entries(table, "t12", SHARED12)) for table, fill in (
        ("D3D12DDI_DEVICE_FUNCS_CORE_0080", "triton12_fill_device_funcs_0080"),
        ("D3D12DDI_COMMAND_LIST_FUNCS_3D_0074", "triton12_fill_list_funcs_0074"),
        ("D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001", "triton12_fill_queue_funcs"),
        ("D3D12DDI_EXTENDED_FEATURES_FUNCS_0021", "triton12_fill_extended_features_funcs"))]
    d3d12.append((TABLE12_DXGI, "triton12_fill_dxgi_funcs", {}))
    return d3d11, d3d12


def classify(ddi, tables, generated, stubbed, left_null, all_stubbed=()):
    """Classify each slot as generated, hand, stub, null or untyped.
    Include the implementation symbol or the reason for the classification."""
    slots = {s for t, _, _ in tables for s, _ in ddi["tables"][t]}
    unknown = (set(stubbed) | set(left_null)) - slots
    if unknown:
        raise SystemExit("triton_ddi_gen: slots missing from all tables: %s" % sorted(unknown))

    out = {}
    for table, _, entries in tables:
        rows = out[table] = []
        for slot, pfn in ddi["tables"][table]:
            symbol = entries.get(slot)
            if pfn is None:
                rows.append((slot, "untyped", "untyped DDI slot"))
            elif table in all_stubbed:
                rows.append((slot, "stub", all_stubbed[table]))
            elif slot in stubbed or slot in left_null:
                if symbol in generated:
                    raise SystemExit("triton_ddi_gen: unused generated entry point %s" % symbol)
                rows.append((slot, "stub", stubbed[slot]) if slot in stubbed else
                            (slot, "null", left_null[slot]))
            else:
                rows.append((slot, "generated" if symbol in generated else "hand", symbol))
    return out


def begins(old, new):
    """Check whether old is a layout-compatible prefix of new.
    A pointer-only union can gain pointer members without changing size."""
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


def prefix_compatible(ddi, name, have, want):
    """Check whether a function of type have can fill a slot of type want.
    Allow a pointer to a compatible structure prefix in the implementation."""
    def fail(why):
        raise SystemExit("triton_ddi_gen: %s is in slots of different types: %s"
                         % (name, why))
    if have["ret"] != want["ret"] or len(have["params"]) != len(want["params"]):
        fail("return type or parameter count mismatch")
    for mine, slot in zip(have["params"], want["params"]):
        if mine == slot:
            continue
        a, b = mine.replace("const ", "").strip(), slot.replace("const ", "").strip()
        if not (a.endswith("*") and b.endswith("*")):
            fail("%s against %s" % (mine, slot))
        old, new = ddi["structs"].get(a[:-1].strip()), ddi["structs"].get(b[:-1].strip())
        if old is None or new is None or not begins(old, new):
            fail("%s is not how %s begins" % (a, b))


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
    """Return the header, translation source and winsys source for a family.
    Emit stub implementations, table initializers and prototypes for manual
    entry points. The winsys fills its slots after translation initialization."""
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
                    stubs[key] = symbol(stub_prefix, slot[3:]) + ("_%d" % n if n else "")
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
    head.append("\n/* Initialize the translation entries first. Leave winsys slots NULL\n"
                " * until the winsys installs its entries, either directly or through\n"
                " * the generated winsys functions. */")
    for table, fill, sized, _, wl in fills:
        head.append("void %s(%s *t%s);" % (fill, table, ", SIZE_T size" if sized else ""))
        if wl:
            head.append("void %s_winsys(%s *t);" % (fill, table))
    head.append("\n#endif /* %s */\n" % g)

    body = ["/* ---------- stubs ---------- */\n"]
    if sfx:
        body.append("#define T12_STUB_HIT(slot) TR_LOG_ONCE(\"12.STUB[%s] hit\", slot)\n")
    body += stub_text
    body.append("/* ---------- tables ---------- */\n")
    wbody = ["/* ---------- the winsys's slots of the tables ---------- */\n"]
    for table, fill, sized, lines, wl in fills:
        body.append("void\n%s(%s *t%s)\n{" % (fill, table, ", SIZE_T size" if sized else ""))
        body.extend(lines)
        body.append("}\n")
        if wl:
            wbody.append("void\n%s_winsys(%s *t)\n{" % (fill, table))
            wbody.extend(wl)
            wbody.append("}\n")
    return "\n".join(head), "\n".join(body), "\n".join(wbody)


def gen_coverage(all_classes):
    out = ["Implementation of each DDI table slot.",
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


def typed(ddi, tables, funcs):
    """Pair each argument name with its type from the DDI declaration."""
    out = []
    for name, args, body in funcs:
        slot = "pfn" + name
        tbl = next((t for t in tables if slot in dict(ddi["tables"][t])), None)
        if tbl is None:
            raise SystemExit("%s: no slot of %s" % (name, ", ".join(tables)))
        pfn = ddi["pfn"][dict(ddi["tables"][tbl])[slot]]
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
    """Find the API enum member corresponding to a DDI member by name."""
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
    """Generate descriptor conversion functions."""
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


def flat_fields(ddi, struct):
    """Index structure members by name, including anonymous union members."""
    out = {}
    for name, typ, n in ddi["structs"][struct]:
        if name == "" and isinstance(typ, dict):
            for uname, utyp, un in typ["fields"]:
                out[uname] = (utyp, un, True)
        else:
            out[name] = (typ, n, False)
    return out


def first_fields(ddi, struct):
    """List structure fields using the first member of each anonymous union."""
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
            errors.append("cases for the same dimension must be contiguous")
        for dim, arms in groups:
            body.append("    case %s:" % dim)
            if dim == how.get("default"):
                body.append("    default:")
            if arms[-1][1] is not None or any(a[1] is None for a in arms[:-1]):
                errors.append("%s: only the final case must be unconditional" % dim)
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
                # Use one representative field for each union.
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


def gen_maps(maps):
    out = []
    for suffix, (tin, tout, how, pairs, default) in maps.items():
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
    out += gen_maps(maps)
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
    typed_pairs = {how["types"]: sfx_ for sfx_, (_, _, how) in flag_sets.items()
                   if "types" in how}
    typed_pairs.update({(tin, tout): sfx_ for sfx_, (tin, tout, _, _, _) in maps.items()
                        if tin != "UINT"})
    out += gen_descs(ddi, enums, descs, typed_pairs)
    out += gen_views(ddi, enums, views)
    out.append("#endif /* %s */\n" % g)
    return "\n".join(out)


def decl_of(prefix, name, args, ret="void"):
    return "%s APIENTRY\n%s(%s)" % (
        ret, symbol(prefix, name),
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
    out = [HEADER,
           '#include "%s"' % include,
           '#include "triton_log.h"',
           '#include "triton_ddi_macros.h"',
           '#include "triton_unwrap%s.h"' % sfx,
           '#include "triton_convert%s.h"' % sfx,
           '#include "triton_ddi_gen%s.h"' % sfx,
           ""]
    for name, args, body, ret in funcs:
        out.append(decl_of(prefix, name, args, ret) + "\n{")
        clamped = set()

        def clamp(count, mx):
            # Clamp the count once per entry point. Use the same bound for
            # filling the stack array and passing it to the API.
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
                # Reject ranges beyond the slot limit even in release builds.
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
                               '        triton_set_create_error((TRITON_DEVICE_CORE *)device.pDrvPrivate,\n'
                               '                             FAILED(hr) ? hr : E_FAIL);\n'
                               '    }' % (obj, name, obj))
                elif step[1] == "log":
                    out.append('    TR_LOG_HR(hr, "12.%s: 0x%%08lx", (unsigned long)hr);' % name)
                else:
                    raise ValueError(step[1])
            elif kind == "release":
                _, private, handle, member, iface = step
                if private.startswith("TRITON12_"):
                    # Keep objects referenced by a list alive until the host
                    # queue finishes. See t12_settle.
                    out.append("    t12_settle(device);")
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
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--outdir", required=True)
    ap.add_argument("--depfile", help="write header dependencies to this file")
    ap.add_argument("clang", nargs="+", help="after --: clang and its flags")
    a = ap.parse_args()
    # The first output stands for all of them in the depfile.
    ddi = ddi_headers.read(a.clang, os.path.join(a.outdir, "triton_unwrap.h"), a.depfile)
    tables11, tables12 = tables_of(ddi)
    generated11 = {symbol("triton", n) for n, _, _ in FUNCS}
    generated12 = {symbol("t12", n) for n, _, _ in FUNCS12}
    classes11 = classify(ddi, tables11, generated11, STUBBED, LEFT_NULL)
    classes12 = classify(ddi, tables12, generated12, STUBBED12, {},
                         all_stubbed={TABLE12_DXGI: D3D12_NO_DXGI})
    families = [(sfx, prefix, unwraps, structs,
                 typed(ddi, slots, funcs))
                for sfx, prefix, unwraps, structs, funcs, slots in FAMILIES]
    gen_pfn = {sfx: {symbol(prefix, name): {"ret": ret, "params": [t for t, _ in args]}
                     for name, args, _, ret in funcs}
               for sfx, prefix, _, _, funcs in families}
    def winsys_of(sfx, prefix):
        return WINSYS[sfx] | {symbol(prefix, n) for n, l in LAYER[sfx].items() if l == "winsys"}
    tables = {
        "": gen_tables(ddi, "", tables11, classes11, generated11, "triton_stub",
                       'TR_STUB("%s")', gen_pfn[""], winsys_of("", "triton")),
        "12": gen_tables(ddi, "12", tables12, classes12, generated12, "t12_stub",
                         'T12_STUB_HIT("%s")', gen_pfn["12"], winsys_of("12", "t12")),
    }
    with open(os.path.join(a.outdir, "triton_ddi_coverage.txt"), "w") as f:
        f.write(gen_coverage([classes11, classes12]))
    for sfx, prefix, unwraps, structs, funcs in families:
        head, body, wbody = tables[sfx]
        outputs = [("triton_unwrap%s.h" % sfx, gen_unwrap(sfx, unwraps)),
                   ("triton_convert%s.h" % sfx, gen_convert(ddi, sfx, structs)),
                   ("triton_ddi_gen%s.h" % sfx, gen_protos(sfx, prefix, funcs) + head)]
        unknown = set(LAYER[sfx]) - {name for name, _, _, _ in funcs}
        if unknown:
            raise SystemExit("triton_ddi_gen: LAYER names no entry point: %s" % sorted(unknown))
        for layer in LAYERS:
            mine = [f for f in funcs if LAYER[sfx].get(f[0], "translate") == layer]
            # The table fills go with the translation, but for the slots of the
            # winsys's entry points, which go with the winsys.
            text = gen_funcs(ddi, sfx, prefix, LAYER_INCLUDE[sfx][layer], unwraps, structs,
                             mine) + {"translate": body, "winsys": wbody}.get(layer, "")
            outputs.append(("triton_ddi_gen%s_%s.c" % (sfx, layer), text))
        for fname, text in outputs:
            with open(os.path.join(a.outdir, fname), "w") as f:
                f.write(text)


if __name__ == "__main__":
    main()
