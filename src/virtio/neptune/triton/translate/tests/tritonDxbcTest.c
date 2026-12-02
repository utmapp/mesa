/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Verification harness for tritonDxbc.cpp.
 *
 * Uses d3dcompiler_47 as the gold reference: real fxc containers validate
 * the modified-MD5 hash, and fxc's own signature chunks - converted to
 * DDI-shaped entries and fed back through tritonBuildDxbc together with the
 * fxc token stream - validate semantic naming, indexing, masks, component
 * types and chunk-variant selection element-for-element.
 */

#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "tritonDxbc.h"
#include "triton_log.h"
#include "tritonWaConfig.h"
/* The DDI headers define their constants as variables in C, and the
 * workaround library already holds a definition of each. */
#define _D3D10_CONSTANTS
#define _D3D10_1_CONSTANTS
#define _D3D12DDI_CONSTANTS
#include "tritonWa12.h"

/* What the host asks for, which the test sets: by default nothing. */
static struct triton_wa_config g_wa = { 0 };

/* The test is the winsys of the code it links: its log lines go to the
 * debugger, as the driver's do. */
void
triton_log_raw(const char *line)
{
    OutputDebugStringA(line);
}

/* The container format, as much of it as the test reads by itself. */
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
    const void*, SIZE_T, const char*, const void*, void*,
    const char*, const char*, UINT, UINT, void**, void**);

typedef struct Blob { void *p; SIZE_T cb; } Blob;

static PFN_D3DCompile s_D3DCompile;

static int compileHlsl(const char *src, const char *entry, const char *target,
                       Blob *out)
{
    /* ID3DBlob vtable: QI, AddRef, Release, GetBufferPointer, GetBufferSize */
    typedef struct { void **vtbl; } Obj;
    void *blob = NULL, *err = NULL;
    HRESULT hr = s_D3DCompile(src, strlen(src), NULL, NULL, NULL,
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
    SIZE_T (*gbs)(void*) = (SIZE_T (*)(void*))b->vtbl[4];
    out->cb = gbs(blob);
    out->p  = malloc(out->cb);
    memcpy(out->p, gbp(blob), out->cb);
    ULONG (*rel)(void*) = (ULONG (*)(void*))b->vtbl[2];
    rel(blob);
    if (err) { Obj *e = (Obj *)err; ((ULONG (*)(void*))e->vtbl[2])(err); }
    return 1;
}

/* ---------- generic container / signature parsing ---------- */

static const void *findChunk(const void *dxbc, UINT fourcc, UINT *pcb)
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
    UINT stream, semIdx, sysval, compType, reg, mask, used, minPrec;
    char name[64];
} SigElem;

/* Returns entry size used, 0 on absence. */
static UINT parseSig(const void *dxbc, const UINT *fourccs, UINT nFourcc,
                     SigElem *out, UINT *pn, UINT maxn)
{
    const BYTE *body = NULL;
    UINT cb = 0, fcc = 0;
    for (UINT i = 0; i < nFourcc && !body; ++i) {
        body = (const BYTE *)findChunk(dxbc, fourccs[i], &cb);
        fcc = fourccs[i];
    }
    *pn = 0;
    if (!body) return 0;

    UINT cbEntry = 24, hasStream = 0, hasPrec = 0;
    if (fcc == DXBC_BLOB_TYPE_OSG5) { cbEntry = 28; hasStream = 1; }
    if (fcc == DXBC_BLOB_TYPE_ISG1 || fcc == DXBC_BLOB_TYPE_OSG1 ||
        fcc == DXBC_BLOB_TYPE_PSG1) { cbEntry = 32; hasStream = 1; hasPrec = 1; }

    UINT n = ((const UINT *)body)[0];
    const BYTE *e = body + 8;
    for (UINT i = 0; i < n && i < maxn; ++i, e += cbEntry) {
        const BYTE *f = e + (hasStream ? 4 : 0);
        SigElem *s = &out[i];
        s->stream   = hasStream ? *(const UINT *)e : 0;
        UINT off    = *(const UINT *)(f + 0);
        s->semIdx   = *(const UINT *)(f + 4);
        s->sysval   = *(const UINT *)(f + 8);
        s->compType = *(const UINT *)(f + 12);
        s->reg      = *(const UINT *)(f + 16);
        s->mask     = *(const BYTE *)(f + 20);
        s->used     = *(const BYTE *)(f + 21);
        s->minPrec  = hasPrec ? *(const UINT *)(e + 28) : 0;
        strncpy_s(s->name, sizeof(s->name), (const char *)body + off, _TRUNCATE);
        ++*pn;
    }
    return cbEntry;
}

