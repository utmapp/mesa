/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Use d3dcompiler_47 as a reference for DXBC container digests and
 * signatures. Reconstruct containers from fxc token streams and the
 * corresponding DDI signature entries, then check the results after applying
 * each workaround.
 */

#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

/* The DDI headers define their constants as variables in C, and the
 * workaround library already holds a definition of each. */
#define _D3D10_CONSTANTS
#define _D3D10_1_CONSTANTS
#define _D3D12DDI_CONSTANTS
#include "triton_container.h"
#include "triton_dxbc.h"
#include "triton_wa.h"
#include "triton_wa12.h"
#include "triton_log.h"

/* Send test logs to the debugger through the winsys logging hook. */
void
triton_log_raw(const char *line)
{
    OutputDebugStringA(line);
}

/* Container fields inspected independently by the test. */
#define FOURCC(a, b, c, d) \
    ((UINT)(BYTE)(a) | ((UINT)(BYTE)(b) << 8) | ((UINT)(BYTE)(c) << 16) | ((UINT)(BYTE)(d) << 24))
#define DXBC_MAGIC          FOURCC('D', 'X', 'B', 'C')
#define DXBC_BLOB_TYPE_ISGN FOURCC('I', 'S', 'G', 'N')
#define DXBC_BLOB_TYPE_ISG1 FOURCC('I', 'S', 'G', '1')
#define DXBC_BLOB_TYPE_OSGN FOURCC('O', 'S', 'G', 'N')
#define DXBC_BLOB_TYPE_OSG1 FOURCC('O', 'S', 'G', '1')
#define DXBC_BLOB_TYPE_OSG5 FOURCC('O', 'S', 'G', '5')
#define DXBC_BLOB_TYPE_PCSG FOURCC('P', 'C', 'S', 'G')
#define DXBC_BLOB_TYPE_PSG1 FOURCC('P', 'S', 'G', '1')
#define DXBC_BLOB_TYPE_SHDR FOURCC('S', 'H', 'D', 'R')
#define DXBC_BLOB_TYPE_SHEX FOURCC('S', 'H', 'E', 'X')

/* d3d12TokenizedProgramFormat.hpp */
#define SM4_OPCODE_CUSTOMDATA             53u
#define SM4_OPTYPE_IMMEDIATE32            4u
#define SM4_OPTYPE_IMMEDIATE64            5u
#define SM5_OPTYPE_INPUT_COVERAGE_MASK    35u

static int g_checks, g_fails;
#define CHECK(cond, ...) do {                                   \
        ++g_checks;                                             \
        if (!(cond)) {                                          \
            ++g_fails;                                          \
            printf("FAIL %s:%d: ", __FUNCTION__, __LINE__);     \
            printf(__VA_ARGS__);                                \
            printf("\n");                                       \
        }                                                       \
    } while (0)

/* ---------- d3dcompiler ---------- */

typedef HRESULT (WINAPI *PFN_D3DCompile)(
    const void*, size_t, const char*, const void*, void*,
    const char*, const char*, UINT, UINT, void**, void**);

typedef struct Blob { void *p; size_t cb; } Blob;

static PFN_D3DCompile d3d_compile;

static int compile_hlsl(const char *src, const char *entry, const char *target,
                        Blob *out)
{
    /* ID3DBlob vtable: QI, AddRef, Release, GetBufferPointer, GetBufferSize */
    typedef struct { void **vtbl; } Obj;
    void *blob = NULL, *err = NULL;
    HRESULT hr = d3d_compile(src, strlen(src), NULL, NULL, NULL,
                             entry, target, 0, 0, &blob, &err);
    if (FAILED(hr)) {
        if (err) {
            Obj *e = (Obj *)err;
            const char *(*gbp)(void*) = (const char *(*)(void*))e->vtbl[3];
            printf("D3DCompile(%s) failed 0x%08lx: %s\n", target, hr, gbp(err));
        } else {
            printf("D3DCompile(%s) failed 0x%08lx\n", target, hr);
        }
        return 0;
    }
    Obj *b = (Obj *)blob;
    void *(*gbp)(void*) = (void *(*)(void*))b->vtbl[3];
    size_t (*gbs)(void*) = (size_t (*)(void*))b->vtbl[4];
    out->cb = gbs(blob);
    out->p  = malloc(out->cb);
    memcpy(out->p, gbp(blob), out->cb);
    ULONG (*rel)(void*) = (ULONG (*)(void*))b->vtbl[2];
    rel(blob);
    if (err) { Obj *e = (Obj *)err; ((ULONG (*)(void*))e->vtbl[2])(err); }
    return 1;
}

/* ---------- generic container / signature parsing ---------- */

static const void *find_chunk(const void *dxbc, UINT fourcc, UINT *pcb)
{
    const UINT *h = (const UINT *)dxbc;
    UINT count = h[7];
    const UINT *offs = h + 8;
    for (UINT i = 0; i < count; ++i) {
        const UINT *c = (const UINT *)((const BYTE *)dxbc + offs[i]);
        if (c[0] == fourcc) {
            if (pcb) *pcb = c[1];
            return c + 2;
        }
    }
    return NULL;
}

typedef struct SigElem {
    UINT stream, semantic_index, sysval, comp_type, reg, mask, used, min_prec;
    char name[64];
} SigElem;

/* Returns entry size used, 0 on absence. */
static UINT parse_sig(const void *dxbc, const UINT *fourccs, UINT fourcc_count,
                      SigElem *out, UINT *pn, UINT maxn)
{
    const BYTE *body = NULL;
    UINT cb = 0, fcc = 0;
    for (UINT i = 0; i < fourcc_count && !body; ++i) {
        body = (const BYTE *)find_chunk(dxbc, fourccs[i], &cb);
        fcc = fourccs[i];
    }
    *pn = 0;
    if (!body) return 0;

    UINT entry_size = 24, has_stream = 0, has_prec = 0;
    if (fcc == DXBC_BLOB_TYPE_OSG5) { entry_size = 28; has_stream = 1; }
    if (fcc == DXBC_BLOB_TYPE_ISG1 || fcc == DXBC_BLOB_TYPE_OSG1 ||
        fcc == DXBC_BLOB_TYPE_PSG1) { entry_size = 32; has_stream = 1; has_prec = 1; }

    UINT n = ((const UINT *)body)[0];
    const BYTE *e = body + 8;
    for (UINT i = 0; i < n && i < maxn; ++i, e += entry_size) {
        const BYTE *f = e + (has_stream ? 4 : 0);
        SigElem *s = &out[i];
        s->stream         = has_stream ? *(const UINT *)e : 0;
        UINT off          = *(const UINT *)(f + 0);
        s->semantic_index = *(const UINT *)(f + 4);
        s->sysval         = *(const UINT *)(f + 8);
        s->comp_type      = *(const UINT *)(f + 12);
        s->reg            = *(const UINT *)(f + 16);
        s->mask           = *(const BYTE *)(f + 20);
        s->used           = *(const BYTE *)(f + 21);
        s->min_prec       = has_prec ? *(const UINT *)(e + 28) : 0;
        strncpy_s(s->name, sizeof(s->name), (const char *)body + off, _TRUNCATE);
        ++*pn;
    }
    return entry_size;
}

/* ---------- fxc signature -> DDI entries ----------
 *
 * 20-byte D3D11_1DDIARG_SIGNATURE_ENTRY2 shape: SystemValue, Register,
 * Mask(byte), Stream(byte), pad2, RegisterComponentType, MinPrecision.
 * Blob D3D_NAMEs 0..10 equal the SB_NAMEs; tess factors expand to the
 * fine-grained SB_NAMEs; PS output names (TARGET..STENCILREF, 64..69)
 * reach the DDI as UNDEFINED. */
typedef D3D11_1DDIARG_SIGNATURE_ENTRY2 DdiEntry;

