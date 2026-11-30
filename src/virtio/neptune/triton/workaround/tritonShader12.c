/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 shaders as the host takes them.  The DDI hands a shader's tokens or
 * its DXIL with the signatures beside them, and stream output by register;
 * the host wants a container with its signature parts and stream output by
 * semantic, and a vertex shader whose inputs are typed as the vertex buffers
 * are.
 */

#include "tritonCore12.h"
#include "tritonWa12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"
#include "tritonDxbc.h"
#include "tritonDxil.h"
#include "tritonNeptune.h"

VOID
t12CreateShaderCommon(const struct triton_wa_config *cfg,
                      const D3D12DDIARG_CREATE_SHADER_0010 *pArgs,
                      D3D12DDI_HSHADER hShader, const char *tag,
                      int tessellation)
{
    PTRITON12_SHADER s = (PTRITON12_SHADER)hShader.pDrvPrivate;
    if (!s)
        return;
    memset(s, 0, sizeof(*s));
    if (!pArgs || !pArgs->pShaderCode)
        return;

    const UINT *tok = pArgs->pShaderCode;
    TR_LOG_HOT("12.CreateShader(%s): tok0=0x%08x tok1=0x%08x tok2=0x%08x "
           "tok3=0x%08x", tag, tok[0], tok[1], tok[2], tok[3]);

    const SIZE_T cbContainer = tritonDxbcContainerSizeFromHeader(tok);
    if (cbContainer) {
        /* Full container -- what the runtime hands a DXIL-consumer driver
         * for a DXIL app (a DXIL container reuses the DXBC magic).  Its
         * length is the one its header states.  Forward verbatim: the host
         * (Metal Shader Converter) takes DXIL natively, and D3DMetal
         * detects DXBC-vs-DXIL from the container itself. */
        UINT cb = (UINT)cbContainer;
        if (cb < 32 || cb > (128u << 20)) {
            TR_LOG("12.CreateShader(%s): container size %u INSANE", tag, cb);
            return;
        }
        void *copy = HeapAlloc(GetProcessHeap(), 0, cb);
        if (!copy)
            return;
        memcpy(copy, tok, cb);
        /* An app's container may come without a digest (DXIL built without
         * dxil.dll, experimental shader models): sign the copy, as the
         * host's cache key would be the same for every such program.  The
         * host takes DXIL in a signed container only, and every host D3D12
         * is offered on takes DXIL (triton12GetSupportedVersions): this is
         * no workaround, and no flag or capability decides it. */
        static const BYTE zero[16];
        if (!memcmp((const BYTE *)copy + 4, zero, sizeof(zero)))
            tritonDxbcSign(copy, cb);
        s->pDxbc = copy;
        s->cbDxbc = cb;
        s->IsDxil = tritonDxbcFindPart(copy, cb, FOURCC_DXIL,
                                       NULL) != NULL;
        TR_LOG_HOT("12.CreateShader(%s): container %u bytes verbatim (dxil=%d)",
               tag, cb, (int)s->IsDxil);
        return;
    }
    if (tok[2] == FOURCC_DXIL /* DxilProgramHeader */) {
        /* Bare DXIL program part -- what the runtime hands a DXIL-consumer
         * driver (sliced from the app's container for DXIL apps, fresh
         * dxilconv ConvertInDriver output for DXBC apps).  Wrap it in a
         * minimal container: header + lone DXIL part.
         * The host compiles and executes a wrapped part correctly --
         * signatures come from the module's own metadata -- while a bare
         * part crashes it, so the wrap is mandatory. */
        SIZE_T cbPart = tritonDxbcTokenBytes(tok);
        if (cbPart < 16 || cbPart > (128u << 20)) {
            TR_LOG("12.CreateShader(%s): DXIL part size %zu INSANE", tag,
                   (size_t)cbPart);
            return;
        }
        const TritonDxbcPart part = { FOURCC_DXIL, tok, cbPart };
        SIZE_T cb = 0;
        void *c = tritonBuildDxbcFromParts(&part, 1, &cb);
        if (!c)
            return;
        s->pDxbc = c;
        s->cbDxbc = cb;
        s->IsDxil = TRUE;
        TR_LOG_HOT("12.CreateShader(%s): wrapped bare DXIL part (%zu) into "
               "%zu-byte container", tag, (size_t)cbPart, (size_t)cb);
        return;
    }

    SIZE_T cbTok = tritonDxbcTokenBytes(tok);

    const void *pIn = NULL, *pOut = NULL, *pPatch = NULL;
    UINT nIn = 0, nOut = 0, nPatch = 0;
    if (!tessellation && pArgs->IOSignatures.Standard) {
        pIn  = pArgs->IOSignatures.Standard->pInputSignature;
        nIn  = pArgs->IOSignatures.Standard->NumInputSignatureEntries;
        pOut = pArgs->IOSignatures.Standard->pOutputSignature;
        nOut = pArgs->IOSignatures.Standard->NumOutputSignatureEntries;
    } else if (tessellation && pArgs->IOSignatures.Tessellation) {
        /* Hull/domain: the runtime hands the three-part tessellation
         * signature set.  Omitting it synthesized HS/DS containers with
         * no ISGN/OSGN/PCSG, and the host rejected every tessellation
         * PSO with E_INVALIDARG. */
        pIn    = pArgs->IOSignatures.Tessellation->pInputSignature;
        nIn    = pArgs->IOSignatures.Tessellation->NumInputSignatureEntries;
        pOut   = pArgs->IOSignatures.Tessellation->pOutputSignature;
        nOut   = pArgs->IOSignatures.Tessellation->NumOutputSignatureEntries;
        pPatch = pArgs->IOSignatures.Tessellation->pPatchConstantSignature;
        nPatch = pArgs->IOSignatures.Tessellation->NumPatchConstantSignatureEntries;
    }

    s->pDxbc = tritonBuildDxbc(cfg, tok, cbTok, pIn, nIn, pOut, nOut,
                               pPatch, nPatch,
                               sizeof(D3D12DDIARG_SIGNATURE_ENTRY_0012),
                               &s->cbDxbc);
    if (!s->pDxbc)
        TR_LOG("12.CreateShader(%s): container build FAILED tokens=%zu",
               tag, (size_t)cbTok);
}