/* ---------- fxc signature -> DDI entries ----------
 *
 * 20-byte D3D11_1DDIARG_SIGNATURE_ENTRY2 shape: SystemValue, Register,
 * Mask(byte), Stream(byte), pad2, RegisterComponentType, MinPrecision.
 * Blob D3D_NAMEs 0..10 equal the SB_NAMEs; tess factors expand to the
 * fine-grained SB_NAMEs; PS output names (TARGET..STENCILREF, 64..69)
 * reach the DDI as UNDEFINED. */
typedef struct DdiEntry {
    UINT sysval, reg;
    BYTE mask, stream, pad0, pad1;
    UINT compType, minPrec;
} DdiEntry;

static UINT sigToDdi(const SigElem *in, UINT n, DdiEntry *out)
{
    UINT quadEdge = 11, quadIn = 15, triEdge = 17, cLine = 21;
    for (UINT i = 0; i < n; ++i) {
        UINT sv = in[i].sysval;
        if (sv >= 64) sv = 0;
        else if (sv == 11) sv = quadEdge++;         /* QUAD_EDGE -> 11..14 */
        else if (sv == 12) sv = quadIn++;           /* QUAD_INSIDE -> 15,16 */
        else if (sv == 13) sv = triEdge++;          /* TRI_EDGE -> 17..19 */
        else if (sv == 14) sv = 20;                 /* TRI_INSIDE */
        else if (sv == 15) sv = 21;                 /* LINE_DETAIL */
        else if (sv == 16) sv = 22;                 /* LINE_DENSITY */
        (void)cLine;
        out[i].sysval   = sv;
        out[i].reg      = in[i].reg;
        out[i].mask     = (BYTE)in[i].mask;
        out[i].stream   = (BYTE)in[i].stream;
        out[i].pad0 = out[i].pad1 = 0;
        out[i].compType = in[i].compType;
        out[i].minPrec  = in[i].minPrec;
    }
    return n;
}

/* The digest tritonDxbcSign gives a container: of a copy, so the original
 * keeps its own. */
static BOOL signedDigest(const void *dxbc, SIZE_T cb, uint8_t digest[16])
{
    void *copy = malloc(cb);
    if (!copy)
        return FALSE;
    memcpy(copy, dxbc, cb);
    const BOOL ok = tritonDxbcSign(copy, cb);
    memcpy(digest, (const BYTE *)copy + 4, 16);
    free(copy);
    return ok;
}