static UINT sig_to_ddi(const SigElem *in, UINT n, DdiEntry *out)
{
    UINT quad_edge = 11, quad_in = 15, tri_edge = 17, line_detail = 21;
    for (UINT i = 0; i < n; ++i) {
        UINT sv = in[i].sysval;
        if (sv >= 64) sv = 0;
        else if (sv == 11) sv = quad_edge++;        /* QUAD_EDGE -> 11..14 */
        else if (sv == 12) sv = quad_in++;          /* QUAD_INSIDE -> 15,16 */
        else if (sv == 13) sv = tri_edge++;         /* TRI_EDGE -> 17..19 */
        else if (sv == 14) sv = 20;                 /* TRI_INSIDE */
        else if (sv == 15) sv = 21;                 /* LINE_DETAIL */
        else if (sv == 16) sv = 22;                 /* LINE_DENSITY */
        (void)line_detail;
        memset(&out[i], 0, sizeof(out[i]));
        out[i].SystemValue = (D3D10_SB_NAME)sv;
        out[i].Register = in[i].reg;
        out[i].Mask = (BYTE)in[i].mask;
        out[i].Stream = (BYTE)in[i].stream;
        out[i].RegisterComponentType = (D3D10_SB_REGISTER_COMPONENT_TYPE)in[i].comp_type;
        out[i].MinPrecision = (D3D11_SB_OPERAND_MIN_PRECISION)in[i].min_prec;
    }
    return n;
}

/* Sign a copy so the test can compare the digest with the original. */
static BOOL signed_digest(const void *dxbc, size_t cb, uint8_t digest[16])
{
    void *copy = malloc(cb);
    if (!copy)
        return FALSE;
    memcpy(copy, dxbc, cb);
    const BOOL ok = triton_sign_container(copy, cb);
    memcpy(digest, (const BYTE *)copy + 4, 16);
    free(copy);
    return ok;
}

/* Structural self-check every produced container must pass. */
static void validate_container(const void *dxbc, size_t cb)
{
    const UINT *h = (const UINT *)dxbc;
    CHECK(h[0] == DXBC_MAGIC, "magic");
    CHECK(h[5] == 1, "version");
    CHECK(h[6] == (UINT)cb, "cbTotal %u vs %zu", h[6], cb);
    UINT count = h[7];
    CHECK(count >= 3 && count <= 4, "chunk count %u", count);
    uint8_t digest[16];
    CHECK(signed_digest(dxbc, cb, digest) && memcmp(digest, h + 1, 16) == 0,
          "hash self-consistent");
    for (UINT i = 0; i < count; ++i) {
        UINT off = h[8 + i];
        CHECK(off + 8 <= cb, "chunk %u offset", i);
        const UINT *c = (const UINT *)((const BYTE *)dxbc + off);
        CHECK(off + 8 + c[1] <= cb, "chunk %u size", i);
        CHECK((c[1] & 3) == 0, "chunk %u alignment", i);
    }
}

/* fxc hash cross-check: signing a genuine container must leave the digest
 * fxc gave it. */
static void check_fxc_hash(const Blob *b)
{
    uint8_t digest[16];
    CHECK(signed_digest(b->p, b->cb, digest) &&
          memcmp(digest, (const BYTE *)b->p + 4, 16) == 0,
          "hash matches fxc (size %zu, size%%64=%zu)", b->cb, b->cb % 64);
}

/* Split an fxc blob into the token stream and signatures supplied by the DDI.
 */
typedef struct {
    TRITON_SHADER_DESC desc;
    DdiEntry in[128], out[128], patch[128];
} DdiShader;

static BOOL to_ddi(const Blob *fxc, DdiShader *ddi)
{
    static const UINT in_tags[]  = { DXBC_BLOB_TYPE_ISG1, DXBC_BLOB_TYPE_ISGN };
    static const UINT out_tags[] = { DXBC_BLOB_TYPE_OSG1, DXBC_BLOB_TYPE_OSG5,
                                     DXBC_BLOB_TYPE_OSGN };
    static const UINT pc_tags[]  = { DXBC_BLOB_TYPE_PSG1, DXBC_BLOB_TYPE_PCSG };
    SigElem elems[128];
    UINT n;

    memset(&ddi->desc, 0, sizeof(ddi->desc));
    ddi->desc.code = (const UINT *)find_chunk(fxc->p, DXBC_BLOB_TYPE_SHEX, NULL);
    if (!ddi->desc.code)
        ddi->desc.code = (const UINT *)find_chunk(fxc->p, DXBC_BLOB_TYPE_SHDR, NULL);
    CHECK(ddi->desc.code != NULL, "code chunk present");

    parse_sig(fxc->p, in_tags, 2, elems, &n, 128);
    ddi->desc.input = ddi->in;
    ddi->desc.input_count = sig_to_ddi(elems, n, ddi->in);
    parse_sig(fxc->p, out_tags, 3, elems, &n, 128);
    ddi->desc.output = ddi->out;
    ddi->desc.output_count = sig_to_ddi(elems, n, ddi->out);
    parse_sig(fxc->p, pc_tags, 2, elems, &n, 128);
    ddi->desc.patch = ddi->patch;
    ddi->desc.patch_count = sig_to_ddi(elems, n, ddi->patch);
    return ddi->desc.code != NULL;
}

static void *build(const TRITON_SHADER_DESC *desc, size_t *pcb)
{
    void *built = NULL;
    TRITON_SHADER_DESC *copy = NULL;
    HRESULT hr = triton_copy_shader_desc(desc, &copy);
    if (SUCCEEDED(hr))
        hr = triton_rebuild_dxbc_container(copy, NULL, &built, pcb);
    free(copy);
    CHECK(SUCCEEDED(hr) && built != NULL, "triton_rebuild_dxbc_container 0x%08lx", hr);
    if (built) validate_container(built, *pcb);
    return built;
}

static void *rebuild(const Blob *fxc, size_t *pcb, int zero_out)
{
    static DdiShader ddi;
    if (!to_ddi(fxc, &ddi)) return NULL;
    if (zero_out) ddi.desc.output_count = 0;
    return build(&ddi.desc, pcb);
}

static const SigElem *find_elem(const SigElem *a, UINT n, UINT stream, UINT reg,
                                UINT mask_bit)
{
    for (UINT i = 0; i < n; ++i)
        if (a[i].stream == stream && a[i].reg == reg
            && (a[i].mask & mask_bit))
            return &a[i];
    return NULL;
}

/* Compare every canonical signature field. Arbitrary semantics can have
 * different names because fxc preserves HLSL names and Triton synthesizes
 * ATTRIBn. */
static void compare_sig(const char *what, const SigElem *fx, UINT nfx,
                        const SigElem *tr, UINT ntr)
{
    CHECK(nfx == ntr, "%s: element count fxc=%u triton=%u", what, nfx, ntr);
    for (UINT i = 0; i < nfx; ++i) {
        const SigElem *f = &fx[i];
        const SigElem *t = find_elem(tr, ntr, f->stream, f->reg,
                                     f->mask ? f->mask : 1);
        if (f->reg == 0xFFFFFFFFu) {
            /* register-less: match by name */
            t = NULL;
            for (UINT j = 0; j < ntr; ++j)
                if (strcmp(tr[j].name, f->name) == 0) { t = &tr[j]; break; }
        }
        CHECK(t != NULL, "%s: fxc elem %u (%s%u reg %d) present",
              what, i, f->name, f->semantic_index, (int)f->reg);
        if (!t) continue;
        CHECK(t->mask == f->mask, "%s %s%u: mask %x vs fxc %x",
              what, f->name, f->semantic_index, t->mask, f->mask);
        CHECK(t->sysval == f->sysval, "%s %s%u: sysval %u vs fxc %u",
              what, f->name, f->semantic_index, t->sysval, f->sysval);
        CHECK(t->comp_type == f->comp_type, "%s %s%u: compType %u vs fxc %u",
              what, f->name, f->semantic_index, t->comp_type, f->comp_type);
        if (_strnicmp(f->name, "SV_", 3) == 0) {
            CHECK(strcmp(t->name, f->name) == 0, "%s: name %s vs fxc %s",
                  what, t->name, f->name);
            CHECK(t->semantic_index == f->semantic_index, "%s %s: semIdx %u vs fxc %u",
                  what, f->name, t->semantic_index, f->semantic_index);
        }
    }
}