/* A wrapped bare DXIL part carries its signatures only in the module
 * metadata.  The host binds input-layout elements to vertex inputs through
 * the container's ISGN/ISG1 part and silently drops every element it cannot
 * find there, so add an ISGN part built from the metadata: one entry per
 * register row, Register = StartRow (the attribute location of the DXIL
 * input). */
static void
t12AddDxilInputSigPart(PTRITON12_SHADER s)
{
    if (tritonDxbcFindPart(s->pDxbc, s->cbDxbc, 0x4E475349u /* 'ISGN' */, NULL) ||
        tritonDxbcFindPart(s->pDxbc, s->cbDxbc, 0x31475349u /* 'ISG1' */, NULL))
        return;
    SIZE_T cbProgram = 0;
    const unsigned char *program = (const unsigned char *)
        tritonDxbcFindPart(s->pDxbc, s->cbDxbc, FOURCC_DXIL,
                           &cbProgram);
    if (!program)
        return;

    const char *names[32];
    UINT semIdx[32], regs[32], n = 0;
    const TritonDxilInputSig *sig = s->pDxilInputs;
    for (UINT i = 0; i < sig->Count; i++) {
        const TritonDxilInput *e = &sig->Elems[i];
        /* Generated inputs (SV_VertexID, SV_InstanceID) carry a system
         * semantic kind; a VS input named SV_Position is kind 0 and fetched
         * like any other attribute. */
        if (e->StartRow < 0 || e->SemanticKind != 0)
            continue;
        for (UINT r = 0; r < e->Rows && n < 32; r++, n++) {
            names[n] = e->Name;
            semIdx[n] = e->SemanticIndex[r];
            regs[n] = (UINT)e->StartRow + r;
        }
    }
    if (!n)
        return;

    SIZE_T cbSig = 0;
    unsigned char *sigDxbc = (unsigned char *)
        tritonBuildInputSigDxbc(names, semIdx, regs, n, &cbSig);
    if (!sigDxbc)
        return;
    /* The lone part of that container, then the program */
    SIZE_T cbSigPart = 0;
    const void *sigPart = tritonDxbcFindPart(sigDxbc, cbSig,
                                             0x4E475349u /* 'ISGN' */,
                                             &cbSigPart);
    const TritonDxbcPart parts[2] = {
        { 0x4E475349u /* 'ISGN' */, sigPart, cbSigPart },
        { FOURCC_DXIL, program, cbProgram },
    };
    SIZE_T cb = 0;
    void *c = tritonBuildDxbcFromParts(parts, 2, &cb);
    HeapFree(GetProcessHeap(), 0, sigDxbc);
    if (!c)
        return;
    HeapFree(GetProcessHeap(), 0, s->pDxbc);
    s->pDxbc = c;
    s->cbDxbc = cb;
}