/* Structural self-check every produced container must pass. */
static void validateContainer(const void *dxbc, SIZE_T cb)
{
    const UINT *h = (const UINT *)dxbc;
    CHECK(h[0] == DXBC_MAGIC, "magic");
    CHECK(h[5] == 1, "version");
    CHECK(h[6] == (UINT)cb, "cbTotal %u vs %zu", h[6], cb);
    UINT count = h[7];
    CHECK(count >= 3 && count <= 4, "chunk count %u", count);
    uint8_t digest[16];
    CHECK(signedDigest(dxbc, cb, digest) && memcmp(digest, h + 1, 16) == 0,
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
static void checkFxcHash(const Blob *b)
{
    uint8_t digest[16];
    CHECK(signedDigest(b->p, b->cb, digest) &&
          memcmp(digest, (const BYTE *)b->p + 4, 16) == 0,
          "hash matches fxc (size %zu, size%%64=%zu)", b->cb, b->cb % 64);
}

/* Down-convert to the 12-byte pre-11.1 entry: no stream, component type
 * or min precision. */
static void packDdi12(const DdiEntry *in, UINT n, BYTE *out)
{
    for (UINT i = 0; i < n; ++i) {
        BYTE *e = out + (size_t)i * 12;
        *(UINT *)(e + 0) = in[i].sysval;
        *(UINT *)(e + 4) = in[i].reg;
        e[8] = in[i].mask; e[9] = e[10] = e[11] = 0;
    }
}

/* Rebuild a container from an fxc blob's own token stream + DDI-ized
 * signatures. */
static void *rebuild(const Blob *fxc, SIZE_T *pcb,
                     int fZeroIn, int fZeroOut, UINT stride)
{
    static const UINT codeTags[] = { DXBC_BLOB_TYPE_SHEX, DXBC_BLOB_TYPE_SHDR };
    static const UINT inTags[]  = { DXBC_BLOB_TYPE_ISG1, DXBC_BLOB_TYPE_ISGN };
    static const UINT outTags[] = { DXBC_BLOB_TYPE_OSG1, DXBC_BLOB_TYPE_OSG5,
                                    DXBC_BLOB_TYPE_OSGN };
    static const UINT pcTags[]  = { DXBC_BLOB_TYPE_PSG1, DXBC_BLOB_TYPE_PCSG };

    UINT cbCode = 0;
    const UINT *tokens = (const UINT *)findChunk(fxc->p, codeTags[0], &cbCode);
    if (!tokens) tokens = (const UINT *)findChunk(fxc->p, codeTags[1], &cbCode);
    CHECK(tokens != NULL, "code chunk present");
    if (!tokens) return NULL;

    SigElem si[128], so[128], sp[128];
    UINT ni = 0, no = 0, np = 0;
    parseSig(fxc->p, inTags, 2, si, &ni, 128);
    parseSig(fxc->p, outTags, 3, so, &no, 128);
    parseSig(fxc->p, pcTags, 2, sp, &np, 128);

    DdiEntry di[128], dout[128], dp[128];
    sigToDdi(si, ni, di);
    sigToDdi(so, no, dout);
    sigToDdi(sp, np, dp);

    if (fZeroIn) ni = 0;
    if (fZeroOut) no = 0;

    BYTE di12[128 * 12], dout12[128 * 12], dp12[128 * 12];
    const void *pi = di, *po = dout, *pp = dp;
    if (stride == 12) {
        packDdi12(di, ni, di12);
        packDdi12(dout, no, dout12);
        packDdi12(dp, np, dp12);
        pi = di12; po = dout12; pp = dp12;
    }

    void *built = tritonBuildDxbc(tritonWaDxbcEdits(&g_wa), tokens, cbCode,
                                  ni ? pi : NULL, ni,
                                  no ? po : NULL, no,
                                  np ? pp : NULL, np,
                                  stride, pcb);
    CHECK(built != NULL, "tritonBuildDxbc");
    if (built) validateContainer(built, *pcb);
    return built;
}

static const SigElem *findElem(const SigElem *a, UINT n, UINT stream, UINT reg,
                               UINT maskBit)
{
    for (UINT i = 0; i < n; ++i)
        if (a[i].stream == stream && a[i].reg == reg
            && (a[i].mask & maskBit))
            return &a[i];
    return NULL;
}

/* Compare our signature against fxc's element-for-element on the fields with
 * a canonical value (arbitrary-semantic NAMES legitimately differ: fxc keeps
 * the HLSL name, triton says ATTRIBn). */
static void compareSig(const char *what, const SigElem *fx, UINT nfx,
                       const SigElem *tr, UINT ntr)
{
    CHECK(nfx == ntr, "%s: element count fxc=%u triton=%u", what, nfx, ntr);
    for (UINT i = 0; i < nfx; ++i) {
        const SigElem *f = &fx[i];
        const SigElem *t = findElem(tr, ntr, f->stream, f->reg,
                                    f->mask ? f->mask : 1);
        if (f->reg == 0xFFFFFFFFu) {
            /* register-less: match by name */
            t = NULL;
            for (UINT j = 0; j < ntr; ++j)
                if (strcmp(tr[j].name, f->name) == 0) { t = &tr[j]; break; }
        }
        CHECK(t != NULL, "%s: fxc elem %u (%s%u reg %d) present",
              what, i, f->name, f->semIdx, (int)f->reg);
        if (!t) continue;
        CHECK(t->mask == f->mask, "%s %s%u: mask %x vs fxc %x",
              what, f->name, f->semIdx, t->mask, f->mask);
        CHECK(t->sysval == f->sysval, "%s %s%u: sysval %u vs fxc %u",
              what, f->name, f->semIdx, t->sysval, f->sysval);
        CHECK(t->compType == f->compType, "%s %s%u: compType %u vs fxc %u",
              what, f->name, f->semIdx, t->compType, f->compType);
        if (_strnicmp(f->name, "SV_", 3) == 0) {
            CHECK(strcmp(t->name, f->name) == 0, "%s: name %s vs fxc %s",
                  what, t->name, f->name);
            CHECK(t->semIdx == f->semIdx, "%s %s: semIdx %u vs fxc %u",
                  what, f->name, t->semIdx, f->semIdx);
        }
    }
}

static void compareVsFxc(const char *what, const Blob *fxc, int fZeroIn,
                         int fZeroOut, UINT stride,
                         UINT expectOutFcc, UINT expectCodeFcc)
{
    SIZE_T cb = 0;
    void *built = rebuild(fxc, &cb, fZeroIn, fZeroOut, stride);
    if (!built) return;

    CHECK(findChunk(built, expectCodeFcc, NULL) != NULL,
          "%s: code chunk fourcc", what);
    if (expectOutFcc)
        CHECK(findChunk(built, expectOutFcc, NULL) != NULL,
              "%s: output signature fourcc", what);

    static const UINT inTags[]  = { DXBC_BLOB_TYPE_ISG1, DXBC_BLOB_TYPE_ISGN };
    static const UINT outTags[] = { DXBC_BLOB_TYPE_OSG1, DXBC_BLOB_TYPE_OSG5,
                                    DXBC_BLOB_TYPE_OSGN };
    static const UINT pcTags[]  = { DXBC_BLOB_TYPE_PSG1, DXBC_BLOB_TYPE_PCSG };

    SigElem fi[128], fo[128], fp[128], ti[128], to[128], tp[128];
    UINT nfi, nfo, nfp, nti, nto, ntp;
    parseSig(fxc->p, inTags, 2, fi, &nfi, 128);
    parseSig(fxc->p, outTags, 3, fo, &nfo, 128);
    parseSig(fxc->p, pcTags, 2, fp, &nfp, 128);
    parseSig(built, inTags, 2, ti, &nti, 128);
    parseSig(built, outTags, 3, to, &nto, 128);
    parseSig(built, pcTags, 2, tp, &ntp, 128);

    char buf[128];
    sprintf_s(buf, sizeof(buf), "%s ISGN", what);
    compareSig(buf, fi, nfi, ti, nti);
    sprintf_s(buf, sizeof(buf), "%s OSGN", what);
    compareSig(buf, fo, nfo, to, nto);
    sprintf_s(buf, sizeof(buf), "%s PCSG", what);
    compareSig(buf, fp, nfp, tp, ntp);

    HeapFree(GetProcessHeap(), 0, built);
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

static void testHashes(void)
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
        if (!compileHlsl(cases[i].src, cases[i].entry, cases[i].target, &b)) {
            CHECK(0, "compile %s", cases[i].target);
            continue;
        }
        checkFxcHash(&b);
        free(b.p);
    }
}

static void testRebuilds(void)
{
    static const struct {
        const char *what, *src, *target;
        int zeroIn, zeroOut;
        UINT stride;
        UINT outFcc, codeFcc;
    } cases[] = {
        { "ps40",       HLSL_PS_BASIC,         "ps_4_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHDR },
        { "ps50",       HLSL_PS_BASIC,         "ps_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "sparseMRT",  HLSL_PS_SPARSE_MRT,    "ps_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "reordMRT",   HLSL_PS_REORDERED_MRT, "ps_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "depthGEicb", HLSL_PS_DEPTHGE_ICB,   "ps_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "coverage",   HLSL_PS_COVERAGE,      "ps_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "intTarget",  HLSL_PS_INT_TARGET,    "ps_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "vsClip",     HLSL_VS_CLIP,          "vs_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "gs40",       HLSL_GS_BASIC,         "gs_4_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHDR },
        { "gs50",       HLSL_GS_BASIC,         "gs_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsMulti",    HLSL_GS_MULTISTREAM,   "gs_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        /* Pre-11.1 12-byte entries carry no stream byte; the declarations
         * must attribute every element to its stream. */
        { "gsMulti12",  HLSL_GS_MULTISTREAM,   "gs_5_0", 0, 0, 12,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsPrim",     HLSL_GS_PRIMID,        "gs_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsInst",     HLSL_GS_INSTANCED,     "gs_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        /* Signature-less create (stream-output GS shape): everything must be
         * recovered from the declarations. */
        { "gs40zero",   HLSL_GS_BASIC,         "gs_4_0", 1, 1, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHDR },
        { "gs50zero",   HLSL_GS_BASIC,         "gs_5_0", 1, 1, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsMultiZero", HLSL_GS_MULTISTREAM,  "gs_5_0", 1, 1, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsPrimZero", HLSL_GS_PRIMID,        "gs_5_0", 1, 1, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "gsInstZero", HLSL_GS_INSTANCED,     "gs_5_0", 1, 1, 20,
          DXBC_BLOB_TYPE_OSG5, DXBC_BLOB_TYPE_SHEX },
        { "hsQuad",     HLSL_HS_QUAD,          "hs_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
        { "dsQuad",     HLSL_DS_QUAD,          "ds_5_0", 0, 0, 20,
          DXBC_BLOB_TYPE_OSGN, DXBC_BLOB_TYPE_SHEX },
    };
    for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); ++i) {
        Blob b;
        if (!compileHlsl(cases[i].src, "main", cases[i].target, &b)) {
            CHECK(0, "compile %s", cases[i].what);
            continue;
        }
        compareVsFxc(cases[i].what, &b, cases[i].zeroIn, cases[i].zeroOut,
                     cases[i].stride, cases[i].outFcc, cases[i].codeFcc);
        free(b.p);
    }
}

/* min-precision DDI entries -> ISG1/OSG1 emission, and the reconciler
 * against both ISGN and ISG1 forms. */
static void testMinPrecAndReconcile(void)
{
    Blob b;
    if (!compileHlsl(HLSL_VS_BASIC, "main", "vs_5_0", &b)) {
        CHECK(0, "compile vs for reconcile");
        return;
    }

    static const UINT inTags[]  = { DXBC_BLOB_TYPE_ISG1, DXBC_BLOB_TYPE_ISGN };

    for (int fPrec = 0; fPrec <= 1; ++fPrec) {
        UINT cbCode = 0;
        const UINT *tokens =
            (const UINT *)findChunk(b.p, DXBC_BLOB_TYPE_SHEX, &cbCode);
        SigElem si[128], so[128];
        UINT ni, no;
        parseSig(b.p, inTags, 2, si, &ni, 128);
        static const UINT outTags[] = { DXBC_BLOB_TYPE_OSGN };
        parseSig(b.p, outTags, 1, so, &no, 128);
        DdiEntry di[128], dout[128];
        sigToDdi(si, ni, di);
        sigToDdi(so, no, dout);
        if (fPrec)
            for (UINT i = 0; i < ni; ++i)
                if (di[i].sysval == 0)
                    di[i].minPrec = 1;  /* FLOAT_16 */

        SIZE_T cb = 0;
        void *built = tritonBuildDxbc(tritonWaDxbcEdits(&g_wa), tokens, cbCode, di, ni, dout, no,
                                      NULL, 0, 20, &cb);
        CHECK(built != NULL, "build (prec=%d)", fPrec);
        if (!built) continue;
        validateContainer(built, cb);
        CHECK(findChunk(built, fPrec ? DXBC_BLOB_TYPE_ISG1 : DXBC_BLOB_TYPE_ISGN,
                        NULL) != NULL, "input chunk variant (prec=%d)", fPrec);

        /* Reconcile every ATTRIB register to sint and verify. */
        unsigned char compReg[32];
        memset(compReg, 0, sizeof(compReg));
        SigElem ti[128];
        UINT nti;
        parseSig(built, inTags, 2, ti, &nti, 128);
        UINT nGeneric = 0;
        for (UINT i = 0; i < nti; ++i)
            if (ti[i].sysval == 0 && ti[i].reg < 32) {
                compReg[ti[i].reg] = 2;
                ++nGeneric;
            }
        CHECK(nGeneric > 0, "vs has generic inputs (prec=%d)", fPrec);

        SIZE_T cbRec = 0;
        void *rec = tritonReconcileVsInputSig(built, cb, compReg, &cbRec);
        CHECK(rec != NULL, "reconcile produced a copy (prec=%d)", fPrec);
        if (rec) {
            CHECK(cbRec == cb, "reconcile size (prec=%d)", fPrec);
            validateContainer(rec, cbRec);
            SigElem ri[128];
            UINT nri;
            parseSig(rec, inTags, 2, ri, &nri, 128);
            for (UINT i = 0; i < nri; ++i)
                if (ri[i].sysval == 0 && ri[i].reg < 32)
                    CHECK(ri[i].compType == 2,
                          "reconciled compType reg %u (prec=%d)",
                          ri[i].reg, fPrec);
            HeapFree(GetProcessHeap(), 0, rec);
        }
        HeapFree(GetProcessHeap(), 0, built);
    }
    free(b.p);
}

/* The scalar-input widen workaround (flag-gated). */
static void testWidenFlag(void)
{
    static const char *src =
        "float4 main(float s : PSIZE, uint vid : SV_VertexID)"
        "    : SV_Position { return float4(s, (float)vid, 0, 1); }";
    Blob b;
    if (!compileHlsl(src, "main", "vs_5_0", &b)) {
        CHECK(0, "compile widen vs");
        return;
    }
    UINT cbCode = 0;
    const UINT *tokens =
        (const UINT *)findChunk(b.p, DXBC_BLOB_TYPE_SHEX, &cbCode);
    static const UINT inTags[]  = { DXBC_BLOB_TYPE_ISGN };
    static const UINT outTags[] = { DXBC_BLOB_TYPE_OSGN };
    SigElem si[16], so[16];
    UINT ni, no;
    parseSig(b.p, inTags, 1, si, &ni, 16);
    parseSig(b.p, outTags, 1, so, &no, 16);
    DdiEntry di[16], dout[16];
    sigToDdi(si, ni, di);
    sigToDdi(so, no, dout);

    for (int fWiden = 0; fWiden <= 1; ++fWiden) {
        g_wa.flags = fWiden ? TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK : 0;
        SIZE_T cb = 0;
        void *built = tritonBuildDxbc(tritonWaDxbcEdits(&g_wa), tokens, cbCode, di, ni, dout, no,
                                      NULL, 0, 20, &cb);
        CHECK(built != NULL, "build widen=%d", fWiden);
        if (!built) continue;
        validateContainer(built, cb);
        SigElem ti[16];
        UINT nti;
        parseSig(built, inTags, 1, ti, &nti, 16);
        UINT nScalar = 0, nVid = 0;
        for (UINT i = 0; i < nti; ++i) {
            if (ti[i].sysval == 0) {
                ++nScalar;
                CHECK(ti[i].mask == (fWiden ? 0x3u : 0x1u),
                      "scalar input mask %x widen=%d", ti[i].mask, fWiden);
            }
            if (ti[i].sysval == 6) {  /* SV_VertexID must never widen */
                ++nVid;
                CHECK(ti[i].mask == 0x1u, "vertexid mask %x", ti[i].mask);
            }
        }
        CHECK(nScalar == 1 && nVid == 1,
              "widen shader shape (%u scalar, %u vid)", nScalar, nVid);
        HeapFree(GetProcessHeap(), 0, built);
    }
    g_wa.flags = 0;
    free(b.p);
}

/* The signatures completed from the declarations, whatever the host asks
 * for: the DDI hands the output signature of this shader with none of its
 * entries, as the runtime does for a stream-output geometry shader. */
static void testSignatureCompleteness(void)
{
    static const char *src =
        "struct O { float4 p : SV_Position; float2 t : TEXCOORD0; };"
        "O main(float4 p : POSITION) { O o; o.p = p; o.t = p.xy; return o; }";
    Blob b;
    if (!compileHlsl(src, "main", "vs_5_0", &b)) {
        CHECK(0, "compile completeness vs");
        return;
    }
    UINT cbCode = 0;
    const UINT *tokens =
        (const UINT *)findChunk(b.p, DXBC_BLOB_TYPE_SHEX, &cbCode);
    static const UINT inTags[]  = { DXBC_BLOB_TYPE_ISGN };
    static const UINT outTags[] = { DXBC_BLOB_TYPE_OSGN };
    SigElem si[16];
    UINT ni;
    parseSig(b.p, inTags, 1, si, &ni, 16);
    DdiEntry di[16];
    sigToDdi(si, ni, di);

    SIZE_T cb = 0;
    void *built = tritonBuildDxbc(tritonWaDxbcEdits(&g_wa), tokens, cbCode, di, ni, NULL, 0,
                                  NULL, 0, 20, &cb);
    CHECK(built != NULL, "build with no output entries");
    if (built) {
        validateContainer(built, cb);
        SigElem to[16];
        UINT nto = 0;
        parseSig(built, outTags, 1, to, &nto, 16);
        CHECK(nto == 2u, "output elements %u", nto);
        HeapFree(GetProcessHeap(), 0, built);
    }
    free(b.p);
}

/* An application's container which comes without a digest is given one,
 * whatever the workaround flags say: D3D12 is offered only on a back end
 * which takes DXIL, in a signed container. */
static void testContainerDigest(void)
{
    Blob b;
    if (!compileHlsl(HLSL_PS_BASIC, "main", "ps_5_0", &b)) {
        CHECK(0, "compile digest ps");
        return;
    }
    BYTE digest[16];
    memcpy(digest, (const BYTE *)b.p + 4, sizeof(digest));
    memset((BYTE *)b.p + 4, 0, sizeof(digest));

    static const uint32_t cases[] = { 0, 0xffffffffu };
    for (UINT i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct triton_wa_config cfg;
        triton_wa_init(&cfg, cases[i]);
        D3D12DDIARG_CREATE_SHADER_0010 args;
        memset(&args, 0, sizeof(args));
        args.pShaderCode = (const UINT *)b.p;
        TRITON12_SHADER s;
        D3D12DDI_HSHADER h;
        h.pDrvPrivate = &s;
        t12CreateShaderCommon(&cfg, &args, h, "test", 0);
        CHECK(s.pDxbc != NULL && s.cbDxbc == b.cb, "container %u kept", i);
        if (!s.pDxbc)
            continue;
        CHECK(!memcmp((const BYTE *)s.pDxbc + 4, digest, sizeof(digest)),
              "container %u: digest given", i);
        HeapFree(GetProcessHeap(), 0, s.pDxbc);
    }
    free(b.p);
}

/* Operand census of a container's code chunk over the instructions the
 * coverage rewriter walks: vCoverage reads, one-component 32-bit immediates
 * equal to `value`, and four-component 64-bit immediates. */
/* The tokens an operand takes, its index operands with it; 0 when it runs
 * past `end`. */
static UINT operandLen(const UINT *op, const UINT *end)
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
            const UINT n = operandLen(p, end);
            if (!n) return 0;
            p += n;
        }
    }
    return p <= end ? (UINT)(p - op) : 0;
}