static void compare_vs_fxc(const char *what, const Blob *fxc, int zero_out,
                           UINT expect_out_fcc, UINT expect_code_fcc)
{
    size_t cb = 0;
    void *built = rebuild(fxc, &cb, zero_out);
    if (!built) return;

    CHECK(find_chunk(built, expect_code_fcc, NULL) != NULL,
          "%s: code chunk fourcc", what);
    if (expect_out_fcc)
        CHECK(find_chunk(built, expect_out_fcc, NULL) != NULL,
              "%s: output signature fourcc", what);

    static const UINT in_tags[]  = { DXBC_BLOB_TYPE_ISG1, DXBC_BLOB_TYPE_ISGN };
    static const UINT out_tags[] = { DXBC_BLOB_TYPE_OSG1, DXBC_BLOB_TYPE_OSG5,
                                     DXBC_BLOB_TYPE_OSGN };
    static const UINT pc_tags[]  = { DXBC_BLOB_TYPE_PSG1, DXBC_BLOB_TYPE_PCSG };

    SigElem fi[128], fo[128], fp[128], ti[128], to[128], tp[128];
    UINT nfi, nfo, nfp, nti, nto, ntp;
    parse_sig(fxc->p, in_tags, 2, fi, &nfi, 128);
    parse_sig(fxc->p, out_tags, 3, fo, &nfo, 128);
    parse_sig(fxc->p, pc_tags, 2, fp, &nfp, 128);
    parse_sig(built, in_tags, 2, ti, &nti, 128);
    parse_sig(built, out_tags, 3, to, &nto, 128);
    parse_sig(built, pc_tags, 2, tp, &ntp, 128);

    char buf[128];
    sprintf_s(buf, sizeof(buf), "%s ISGN", what);
    compare_sig(buf, fi, nfi, ti, nti);
    sprintf_s(buf, sizeof(buf), "%s OSGN", what);
    compare_sig(buf, fo, nfo, to, nto);
    sprintf_s(buf, sizeof(buf), "%s PCSG", what);
    compare_sig(buf, fp, nfp, tp, ntp);

    free(built);
}

/* ---------- tests ---------- */

static const char HLSL_PS_BASIC[] =
    "float4 main(float4 c : COLOR) : SV_Target { return c; }";

static const char HLSL_PS_SPARSE_MRT[] =
    "struct O { float4 a : SV_Target0; float4 b : SV_Target3; };"
    "O main(float4 p : SV_Position, float4 c : COLOR) {"
    "  O o; o.a = c; o.b = c * 2; return o; }";

static const char HLSL_PS_REORDERED_MRT[] =
    "struct O { float4 b : SV_Target1; float4 a : SV_Target0; };"
    "O main(float4 c : COLOR) { O o; o.a = c; o.b = c * 3; return o; }";

static const char HLSL_PS_DEPTHGE_ICB[] =
    "static const float4 k[4] = { float4(1,0,0,0), float4(0,1,0,0),"
    "                             float4(0,0,1,0), float4(0,0,0,1) };"
    "float4 main(centroid noperspective float4 p : SV_Position,"
    "            out float d : SV_DepthGreaterEqual) : SV_Target {"
    "  d = k[(int)p.x & 3].x; return k[(int)p.y & 3]; }";

static const char HLSL_PS_COVERAGE[] =
    "float4 main(float4 p : SV_Position, out uint cov : SV_Coverage)"
    "    : SV_Target { cov = (uint)p.x; return p; }";

static const char HLSL_PS_COVERAGE_IN[] =
    "float4 main(float4 p : SV_Position, uint cov : SV_Coverage) : SV_Target {"
    "  double2 d = double2(p.xy) * double2(2.0l, 0.5l) + double2(1.0l, 3.0l);"
    "  return float4((float)d.x, (float)d.y, (float)countbits(cov), cov & 1); }";

static const char HLSL_PS_INT_TARGET[] =
    "uint4 main(float4 p : SV_Position) : SV_Target1 { return (uint4)p; }";

static const char HLSL_VS_BASIC[] =
    "struct O { float4 p : SV_Position; float2 t : TEXCOORD0;"
    "           float3 n : NORMAL; };"
    "O main(float3 pos : POSITION, float2 t : TEXCOORD0, float3 n : NORMAL,"
    "       uint vid : SV_VertexID) {"
    "  O o; o.p = float4(pos, vid); o.t = t; o.n = n; return o; }";

static const char HLSL_VS_CLIP[] =
    "struct O { float4 p : SV_Position; float2 c : SV_ClipDistance0;"
    "           float2 d : SV_ClipDistance1; float4 t : TEXCOORD0; };"
    "O main(float4 pos : POSITION) {"
    "  O o; o.p = pos; o.c = pos.xy; o.d = pos.zw; o.t = pos; return o; }";

static const char HLSL_GS_BASIC[] =
    "struct V { float4 p : SV_Position; float3 t : TEXCOORD0; };"
    "[maxvertexcount(3)]"
    "void main(triangle V i[3], inout TriangleStream<V> s) {"
    "  for (int k = 0; k < 3; ++k) s.Append(i[k]); }";

static const char HLSL_GS_MULTISTREAM[] =
    "struct V { float4 p : SV_Position; float4 t : TEXCOORD0; };"
    "[maxvertexcount(4)]"
    "void main(point V i[1], inout PointStream<V> s0,"
    "          inout PointStream<V> s1) {"
    "  s0.Append(i[0]); s1.Append(i[0]); }";

static const char HLSL_GS_PRIMID[] =
    "struct V { float4 p : SV_Position; };"
    "[maxvertexcount(3)]"
    "void main(triangle V i[3], uint pid : SV_PrimitiveID,"
    "          inout TriangleStream<V> s) {"
    "  V o; o.p = i[0].p + pid; s.Append(o); }";

static const char HLSL_GS_INSTANCED[] =
    "struct V { float4 p : SV_Position; };"
    "[maxvertexcount(3)] [instance(2)]"
    "void main(triangle V i[3], uint gid : SV_GSInstanceID,"
    "          inout TriangleStream<V> s) {"
    "  V o; o.p = i[0].p + gid; s.Append(o); }";

static const char HLSL_HS_QUAD[] =
    "struct CP { float3 p : POSITION; };"
    "struct K { float e[4] : SV_TessFactor;"
    "           float i[2] : SV_InsideTessFactor;"
    "           float3 c : CENTER; };"
    "K khc(InputPatch<CP, 4> p) {"
    "  K k; k.e[0] = k.e[1] = k.e[2] = k.e[3] = 4;"
    "  k.i[0] = k.i[1] = 2; k.c = p[0].p; return k; }"
    "[domain(\"quad\")] [partitioning(\"integer\")]"
    "[outputtopology(\"triangle_cw\")] [outputcontrolpoints(4)]"
    "[patchconstantfunc(\"khc\")]"
    "CP main(InputPatch<CP, 4> p, uint i : SV_OutputControlPointID) {"
    "  return p[i]; }";

static const char HLSL_DS_QUAD[] =
    "struct CP { float3 p : POSITION; };"
    "struct K { float e[4] : SV_TessFactor;"
    "           float i[2] : SV_InsideTessFactor;"
    "           float3 c : CENTER; };"
    "struct O { float4 p : SV_Position; };"
    "[domain(\"quad\")]"
    "O main(K k, float2 uv : SV_DomainLocation,"
    "       const OutputPatch<CP, 4> p) {"
    "  O o; o.p = float4(lerp(lerp(p[0].p, p[1].p, uv.x),"
    "                         lerp(p[3].p, p[2].p, uv.x), uv.y) + k.c, 1);"
    "  return o; }";

static const char HLSL_HS_ISOLINE[] =
    "struct CP { float3 p : POSITION; };"
    "struct K { float e[2] : SV_TessFactor; };"
    "K khc(InputPatch<CP, 2> p) { K k; k.e[0] = p[0].p.x; k.e[1] = 16; return k; }"
    "[domain(\"isoline\")] [partitioning(\"integer\")]"
    "[outputtopology(\"line\")] [outputcontrolpoints(2)]"
    "[patchconstantfunc(\"khc\")]"
    "CP main(InputPatch<CP, 2> p, uint i : SV_OutputControlPointID) { return p[i]; }";

static const char HLSL_DS_ISOLINE[] =
    "struct CP { float3 p : POSITION; };"
    "struct K { float e[2] : SV_TessFactor; };"
    "[domain(\"isoline\")]"
    "float4 main(K k, float2 uv : SV_DomainLocation, const OutputPatch<CP, 2> p)"
    "    : SV_Position { return float4(lerp(p[0].p, p[1].p, uv.x), k.e[1]); }";