VOID APIENTRY
t12CreateVertexShader(D3D12DDI_HDEVICE hDevice,
                      const D3D12DDIARG_CREATE_SHADER_0010 *pArgs,
                      D3D12DDI_HSHADER hShader)
{
    t12CreateShaderCommon(&triton12Core(hDevice)->Wa, pArgs, hShader, "vs", 0);
    PTRITON12_SHADER s = (PTRITON12_SHADER)hShader.pDrvPrivate;
    if (!s || !s->IsDxil)
        return;
    /* The input-layout semantic names live only in the DXIL metadata; the
     * DDI hands registers.  Read them once for every PSO built on it. */
    SIZE_T cbProgram = 0;
    const void *program = tritonDxbcFindPart(s->pDxbc, s->cbDxbc, FOURCC_DXIL,
                           &cbProgram);
    s->pDxilInputs = program ? tritonDxilReadInputSig(program, cbProgram) : NULL;
    if (!s->pDxilInputs)
        TR_LOG("12.CreateShader(vs): DXIL input signature unreadable "
               "(container %zu bytes)", (size_t)s->cbDxbc);
    else
        t12AddDxilInputSigPart(s);
}

VOID APIENTRY
t12DestroyShader(D3D12DDI_HDEVICE hDevice, D3D12DDI_HSHADER hShader)
{
    PTRITON12_SHADER s = (PTRITON12_SHADER)hShader.pDrvPrivate;
    (void)hDevice;
    if (s && s->pDxbc) {
        HeapFree(GetProcessHeap(), 0, s->pDxbc);
        s->pDxbc = NULL;
        s->cbDxbc = 0;
    }
    if (s) {
        tritonDxilFreeInputSig(s->pDxilInputs);
        s->pDxilInputs = NULL;
        if (s->pSoDecl)
            HeapFree(GetProcessHeap(), 0, s->pSoDecl);
        s->pSoDecl = NULL;
    }
}

/* The output signature of the stage stream output reads: a DXBC container,
 * or a full DXIL one, carries it as an OSG1/OSG5/OSGN part; a wrapped DXIL
 * program only in its metadata. */
static UINT
t12OutputSig(const TRITON12_SHADER *s, TritonDxbcSig *out, UINT max)
{
    UINT n = tritonDxbcParseSig(s->pDxbc, s->cbDxbc, FALSE, out, max);
    if (n || !s->IsDxil)
        return n;
    SIZE_T cbProgram = 0;
    const void *program = tritonDxbcFindPart(s->pDxbc, s->cbDxbc, FOURCC_DXIL,
                           &cbProgram);
    TritonDxilInputSig *sig = program ? tritonDxilReadOutputSig(program, cbProgram) : NULL;
    for (UINT i = 0; sig && i < sig->Count; i++) {
        const TritonDxilInput *e = &sig->Elems[i];
        if (e->StartRow < 0)
            continue; /* not in a register: nothing stream output can name */
        for (UINT k = 0; k < e->Rows && n < max; k++) {
            TritonDxbcSig *o = &out[n++];
            o->Stream = e->Stream;
            o->Register = (UINT)e->StartRow + k;
            o->SemanticIndex = e->SemanticIndex[k];
            o->Mask = ((1u << e->Cols) - 1u) << e->StartCol;
            strncpy(o->Name, e->Name, sizeof(o->Name) - 1);
            o->Name[sizeof(o->Name) - 1] = '\0';
        }
    }
    tritonDxilFreeInputSig(sig);
    return n;
}

/* The API stream-output description for a geometry shader made with one,
 * against the output signature of `src`.  The names point into `sigs`.
 * FALSE when an entry names a register the signature lacks: the host's
 * stream output cannot take an entry without a name (D3DMetal dereferences
 * it, see tritonFillSoDecl), so no pipeline state is made from it. */