/* Declarations and the custom data block, whose tokens are not operands. */
static BOOL opcodeIsDecl(UINT opcode)
{
    return opcode == SM4_OPCODE_CUSTOMDATA ||
           (opcode >= 88 && opcode <= 106) ||   /* dcl_resource .. dcl_global_flags */
           (opcode >= 143 && opcode <= 162) ||  /* dcl_stream .. dcl_resource_structured */
           opcode == 206;                       /* dcl_gs_instance_count */
}

static void countOperands(const void *dxbc, UINT value,
                          UINT *pCov, UINT *pImm, UINT *pImm64)
{
    *pCov = *pImm = *pImm64 = 0;
    UINT cb = 0;
    const UINT *tok = (const UINT *)findChunk(dxbc, DXBC_BLOB_TYPE_SHEX, &cb);
    CHECK(tok && cb >= 8, "code chunk");
    if (!tok || cb < 8) return;
    const UINT *end = tok + tok[1], *ins = tok + 2;
    CHECK(tok[1] * 4 <= cb, "program length");
    while (ins < end) {
        const UINT opcode = ins[0] & 0x7ffu;
        const UINT cTok = opcode == SM4_OPCODE_CUSTOMDATA ? ins[1] : (ins[0] >> 24) & 0x7fu;
        CHECK(cTok != 0 && cTok <= (UINT)(end - ins), "instruction length (opcode 0x%x)", opcode);
        if (!cTok || cTok > (UINT)(end - ins)) return;
        if (!opcodeIsDecl(opcode)) {
            UINT k = 1;
            for (UINT ext = ins[0]; (ext & 0x80000000u) && k < cTok;)   /* extended opcode tokens */
                ext = ins[k++];
            while (k < cTok) {
                const UINT len = operandLen(ins + k, ins + cTok);
                CHECK(len != 0, "operand length (opcode 0x%x)", opcode);
                if (!len) break;
                const UINT type = (ins[k] >> 12) & 0xffu;
                if (type == SM5_OPTYPE_INPUT_COVERAGE_MASK)
                    ++*pCov;
                else if (type == SM4_OPTYPE_IMMEDIATE32 && (ins[k] & 3u) == 1u &&
                         ins[k + len - 1] == value)
                    ++*pImm;
                else if (type == SM4_OPTYPE_IMMEDIATE64 && (ins[k] & 3u) == 2u)
                    ++*pImm64;
                k += len;
            }
        }
        ins += cTok;
    }
    CHECK(ins == end, "walked the whole program");
}