static void test_hashes(void)
{
    static const struct { const char *src, *entry, *target; } cases[] = {
        { HLSL_PS_BASIC,      "main", "ps_4_0" },
        { HLSL_PS_BASIC,      "main", "ps_5_0" },
        { HLSL_PS_SPARSE_MRT, "main", "ps_5_0" },
        { HLSL_VS_BASIC,      "main", "vs_4_0" },
        { HLSL_VS_BASIC,      "main", "vs_5_0" },
        { HLSL_GS_BASIC,      "main", "gs_5_0" },
        { HLSL_HS_QUAD,       "main", "hs_5_0" },
        { HLSL_DS_QUAD,       "main", "ds_5_0" },
    };
    for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); ++i) {
        Blob b;
        if (!compile_hlsl(cases[i].src, cases[i].entry, cases[i].target, &b)) {
            CHECK(0, "compile %s", cases[i].target);
            continue;
        }
        check_fxc_hash(&b);
        free(b.p);
    }
}

static void test_rebuilds(void)
{
    static const struct {
        const char *what, *src, *target;
        int zero_out;
        UINT out_fcc, code_fcc;
    } cases[] = {
        { "ps40",       HLSL_PS_BASIC,         "ps_4_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHDR },
        { "ps50",       HLSL_PS_BASIC,         "ps_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "sparseMRT",  HLSL_PS_SPARSE_MRT,    "ps_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "reordMRT",   HLSL_PS_REORDERED_MRT, "ps_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "depthGEicb", HLSL_PS_DEPTHGE_ICB,   "ps_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "coverage",   HLSL_PS_COVERAGE,      "ps_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "intTarget",  HLSL_PS_INT_TARGET,    "ps_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "vsClip",     HLSL_VS_CLIP,          "vs_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "gs40",       HLSL_GS_BASIC,         "gs_4_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHDR },
        { "gs50",       HLSL_GS_BASIC,         "gs_5_0", 0,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsMulti",    HLSL_GS_MULTISTREAM,   "gs_5_0", 0,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsPrim",     HLSL_GS_PRIMID,        "gs_5_0", 0,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsInst",     HLSL_GS_INSTANCED,     "gs_5_0", 0,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        /* A geometry shader assembled without an output signature: its
         * outputs are the declared ones. */
        { "gs40zero",   HLSL_GS_BASIC,         "gs_4_0", 1,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHDR },
        { "gs50zero",   HLSL_GS_BASIC,         "gs_5_0", 1,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsMultiZero", HLSL_GS_MULTISTREAM,  "gs_5_0", 1,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsPrimZero", HLSL_GS_PRIMID,        "gs_5_0", 1,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsInstZero", HLSL_GS_INSTANCED,     "gs_5_0", 1,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "hsQuad",     HLSL_HS_QUAD,          "hs_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "dsQuad",     HLSL_DS_QUAD,          "ds_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "hsIsoline",  HLSL_HS_ISOLINE,       "hs_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "dsIsoline",  HLSL_DS_ISOLINE,       "ds_5_0", 0,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
    };
    for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); ++i) {
        Blob b;
        if (!compile_hlsl(cases[i].src, "main", cases[i].target, &b)) {
            CHECK(0, "compile %s", cases[i].what);
            continue;
        }
        compare_vs_fxc(cases[i].what, &b, cases[i].zero_out, cases[i].out_fcc,
                       cases[i].code_fcc);
        free(b.p);
    }
}

static const char HLSL_PS_SYSTEM_OUTPUTS[] =
    "struct R { float4 c : SV_Target0; float4 e : SV_Target2; float d : SV_Depth; uint m : SV_Coverage; };"
    "R main(float4 p : SV_Position, float2 a : A, float2 b : B, bool f : SV_IsFrontFace) {"
    "  R r; r.c = a.xyxy; r.e = b.xyxy * p; r.d = f; r.m = 1; return r; }";

/* Hull and domain shaders which use, and so declare, all of their signatures */
#define HLSL_TRI_PATCH                                                                          \
    "struct CP { float4 p : P; float2 q : Q; };"                                                \
    "struct K { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; float4 c : C; };"
static const char HLSL_HS_TRI[] = HLSL_TRI_PATCH
    "K khc(InputPatch<CP, 3> p) { K k; k.e[0] = k.e[1] = k.e[2] = p[2].p.w; k.i = p[0].q.x;"
    "  k.c = p[1].p; return k; }"
    "[domain(\"tri\")] [partitioning(\"integer\")] [outputtopology(\"triangle_cw\")]"
    "[outputcontrolpoints(3)] [patchconstantfunc(\"khc\")]"
    "CP main(InputPatch<CP, 3> p, uint i : SV_OutputControlPointID) {"
    "  CP o; o.p = p[i].p + 1; o.q = p[i].q * 2; return o; }";
static const char HLSL_DS_TRI[] = HLSL_TRI_PATCH
    "struct O { float4 p : SV_Position; float2 q : Q; };"
    "[domain(\"tri\")] O main(K k, float3 u : SV_DomainLocation, const OutputPatch<CP, 3> p) {"
    "  O o; o.p = p[0].p * u.x + k.c * k.e[0] + k.e[1] + k.e[2] + k.i; o.q = p[2].q; return o; }";

/* Recover declared registers missing from the runtime signature. Hull shaders
 * can declare separate components of a register in different phases. */
static void test_missing_entries(void)
{
    static const struct { const char *what, *src, *target; } cases[] = {
        { "ps", HLSL_PS_SYSTEM_OUTPUTS, "ps_5_0" }, { "vs", HLSL_VS_BASIC,       "vs_5_0" },
        { "gs", HLSL_GS_PRIMID,         "gs_5_0" }, { "gsMulti", HLSL_GS_MULTISTREAM, "gs_5_0" },
        { "hs", HLSL_HS_TRI,            "hs_5_0" }, { "ds", HLSL_DS_TRI,         "ds_5_0" },
    };
    static const UINT tags[3][2] = {
        { DXBC_BLOB_TYPE_ISGN, DXBC_BLOB_TYPE_ISG1 }, { DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_OSG5 },
        { DXBC_BLOB_TYPE_PCSG, DXBC_BLOB_TYPE_PSG1 },
    };
    for (int c = 0; c < (int)(sizeof(cases) / sizeof(cases[0])); ++c) {
        static DdiShader ddi;
        Blob b;
        if (!compile_hlsl(cases[c].src, "main", cases[c].target, &b) || !to_ddi(&b, &ddi)) {
            CHECK(0, "compile %s", cases[c].what);
            continue;
        }
        size_t cb = 0;
        void *whole = build(&ddi.desc, &cb);
        for (int kind = 0; whole && kind < 3; ++kind) {
            uint32_t *count = kind == 0 ? &ddi.desc.input_count : kind == 1 ? &ddi.desc.output_count
                                                                           : &ddi.desc.patch_count;
            DdiEntry *entries = kind == 0 ? ddi.in : kind == 1 ? ddi.out : ddi.patch;
            const UINT n = *count;
            SigElem want[64];
            UINT wanted_count;
            parse_sig(whole, tags[kind], 2, want, &wanted_count, 64);
            CHECK(wanted_count == n, "%s: %u elements of %u entries", cases[c].what, wanted_count, n);
            /* Omit one register first, then all registers. */
            for (UINT drop = 0; n && drop <= n; ++drop) {
                DdiEntry saved[128];
                memcpy(saved, entries, sizeof(saved));
                if (drop < n)
                    memmove(&entries[drop], &entries[drop + 1], (n - drop - 1) * sizeof(entries[0]));
                *count = drop < n ? n - 1 : 0;
                void *built = build(&ddi.desc, &cb);
                memcpy(entries, saved, sizeof(saved));
                *count = n;
                if (!built)
                    continue;
                SigElem got[64];
                UINT found_count;
                parse_sig(built, tags[kind], 2, got, &found_count, 64);
                CHECK(found_count == wanted_count || (c == 4 && found_count > wanted_count), "%s kind %d without %u: %u elements of %u", cases[c].what, kind, drop, found_count, wanted_count);
                for (UINT i = 0; i < wanted_count; ++i) {
                    int found = 0;
                    UINT mask = 0;
                    for (UINT k = 0; k < found_count; ++k) {
                        if (got[k].reg == want[i].reg && got[k].stream == want[i].stream)
                            mask |= got[k].mask;
                        found |= !strcmp(got[k].name, want[i].name) && got[k].semantic_index == want[i].semantic_index &&
                                 got[k].reg == want[i].reg && got[k].sysval == want[i].sysval &&
                                 got[k].stream == want[i].stream && (got[k].mask & want[i].mask);
                    }
                    CHECK(found && !(want[i].mask & ~mask), "%s kind %d without %u: %s%u of register %d", cases[c].what, kind, drop,
                          want[i].name, want[i].semantic_index, (int)want[i].reg);
                }
                free(built);
            }
        }
        free(whole);
        free(b.p);
    }
}

/* Insert an instruction after the last opcode in the specified range. The
 * caller owns the new token stream. */
static UINT *insert_after(const UINT *src, UINT first, UINT last, const UINT *ins, UINT count)
{
    const UINT total = src[1];
    UINT *code = malloc((total + count) * sizeof(UINT)), at = 0;
    for (UINT i = 2; i < total; ) {
        const UINT op = src[i] & 0x7FF, len = op == D3D10_SB_OPCODE_CUSTOMDATA ? src[i + 1] : (src[i] >> 24) & 0x7F;
        if (!len) break;
        i += len;
        if (op >= first && op <= last)
            at = i;
    }
    CHECK(at != 0, "an instruction to insert after");
    if (!at) at = 2;
    memcpy(code, src, at * sizeof(UINT));
    memcpy(code + at, ins, count * sizeof(UINT));
    memcpy(code + at + count, src + at, (total - at) * sizeof(UINT));
    code[1] = total + count;
    return code;
}

/* A range of outputs an assembled geometry shader indexes (fxc writes none)
 * names registers which are declared already. */
static void test_gs_output_range(void)
{
    static const UINT out_tags[] = { DXBC_BLOB_TYPE_OSG5 };
    static DdiShader ddi;
    Blob b;
    if (!compile_hlsl(HLSL_GS_MULTISTREAM, "main", "gs_5_0", &b) || !to_ddi(&b, &ddi)) {
        CHECK(0, "compile output range gs");
        return;
    }
    ddi.desc.output_count = 0;

    size_t cb = 0;
    void *plain = build(&ddi.desc, &cb);
    /* dcl_indexRange o1.xyzw 4 */
    static const UINT range[] = { D3D10_SB_OPCODE_DCL_INDEX_RANGE | 4u << 24, 0x001020F2u, 1, 4 };
    UINT *code = insert_after(ddi.desc.code, D3D10_SB_OPCODE_DCL_OUTPUT, D3D10_SB_OPCODE_DCL_OUTPUT_SIV, range, 4);
    ddi.desc.code = code;
    void *ranged = build(&ddi.desc, &cb);

    if (plain && ranged) {
        SigElem a[16], r[16];
        UINT na, nr;
        parse_sig(plain, out_tags, 1, a, &na, 16);
        parse_sig(ranged, out_tags, 1, r, &nr, 16);
        CHECK(na == nr, "%u outputs, %u with a range", na, nr);
    }
    free(plain);
    free(ranged);
    free(code);
    free(b.p);
}

/* A tessellation factor and a constant packed beside it, neither in the
 * signature, and a later declaration of the whole register. */
static void test_packed_patch_constant(void)
{
    static const UINT tags[] = { DXBC_BLOB_TYPE_PCSG };
    static DdiShader ddi;
    Blob b;
    if (!compile_hlsl(HLSL_HS_QUAD, "main", "hs_5_0", &b) || !to_ddi(&b, &ddi)) {
        CHECK(0, "compile packed patch constant hs");
        return;
    }
    CHECK(ddi.desc.patch_count == 7 && ddi.patch[0].Register == 0 && ddi.patch[1].Register == 0,
          "a factor and a constant in register 0");
    ddi.desc.patch_count = 0;
    /* dcl_output o0.xyzw */
    static const UINT whole[] = { D3D10_SB_OPCODE_DCL_OUTPUT | 3u << 24, 0x001020F2u, 0 };
    UINT *code = insert_after(ddi.desc.code, D3D10_SB_OPCODE_DCL_OUTPUT, D3D10_SB_OPCODE_DCL_OUTPUT_SIV, whole, 3);
    ddi.desc.code = code;
    size_t cb = 0;
    void *built = build(&ddi.desc, &cb);
    if (built) {
        SigElem e[32];
        UINT n, factor = 0, rest = 0;
        parse_sig(built, tags, 1, e, &n, 32);
        for (UINT i = 0; i < n; ++i) {
            if (e[i].reg != 0) continue;
            if (e[i].sysval) factor += e[i].mask;
            else rest += e[i].mask;
        }
        CHECK(n == 7 && factor == 0x1 && rest == 0xE, "%u elements, factor 0x%x, constant 0x%x", n, factor, rest);
    }
    free(built);
    free(code);
    free(b.p);
}

/* Test signatures that describe only part of the declared data. */
static void test_partial_entries(void)
{
    static const UINT in_tags[] = { DXBC_BLOB_TYPE_ISGN }, out_tags[] = { DXBC_BLOB_TYPE_OSGN };
    static DdiShader ddi;
    SigElem e[16];
    UINT n;
    size_t cb = 0;
    Blob b;

    if (compile_hlsl(HLSL_PS_SYSTEM_OUTPUTS, "main", "ps_5_0", &b) && to_ddi(&b, &ddi)) {
        /* The depth's type is not given, the coverage's entry is not there,
         * and a target has a part of its components. */
        UINT kept = 0, depth = 0;
        for (UINT i = 0; i < ddi.desc.output_count; ++i) {
            DdiEntry x = ddi.out[i];
            if (x.Register == UINT_MAX && x.RegisterComponentType != D3D10_SB_REGISTER_COMPONENT_FLOAT32)
                continue;
            if (x.Register == UINT_MAX)
                x.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_UNKNOWN;
            else
                x.Mask = 0x7;
            ddi.out[kept++] = x;
        }
        ddi.desc.output_count = kept;
        void *built = build(&ddi.desc, &cb);
        if (built) {
            UINT coverage = 0, targets = 0;
            parse_sig(built, out_tags, 1, e, &n, 16);
            for (UINT i = 0; i < n; ++i) {
                depth += !strcmp(e[i].name, "SV_Depth");
                coverage += !strcmp(e[i].name, "SV_Coverage");
                targets += !strcmp(e[i].name, "SV_Target") && e[i].mask == 0xF;
            }
            CHECK(n == 4 && depth == 1 && coverage == 1 && targets == 2,
                  "%u outputs: %u depth, %u coverage, %u whole targets", n, depth, coverage, targets);
        }
        free(built);
        free(b.p);
    } else {
        CHECK(0, "compile partial ps");
    }

    if (compile_hlsl(HLSL_VS_BASIC, "main", "vs_5_0", &b) && to_ddi(&b, &ddi)) {
        /* Keep one component of the first attribute and omit an attribute
         * with a signed integer input layout. */
        CHECK(ddi.in[0].SystemValue == 0 && ddi.in[1].SystemValue == 0 && ddi.in[0].Mask != 0x1, "two attributes");
        const UINT reg = ddi.in[1].Register, whole = ddi.in[0].Mask;
        ddi.in[0].Mask = 0x1;
        memmove(&ddi.in[1], &ddi.in[2], (ddi.desc.input_count - 2) * sizeof(ddi.in[0]));
        ddi.desc.input_count--;
        TRITON_SHADER_DESC *copy = NULL;
        triton_copy_shader_desc(&ddi.desc, &copy);
        if (copy) {
            triton_set_input_types(copy, triton_merge_input_types(triton_get_input_types(copy),
                                                                  triton_input_type(reg, D3D10_SB_REGISTER_COMPONENT_SINT32)));
            void *built = build(copy, &cb);
            if (built) {
                UINT first = 0, typed = 0;
                parse_sig(built, in_tags, 1, e, &n, 16);
                for (UINT i = 0; i < n; ++i) {
                    first += e[i].reg == ddi.in[0].Register;
                    if (e[i].reg == ddi.in[0].Register)
                        CHECK((e[i].mask & whole) == whole, "mask 0x%x of 0x%x", e[i].mask, whole);
                    typed += e[i].reg == reg && e[i].comp_type == D3D10_SB_REGISTER_COMPONENT_SINT32;
                }
                CHECK(first == 1 && typed == 1, "%u elements of the first attribute, %u of the layout's type", first, typed);
            }
            free(built);
        }
        free(copy);
        free(b.p);
    } else {
        CHECK(0, "compile partial vs");
    }
}

/* Reject malformed instructions at any position. */
static void test_damaged_code(void)
{
    static DdiShader ddi;
    Blob b;
    if (!compile_hlsl(HLSL_PS_BASIC, "main", "ps_5_0", &b) || !to_ddi(&b, &ddi)) {
        CHECK(0, "compile damaged ps");
        return;
    }
    const UINT total = ddi.desc.code[1];
    UINT *code = malloc(total * sizeof(UINT)), count = 0;
    for (UINT i = 2; i < total; i += (ddi.desc.code[i] >> 24) & 0x7F, ++count) {
        TRITON_SHADER_DESC desc = ddi.desc, *copy = NULL;
        memcpy(code, ddi.desc.code, total * sizeof(UINT));
        code[i] |= 0x7Fu << 24;   /* longer than what is left */
        desc.code = code;
        if (i + 0x7F <= total) continue;
        const HRESULT hr = triton_copy_shader_desc(&desc, &copy);
        CHECK(hr == E_INVALIDARG && !copy, "damaged at %u of %u: 0x%08lx", i, total, hr);
        free(copy);
    }
    CHECK(count > 4, "%u instructions", count);
    free(code);
    free(b.p);
}

/* min-precision DDI entries -> ISG1/OSG1 emission, and a vertex shader's
 * inputs typed otherwise. */
static void test_min_prec_and_input_types(void)
{
    static const UINT in_tags[]  = { DXBC_BLOB_TYPE_ISG1, DXBC_BLOB_TYPE_ISGN };
    static DdiShader ddi;
    Blob b;
    if (!compile_hlsl(HLSL_VS_BASIC, "main", "vs_5_0", &b)) {
        CHECK(0, "compile vs for min precision");
        return;
    }

    for (int prec = 0; prec <= 1 && to_ddi(&b, &ddi); ++prec) {
        if (prec)
            for (UINT i = 0; i < ddi.desc.input_count; ++i)
                if (ddi.in[i].SystemValue == 0)
                    ddi.in[i].MinPrecision = D3D11_SB_OPERAND_MIN_PRECISION_FLOAT_16;

        size_t cb = 0;
        void *built = build(&ddi.desc, &cb);
        if (!built) continue;
        CHECK(find_chunk(built, prec ? DXBC_BLOB_TYPE_ISG1 : DXBC_BLOB_TYPE_ISGN,
                         NULL) != NULL, "input chunk variant (prec=%d)", prec);
        free(built);

        /* Every attribute is read as sint: three registers of float. */
        const uint64_t types = triton_get_input_types(&ddi.desc);
        CHECK(types == 0x3Full, "input types 0x%llx (prec=%d)", types, prec);
        uint64_t layout = 0;
        for (UINT reg = 0; reg < 8; ++reg)
            layout |= triton_input_type(reg, triton_get_format_type(DXGI_FORMAT_R16G16_SINT));
        const uint64_t merged = triton_merge_input_types(types, layout);
        CHECK(merged == 0x2Aull, "merged types 0x%llx (prec=%d)", merged, prec);
        CHECK(triton_merge_input_types(types, 0) == types, "a layout without the registers");

        TRITON_SHADER_DESC *copy = NULL;
        triton_copy_shader_desc(&ddi.desc, &copy);
        CHECK(copy != NULL, "copy");
        if (!copy) continue;
        triton_set_input_types(copy, merged);
        built = build(copy, &cb);
        free(copy);
        if (!built) continue;
        SigElem ti[128];
        UINT nti, generic_count = 0;
        parse_sig(built, in_tags, 2, ti, &nti, 128);
        for (UINT i = 0; i < nti; ++i) {
            if (ti[i].sysval == 0) {
                CHECK(ti[i].comp_type == 2, "compType %u of reg %u (prec=%d)",
                      ti[i].comp_type, ti[i].reg, prec);
                ++generic_count;
            } else {
                CHECK(ti[i].comp_type == 1, "system value of type %u", ti[i].comp_type);
            }
        }
        CHECK(generic_count == 3, "%u generic inputs (prec=%d)", generic_count, prec);
        free(built);
    }
    free(b.p);
}

/* Apply the selected backend workarounds and replace *built. */
static HRESULT patch(uint32_t flags, const uint32_t *coverage, void **built, size_t *pcb)
{
    struct triton_wa_config cfg;
    triton_wa_init(&cfg, flags);
    return triton_wa_patch_shader(&cfg, coverage, built, pcb);
}

static int disasm_count(const void *dxbc, size_t cb, const char *needle);

/* The scalar-input widen workaround (flag-gated). */
static void test_widen_flag(void)
{
    static const char *src =
        "float4 main(float s : PSIZE, uint vid : SV_VertexID)"
        "    : SV_Position { return float4(s, (float)vid, 0, 1); }";
    static const UINT in_tags[]  = { DXBC_BLOB_TYPE_ISGN };
    Blob b;
    if (!compile_hlsl(src, "main", "vs_5_0", &b)) {
        CHECK(0, "compile widen vs");
        return;
    }

    for (int widen = 0; widen <= 1; ++widen) {
        size_t cb = 0;
        void *built = rebuild(&b, &cb, 0);
        if (!built) continue;
        CHECK(patch(widen ? TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK : 0, NULL, &built, &cb) == S_OK,
              "patch widen=%d", widen);
        validate_container(built, cb);
        SigElem ti[16];
        UINT nti;
        parse_sig(built, in_tags, 1, ti, &nti, 16);
        UINT scalar_count = 0, vertex_id_count = 0;
        for (UINT i = 0; i < nti; ++i) {
            if (ti[i].sysval == 0) {
                ++scalar_count;
                CHECK(ti[i].mask == (widen ? 0x3u : 0x1u),
                      "scalar input mask %x widen=%d", ti[i].mask, widen);
            }
            if (ti[i].sysval == 6) {  /* SV_VertexID must never widen */
                ++vertex_id_count;
                CHECK(ti[i].mask == 0x1u, "vertexid mask %x", ti[i].mask);
            }
        }
        CHECK(scalar_count == 1 && vertex_id_count == 1,
              "widen shader shape (%u scalar, %u vid)", scalar_count, vertex_id_count);
        free(built);
    }
    free(b.p);
}

/* Change only noperspective interpolation to linear. */
static void test_linearize(void)
{
    static const char *src =
        "float4 main(noperspective float4 a : A, linear float4 b : B,"
        "            noperspective centroid float4 c : C) : SV_Target"
        "{ return a + b * c; }";
    Blob b;
    if (!compile_hlsl(src, "main", "ps_5_0", &b)) {
        CHECK(0, "compile linearize ps");
        return;
    }
    size_t cb = 0;
    void *built = rebuild(&b, &cb, 0);
    if (built) {
        const size_t size_before = cb;
        CHECK(disasm_count(built, cb, "noperspective") == 2, "noperspective inputs in the source");
        CHECK(patch(TRITON_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT, NULL, &built, &cb) == S_OK, "patch linearize");
        validate_container(built, cb);
        CHECK(cb == size_before, "size kept (%zu vs %zu)", cb, size_before);
        CHECK(disasm_count(built, cb, "noperspective") == 0, "none left");
        CHECK(disasm_count(built, cb, "dcl_input_ps linear") == 3, "three linear inputs");
        free(built);
    }
    free(b.p);
}

/* Match output and input names by register even when the consuming stage
 * skips some outputs. */
static void test_stage_linkage(void)
{
    static const char *vs =
        "struct O { float4 p : SV_Position; float4 a : A; float4 b : B; float2 c : C; float2 d : D; };"
        "O main(float4 v : V) { O o; o.p = v; o.a = v; o.b = v * 2; o.c = v.xy; o.d = v.zw; return o; }";
    static const char *ps =
        "struct I { float4 p : SV_Position; float4 a : A; float4 b : B; float2 c : C; float2 d : D; };"
        "float4 main(I i) : SV_Target { return i.b + i.d.xyxy; }";
    static const UINT in_tags[]  = { DXBC_BLOB_TYPE_ISGN };
    static const UINT out_tags[] = { DXBC_BLOB_TYPE_OSGN };
    static DdiShader reader;
    Blob bv, bp;
    if (!compile_hlsl(vs, "main", "vs_5_0", &bv) || !compile_hlsl(ps, "main", "ps_5_0", &bp)) {
        CHECK(0, "compile linkage shaders");
        return;
    }

    /* Only B and D appear in the input signature. */
    to_ddi(&bp, &reader);
    UINT kept = 0;
    for (UINT i = 0; i < reader.desc.input_count; ++i)
        if (reader.in[i].Register == 2 || (reader.in[i].Register == 3 && reader.in[i].Mask == 0xC))
            reader.in[kept++] = reader.in[i];
    CHECK(kept == 2, "%u inputs kept", kept);
    reader.desc.input_count = kept;

    size_t cbv = 0, cbp = 0;
    void *writer = rebuild(&bv, &cbv, 0), *built = build(&reader.desc, &cbp);
    if (writer && built) {
        SigElem out[16], in[16];
        UINT no, ni;
        parse_sig(writer, out_tags, 1, out, &no, 16);
        parse_sig(built, in_tags, 1, in, &ni, 16);
        CHECK(ni == 2, "%u inputs", ni);
        for (UINT i = 0; i < ni; ++i) {
            const SigElem *o = find_elem(out, no, 0, in[i].reg, in[i].mask);
            CHECK(o && !strcmp(o->name, in[i].name) && o->semantic_index == in[i].semantic_index,
                  "register %u mask %x is %s%u, written as %s%u", in[i].reg, in[i].mask,
                  in[i].name, in[i].semantic_index, o ? o->name : "?", o ? o->semantic_index : 0);
        }
    }
    free(writer);
    free(built);
    free(bv.p);
    free(bp.p);
}

/* A stream output declaration in the API's terms. */
static void test_stream_output(void)
{
    static DdiShader ddi;
    Blob b;
    if (!compile_hlsl(HLSL_GS_MULTISTREAM, "main", "gs_5_0", &b) || !to_ddi(&b, &ddi)) {
        CHECK(0, "compile stream output gs");
        return;
    }
    static const D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY decl[] = {
        { 0, 0, 0, 0xF },   /* stream 0's SV_Position */
        { 1, 1, 1, 0x6 },   /* stream 1's TEXCOORD0.yz */
        { 0, 0, 9, 0xF },   /* no such register */
    };
    ddi.desc.so_decl = decl;
    ddi.desc.so_decl_count = 3;
    D3D11_SO_DECLARATION_ENTRY so[3];
    void *built = NULL;
    size_t cb = 0;
    CHECK(triton_rebuild_dxbc_container(&ddi.desc, so, &built, &cb) == S_OK, "build with stream output");
    CHECK(so[0].SemanticName && !strcmp(so[0].SemanticName, "SV_Position") && so[0].SemanticIndex == 0 &&
          so[0].Stream == 0 && so[0].StartComponent == 0 && so[0].ComponentCount == 4, "position entry");
    CHECK(so[1].SemanticName && !strcmp(so[1].SemanticName, "ATTRIB") && so[1].SemanticIndex == 4 &&
          so[1].Stream == 1 && so[1].StartComponent == 1 && so[1].ComponentCount == 2 && so[1].OutputSlot == 1,
          "attribute entry");
    CHECK(so[2].SemanticName == NULL && so[2].ComponentCount == 4, "gap entry");
    free(built);
    free(b.p);
}

/* An application's container which comes without a digest is given one:
 * D3D12 is offered only on a back end
 * which takes DXIL, in a signed container. */
static void test_container_digest(void)
{
    Blob b;
    if (!compile_hlsl(HLSL_PS_BASIC, "main", "ps_5_0", &b)) {
        CHECK(0, "compile digest ps");
        return;
    }
    BYTE digest[16];
    memcpy(digest, (const BYTE *)b.p + 4, sizeof(digest));
    memset((BYTE *)b.p + 4, 0, sizeof(digest));

    D3D12DDIARG_CREATE_SHADER_0010 args;
    memset(&args, 0, sizeof(args));
    args.pShaderCode = (const UINT *)b.p;
    TRITON12_SHADER s;
    D3D12DDI_HSHADER h;
    h.pDrvPrivate = &s;
    t12_create_shader_common(&args, h, "test");
    CHECK(s.container != NULL && s.size == b.cb, "container kept");
    if (s.container)
        CHECK(!memcmp((const BYTE *)s.container + 4, digest, sizeof(digest)), "digest given");
    free(s.container);
    free(b.p);
}

/* Operand census of a container's code chunk over the instructions the
 * coverage rewriter walks: vCoverage reads, one-component 32-bit immediates
 * equal to `value`, and four-component 64-bit immediates. */
/* Count tokens including nested index operands. Return zero for a truncated
 * operand. */
static UINT operand_len(const UINT *op, const UINT *end)
{
    const UINT *p = op;
    if (p >= end) return 0;
    const UINT t = *p++;
    for (UINT ext = t; ext & 0x80000000u;) {    /* extended operand tokens */
        if (p >= end) return 0;
        ext = *p++;
    }
    const UINT type = (t >> 12) & 0xffu;
    if (type == SM4_OPTYPE_IMMEDIATE32 || type == SM4_OPTYPE_IMMEDIATE64) {
        /* Four components are four tokens of either type: a 64-bit one
         * holds two doubles there. */
        if ((t & 3u) == 1u)
            p += type == SM4_OPTYPE_IMMEDIATE64 ? 2u : 1u;
        else if ((t & 3u) == 2u)
            p += 4u;
    }
    const UINT dims = (t >> 20) & 3u;
    for (UINT d = 0; d < dims; d++) {
        const UINT rep = (t >> (22 + 3 * d)) & 7u;
        if (rep == 0 || rep == 3) p += 1;       /* immediate32 (+ relative) */
        if (rep == 1 || rep == 4) p += 2;       /* immediate64 (+ relative) */
        if (rep >= 2) {                         /* a relative index: an operand */
            const UINT n = operand_len(p, end);
            if (!n) return 0;
            p += n;
        }
    }
    return p <= end ? (UINT)(p - op) : 0;
}

/* Skip declaration and custom data tokens when scanning operands. */
static BOOL opcode_is_decl(UINT opcode)
{
    return opcode == SM4_OPCODE_CUSTOMDATA ||
           (opcode >= 88 && opcode <= 106) ||   /* dcl_resource .. dcl_global_flags */
           (opcode >= 143 && opcode <= 162) ||  /* dcl_stream .. dcl_resource_structured */
           opcode == 206;                       /* dcl_gs_instance_count */
}

static void count_operands(const void *dxbc, UINT value,
                           UINT *cov, UINT *imm, UINT *imm64)
{
    *cov = *imm = *imm64 = 0;
    UINT cb = 0;
    const UINT *tok = (const UINT *)find_chunk(dxbc, DXBC_BLOB_TYPE_SHEX, &cb);
    CHECK(tok && cb >= 8, "code chunk");
    if (!tok || cb < 8) return;
    const UINT *end = tok + tok[1], *ins = tok + 2;
    CHECK(tok[1] * 4 <= cb, "program length");
    while (ins < end) {
        const UINT opcode = ins[0] & 0x7ffu;
        const UINT tok_count = opcode == SM4_OPCODE_CUSTOMDATA ? ins[1] : (ins[0] >> 24) & 0x7fu;
        CHECK(tok_count != 0 && tok_count <= (UINT)(end - ins), "instruction length (opcode 0x%x)", opcode);
        if (!tok_count || tok_count > (UINT)(end - ins)) return;
        if (!opcode_is_decl(opcode)) {
            UINT k = 1;
            for (UINT ext = ins[0]; (ext & 0x80000000u) && k < tok_count;)   /* extended opcode tokens */
                ext = ins[k++];
            while (k < tok_count) {
                const UINT len = operand_len(ins + k, ins + tok_count);
                CHECK(len != 0, "operand length (opcode 0x%x)", opcode);
                if (!len) break;
                const UINT type = (ins[k] >> 12) & 0xffu;
                if (type == SM5_OPTYPE_INPUT_COVERAGE_MASK)
                    ++*cov;
                else if (type == SM4_OPTYPE_IMMEDIATE32 && (ins[k] & 3u) == 1u &&
                         ins[k + len - 1] == value)
                    ++*imm;
                else if (type == SM4_OPTYPE_IMMEDIATE64 && (ins[k] & 3u) == 2u)
                    ++*imm64;
                k += len;
            }
        }
        ins += tok_count;
    }
    CHECK(ins == end, "walked the whole program");
}

typedef HRESULT (WINAPI *PFN_D3DDisassemble)(const void*, size_t, UINT,
                                              const char*, void**);
static PFN_D3DDisassemble d3d_disassemble;

/* Occurrences of `needle` in the fxc disassembly of a container, or -1 when
 * the disassembler rejects it. */
static int disasm_count(const void *dxbc, size_t cb, const char *needle)
{
    typedef struct { void **vtbl; } Obj;
    void *blob = NULL;
    if (FAILED(d3d_disassemble(dxbc, cb, 0, NULL, &blob)) || !blob)
        return -1;
    Obj *b = (Obj *)blob;
    const char *text = (const char *)((void *(*)(void*))b->vtbl[3])(blob);
    int n = 0;
    for (const char *s = strstr(text, needle); s; s = strstr(s + 1, needle))
        ++n;
    ((ULONG (*)(void*))b->vtbl[2])(blob);
    return n;
}

/* Check that each workaround responds only to its assigned flag. */
static void test_registry(void)
{
    static const struct { enum triton_wa_id id; uint32_t flag; } by_flag[] = {
        { TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK, TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK },
        { TRITON_WA_ID_LINEARIZE_NOPERSPECTIVE_PS_INPUT, TRITON_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT },
        { TRITON_WA_ID_TIR_FIXED_COVERAGE_PS, TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR },
        { TRITON_WA_ID_OM_SAMPLE_MASK_WITHOUT_TARGETS, TRITON_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS },
        { TRITON_WA_ID_STREAM_OUTPUT_GAPS, TRITON_WA_STREAM_OUTPUT_GAPS },
        { TRITON_WA_ID_LIFT_MSAA_FAMILY, TRITON_WA_LIFT_MSAA_FAMILY },
        { TRITON_WA_ID_CONSERVATIVE_RASTER_TIER1_LABEL,
          TRITON_WA_CONSERVATIVE_RASTER_TIER1_LABEL },
    };
    /* The table is indexed by id, so an id without an entry is a zeroed
     * hole the size check does not see. */
    for (UINT id = 0; id < TRITON_WA_ID_COUNT; id++)
        CHECK(triton_wa_name((enum triton_wa_id)id) != NULL,
              "workaround %u has no registry entry", id);
    /* Verify that workaround flags are unique and contiguous across host and
     * guest. */
    uint32_t all = 0;
    for (UINT i = 0; i < sizeof(by_flag) / sizeof(by_flag[0]); i++)
        all |= by_flag[i].flag;
    CHECK(sizeof(by_flag) / sizeof(by_flag[0]) == TRITON_WA_ID_COUNT,
          "%u workarounds, %u keyed here",
          (unsigned)TRITON_WA_ID_COUNT, (unsigned)(sizeof(by_flag) / sizeof(by_flag[0])));
    CHECK(all == (1u << TRITON_WA_ID_COUNT) - 1u, "workaround flags 0x%x", all);
    struct triton_wa_config cfg;
    for (UINT i = 0; i < sizeof(by_flag) / sizeof(by_flag[0]); i++) {
        triton_wa_init(&cfg, by_flag[i].flag);
        for (UINT j = 0; j < sizeof(by_flag) / sizeof(by_flag[0]); j++)
            CHECK(triton_wa_enabled(&cfg, by_flag[j].id) == (i == j),
                  "%s with the flag of %s", triton_wa_name(by_flag[j].id),
                  triton_wa_name(by_flag[i].id));
    }
}

/* The vCoverage substitution for target-independent rasterization. */
static void test_input_coverage(void)
{
    Blob in, out;
    if (!compile_hlsl(HLSL_PS_COVERAGE_IN, "main", "ps_5_0", &in)) {
        CHECK(0, "compile coverage-input ps");
        return;
    }
    if (!compile_hlsl(HLSL_PS_COVERAGE, "main", "ps_5_0", &out)) {
        CHECK(0, "compile coverage-output ps");
        free(in.p);
        return;
    }
    static DdiShader ddi;
    struct triton_wa_config on, off;
    triton_wa_init(&on, TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR);
    triton_wa_init(&off, 0);
    CHECK(to_ddi(&in, &ddi) && triton_wa_patches_coverage(&on, &ddi.desc), "SV_Coverage input declared");
    CHECK(!triton_wa_patches_coverage(&off, &ddi.desc), "not asked for");
    CHECK(to_ddi(&out, &ddi) && !triton_wa_patches_coverage(&on, &ddi.desc), "SV_Coverage output is not a read");

    const UINT sentinel = 0x5A5A5A5Au;
    size_t cb = 0;
    void *built = rebuild(&in, &cb, 0);
    if (built) {
        UINT cov, imm, imm64;
        count_operands(built, sentinel, &cov, &imm, &imm64);
        CHECK(cov >= 1, "vCoverage reads in the source (%u)", cov);
        CHECK(imm == 0, "no sentinel immediates in the source (%u)", imm);
        CHECK(imm64 >= 1, "double immediates in the source (%u)", imm64);

        size_t fixed_size = cb;
        void *fixed = malloc(cb);
        memcpy(fixed, built, cb);
        CHECK(patch(0, &sentinel, &fixed, &fixed_size) == S_OK, "fixed-coverage copy");
        if (fixed) {
            validate_container(fixed, fixed_size);
            CHECK(fixed_size == cb + cov * sizeof(UINT),
                  "copy grew by one DWORD per read (%zu vs %zu)", fixed_size, cb);
            UINT cov2, imm2, imm64b;
            count_operands(fixed, sentinel, &cov2, &imm2, &imm64b);
            CHECK(cov2 == 0, "no vCoverage read left (%u)", cov2);
            CHECK(imm2 == cov, "one immediate per read (%u vs %u)", imm2, cov);
            CHECK(imm64b == imm64, "double immediates kept (%u vs %u)",
                  imm64b, imm64);
            CHECK(d3d_disassemble != NULL, "D3DDisassemble available");
            if (d3d_disassemble) {
                CHECK(disasm_count(built, cb, "vCoverage") == 1 + (int)cov,
                      "fxc disassembly of the source");
                CHECK(disasm_count(fixed, fixed_size, "vCoverage") == 1,
                      "fxc disassembles the copy with only the declaration");
            }
            CHECK(FAILED(patch(0, &sentinel, &fixed, &fixed_size)),
                  "nothing left to replace in the copy");
            free(fixed);
        }
        free(built);
    }

    size_t built_out_size = 0;
    void *built_out = rebuild(&out, &built_out_size, 0);
    if (built_out) {
        CHECK(FAILED(patch(0, &sentinel, &built_out, &built_out_size)),
              "SV_Coverage output: no copy");
        free(built_out);
    }
    free(in.p);
    free(out.p);
}

/* For forced sample counts on a single-sample host, the coverage workaround
 * must reduce the mask to either all samples or none. */
static void test_pso12_sample_mask(void)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;
    memset(&gd, 0, sizeof(gd));
    gd.RasterizerState.ForcedSampleCount = 4;
    gd.NumRenderTargets = 1;
    gd.SampleDesc.Count = 1;
    struct triton_wa_config on, off;
    triton_wa_init(&on, TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR);
    triton_wa_init(&off, 0);
    gd.SampleMask = 0xEu;
    CHECK(triton12_wa_pso_sample_mask(&on, &gd) == 0xFFFFFFFFu,
          "mask 0xE of 4 forced samples keeps the pixel");
    gd.SampleMask = 0xF0u;
    CHECK(triton12_wa_pso_sample_mask(&on, &gd) == 0u,
          "mask 0xF0 of 4 forced samples drops the pixel");
    CHECK(triton12_wa_pso_sample_mask(&off, &gd) == 0xF0u,
          "the app's mask with the flag clear");
}

int main(void)
{
    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    if (!compiler) {
        printf("d3dcompiler_47.dll not found\n");
        return 2;
    }
    d3d_compile = (PFN_D3DCompile)GetProcAddress(compiler, "D3DCompile");
    if (!d3d_compile) {
        printf("D3DCompile not found\n");
        return 2;
    }
    d3d_disassemble = (PFN_D3DDisassemble)GetProcAddress(compiler, "D3DDisassemble");

    test_hashes();
    test_rebuilds();
    test_missing_entries();
    test_gs_output_range();
    test_packed_patch_constant();
    test_partial_entries();
    test_damaged_code();
    test_min_prec_and_input_types();
    test_stage_linkage();
    test_stream_output();
    test_widen_flag();
    test_linearize();
    test_input_coverage();
    test_pso12_sample_mask();
    test_registry();
    test_container_digest();

    printf("%d checks, %d failures\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