static BOOL
t12StreamOutputDesc(const struct triton_wa_config *cfg,
                    const TRITON12_SHADER *gs, const TRITON12_SHADER *src,
                    D3D12_SO_DECLARATION_ENTRY *entries, TritonDxbcSig *sigs,
                    UINT maxSigs, D3D12_STREAM_OUTPUT_DESC *out)
{
    const UINT cSigs = src && src->pDxbc ? t12OutputSig(src, sigs, maxSigs) : 0;
    for (UINT i = 0; i < gs->cSoDecl; i++) {
        const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *d = &gs->pSoDecl[i];
        BYTE start = 0, count = 0;
        const TritonDxbcSig *sig = tritonSoResolve(sigs, cSigs, d->Stream,
                                                   d->RegisterIndex,
                                                   d->RegisterMask, &start, &count);
        if (!sig) {
            TR_LOG("12.CreatePipelineState: stream-output entry %u (stream %u "
                   "reg %u mask 0x%x) has no output-signature element (%u parsed)",
                   i, d->Stream, d->RegisterIndex, d->RegisterMask, cSigs);
            if (triton_wa_enabled(cfg, TRITON_WA_ID_STREAM_OUTPUT_GAPS))
                return FALSE;
        }
        entries[i].Stream         = d->Stream;
        entries[i].SemanticName   = sig ? sig->Name : NULL;   /* a gap */
        entries[i].SemanticIndex  = sig ? sig->SemanticIndex : 0;
        entries[i].StartComponent = start;
        entries[i].ComponentCount = count;
        entries[i].OutputSlot     = (BYTE)d->OutputSlot;
    }
    out->pSODeclaration   = entries;
    out->NumEntries       = gs->cSoDecl;
    out->pBufferStrides   = gs->SoStrides;
    out->NumStrides       = gs->cSoStrides;
    out->RasterizedStream = gs->SoRasterizedStream;
    return TRUE;
}

/* The stream output description of a pipeline whose geometry shader was
 * made with one, its entries named from the output signature of `src`:
 * the geometry shader itself, or for one without bytecode (stream output
 * of the vertex or domain shader) the stage before it.  *ppFree is what
 * the description points into, the caller's to free once the pipeline is
 * created; S_OK with nothing set when the pipeline has no stream output.
 *
 * A host which refuses stream-output gaps (STREAM_OUTPUT_GAPS) gets no
 * stream output from a geometry shader without bytecode: a pipeline state
 * with stream output and no geometry shader draws wrong on D3DMetal, with
 * a declaration that resolves correctly (one entry, the shader's output
 * register 0, 16-byte stride, stream 0 rasterized). */
HRESULT
triton12_pso_stream_output(const struct triton_wa_config *cfg,
                           const TRITON12_SHADER *gs, const TRITON12_SHADER *src,
                           D3D12_STREAM_OUTPUT_DESC *pOut, void **ppFree)
{
    enum { SO_SIGS_MAX = 128 };
    *ppFree = NULL;
    if (!gs || !gs->HasSo || !gs->cSoDecl)
        return S_OK;
    if (!gs->pDxbc && triton_wa_enabled(cfg, TRITON_WA_ID_STREAM_OUTPUT_GAPS))
        return S_OK;
    /* The entries, which the description keeps a pointer to, and after
     * them the signature entries they are named from. */
    const SIZE_T cbEntries = gs->cSoDecl * sizeof(D3D12_SO_DECLARATION_ENTRY);
    void *mem = HeapAlloc(GetProcessHeap(), 0,
                          cbEntries + SO_SIGS_MAX * sizeof(TritonDxbcSig));
    if (!mem)
        return E_OUTOFMEMORY;
    D3D12_SO_DECLARATION_ENTRY *entries = (D3D12_SO_DECLARATION_ENTRY *)mem;
    TritonDxbcSig *sigs = (TritonDxbcSig *)((BYTE *)mem + cbEntries);
    if (!t12StreamOutputDesc(cfg, gs, src, entries, sigs, SO_SIGS_MAX, pOut)) {
        HeapFree(GetProcessHeap(), 0, mem);
        return E_INVALIDARG;
    }
    *ppFree = mem;
    return S_OK;
}

/* The vertex shader of a pipeline with its integer inputs typed from the
 * layout's vertex formats, for a host which asks for that (as the D3D11
 * input-layout path does).  Returns the bytecode *pVS now points to, the
 * caller's to free once the pipeline is created, or NULL when the shader
 * is used as it is. */
void *
triton12_wa_pso_vertex_shader(const struct triton_wa_config *cfg,
                              const TRITON12_SHADER *vs, const TRITON12_ELAYOUT *el,
                              D3D12_SHADER_BYTECODE *pVS)
{
    if (!el || !vs || !vs->pDxbc || vs->IsDxil ||
        !triton_wa_enabled(cfg, TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT))
        return NULL;
    unsigned char compReg[32] = { 0 };
    for (UINT i = 0; i < el->NumElements; i++)
        if (el->Elements[i].InputRegister < 32)
            compReg[el->Elements[i].InputRegister] =
                tritonDxbcFormatCompType((UINT)el->Elements[i].Format);
    SIZE_T cbRecon = 0;
    void *pRecon = tritonReconcileVsInputSig(vs->pDxbc, vs->cbDxbc, compReg, &cbRecon);
    if (pRecon) {
        pVS->pShaderBytecode = pRecon;
        pVS->BytecodeLength  = cbRecon;
    }
    return pRecon;
}