typedef HRESULT (WINAPI *PFN_D3DDisassemble)(const void*, SIZE_T, UINT,
                                              const char*, void**);
static PFN_D3DDisassemble s_D3DDisassemble;

/* Occurrences of `needle` in the fxc disassembly of a container, or -1 when
 * the disassembler rejects it. */
static int disasmCount(const void *dxbc, SIZE_T cb, const char *needle)
{
    typedef struct { void **vtbl; } Obj;
    void *blob = NULL;
    if (FAILED(s_D3DDisassemble(dxbc, cb, 0, NULL, &blob)) || !blob)
        return -1;
    Obj *b = (Obj *)blob;
    const char *text = (const char *)((void *(*)(void*))b->vtbl[3])(blob);
    int n = 0;
    for (const char *s = strstr(text, needle); s; s = strstr(s + 1, needle))
        ++n;
    ((ULONG (*)(void*))b->vtbl[2])(blob);
    return n;
}

/* The registry: a workaround follows its key and nothing else. */
static void testRegistry(void)
{
    static const struct { enum triton_wa_id id; uint32_t flag; } byFlag[] = {
        { TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK, TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK },
        { TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT, TRITON_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT },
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
    /* Every workaround is keyed on a flag of its own, and the flags have
     * no gap: host and guest change together, so none is kept free. */
    uint32_t all = 0;
    for (UINT i = 0; i < sizeof(byFlag) / sizeof(byFlag[0]); i++)
        all |= byFlag[i].flag;
    CHECK(sizeof(byFlag) / sizeof(byFlag[0]) == TRITON_WA_ID_COUNT,
          "%u workarounds, %u keyed here",
          (unsigned)TRITON_WA_ID_COUNT, (unsigned)(sizeof(byFlag) / sizeof(byFlag[0])));
    CHECK(all == (1u << TRITON_WA_ID_COUNT) - 1u, "workaround flags 0x%x", all);
    struct triton_wa_config cfg;
    for (UINT i = 0; i < sizeof(byFlag) / sizeof(byFlag[0]); i++) {
        triton_wa_init(&cfg, byFlag[i].flag);
        for (UINT j = 0; j < sizeof(byFlag) / sizeof(byFlag[0]); j++)
            CHECK(triton_wa_enabled(&cfg, byFlag[j].id) == (i == j),
                  "%s with the flag of %s", triton_wa_name(byFlag[j].id),
                  triton_wa_name(byFlag[i].id));
    }
}

/* The vCoverage substitution for target-independent rasterization. */
static void testInputCoverage(void)
{
    Blob in, out;
    if (!compileHlsl(HLSL_PS_COVERAGE_IN, "main", "ps_5_0", &in)) {
        CHECK(0, "compile coverage-input ps");
        return;
    }
    if (!compileHlsl(HLSL_PS_COVERAGE, "main", "ps_5_0", &out)) {
        CHECK(0, "compile coverage-output ps");
        free(in.p);
        return;
    }
    UINT cbIn = 0, cbOut = 0;
    const UINT *tokIn  = (const UINT *)findChunk(in.p,  DXBC_BLOB_TYPE_SHEX, &cbIn);
    const UINT *tokOut = (const UINT *)findChunk(out.p, DXBC_BLOB_TYPE_SHEX, &cbOut);
    CHECK(tokIn && tritonDxbcReadsInputCoverage(tokIn, cbIn),
          "SV_Coverage input declared");
    CHECK(tokOut && !tritonDxbcReadsInputCoverage(tokOut, cbOut),
          "SV_Coverage output is not a read");

    const UINT sentinel = 0x5A5A5A5Au;
    SIZE_T cb = 0;
    void *built = rebuild(&in, &cb, 0, 0, 20);
    if (built) {
        UINT cov, imm, imm64;
        countOperands(built, sentinel, &cov, &imm, &imm64);
        CHECK(cov >= 1, "vCoverage reads in the source (%u)", cov);
        CHECK(imm == 0, "no sentinel immediates in the source (%u)", imm);
        CHECK(imm64 >= 1, "double immediates in the source (%u)", imm64);

        SIZE_T cbFix = 0;
        void *fixed = tritonDxbcFixInputCoverage(built, cb, sentinel, &cbFix);
        CHECK(fixed != NULL, "fixed-coverage copy");
        if (fixed) {
            validateContainer(fixed, cbFix);
            CHECK(cbFix == cb + cov * sizeof(UINT),
                  "copy grew by one DWORD per read (%zu vs %zu)", cbFix, cb);
            UINT cov2, imm2, imm64b;
            countOperands(fixed, sentinel, &cov2, &imm2, &imm64b);
            CHECK(cov2 == 0, "no vCoverage read left (%u)", cov2);
            CHECK(imm2 == cov, "one immediate per read (%u vs %u)", imm2, cov);
            CHECK(imm64b == imm64, "double immediates kept (%u vs %u)",
                  imm64b, imm64);
            CHECK(s_D3DDisassemble != NULL, "D3DDisassemble available");
            if (s_D3DDisassemble) {
                CHECK(disasmCount(built, cb, "vCoverage") == 1 + (int)cov,
                      "fxc disassembly of the source");
                CHECK(disasmCount(fixed, cbFix, "vCoverage") == 1,
                      "fxc disassembles the copy with only the declaration");
            }
            SIZE_T cbAgain = 0;
            CHECK(tritonDxbcFixInputCoverage(fixed, cbFix, 0xFu, &cbAgain) == NULL,
                  "nothing left to replace in the copy");
            HeapFree(GetProcessHeap(), 0, fixed);
        }
        HeapFree(GetProcessHeap(), 0, built);
    }

    SIZE_T cbOutBuilt = 0;
    void *builtOut = rebuild(&out, &cbOutBuilt, 0, 0, 20);
    if (builtOut) {
        SIZE_T cbNone = 0;
        CHECK(tritonDxbcFixInputCoverage(builtOut, cbOutBuilt, 0xFu, &cbNone) == NULL,
              "SV_Coverage output: no copy");
        HeapFree(GetProcessHeap(), 0, builtOut);
    }
    free(in.p);
    free(out.p);
}

/* Under a forced sample count with single-sample targets, on a host which
 * asks for the coverage patch, a D3D12 pipeline's sample mask is all samples
 * or none: the host draws at one. */
static void testPso12SampleMask(void)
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
    HMODULE hCompiler = LoadLibraryA("d3dcompiler_47.dll");
    if (!hCompiler) {
        printf("d3dcompiler_47.dll not found\n");
        return 2;
    }
    s_D3DCompile = (PFN_D3DCompile)GetProcAddress(hCompiler, "D3DCompile");
    if (!s_D3DCompile) {
        printf("D3DCompile not found\n");
        return 2;
    }
    s_D3DDisassemble = (PFN_D3DDisassemble)GetProcAddress(hCompiler, "D3DDisassemble");

    testHashes();
    testRebuilds();
    testMinPrecAndReconcile();
    testWidenFlag();
    testInputCoverage();
    testPso12SampleMask();
    testRegistry();
    testSignatureCompleteness();
    testContainerDigest();

    printf("%d checks, %d failures\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
