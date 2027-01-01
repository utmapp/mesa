/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Read signature metadata directly from DXIL bitcode. DDI input layouts
 * identify registers, while D3D12 requires the corresponding semantic names
 * and indices. Skip function bodies.
 */

#include "triton_dxil.h"

#include <stdlib.h>
#include <string.h>

enum {
    BLOCK_BLOCKINFO = 0,
    BLOCK_MODULE    = 8,
    BLOCK_CONSTANTS = 11,
    BLOCK_METADATA  = 15,
};

/* The parent of the outermost blocks. */
#define BLOCK_TOP 0xFFFFFFFFu

enum {
    ABBREV_END_BLOCK      = 0,
    ABBREV_ENTER_SUBBLOCK = 1,
    ABBREV_DEFINE         = 2,
    ABBREV_UNABBREV       = 3,
};

enum { OP_LITERAL, OP_FIXED, OP_VBR, OP_ARRAY, OP_CHAR6, OP_BLOB };

enum {
    MODULE_CODE_GLOBALVAR = 7,
    MODULE_CODE_FUNCTION  = 8,
    MODULE_CODE_ALIAS     = 9,

    CST_CODE_SETTYPE      = 1,
    CST_CODE_NULL         = 2,
    CST_CODE_INTEGER      = 4,

    METADATA_STRING       = 1,
    METADATA_VALUE        = 2,
    METADATA_NODE         = 3,
    METADATA_NAME         = 4,
    METADATA_DISTINCT_NODE = 5,
    METADATA_LOCATION     = 7,
    METADATA_OLD_NODE     = 8,
    METADATA_OLD_FN_NODE  = 9,
    METADATA_NAMED_NODE   = 10,
    METADATA_GENERIC_DEBUG = 12,  /* 12..32: debug-info records */
    METADATA_LAST         = 32,
};

#define MAX_ABBREV_OPS  64
#define MAX_ABBREVS     4096
#define MAX_BLOCK_DEPTH 8
#define MAX_SIG_ROWS    32

typedef struct AbbrevOp { uint32_t kind; uint64_t val; } AbbrevOp;
typedef struct Abbrev   { uint32_t n; AbbrevOp op[MAX_ABBREV_OPS]; } Abbrev;

typedef struct Vec { void *p; size_t n, cap; } Vec;

static int vec_reserve(Vec *v, size_t esz, size_t want)
{
    if (want <= v->cap)
        return 1;
    size_t cap = v->cap ? v->cap : 16;
    while (cap < want) {
        if (cap > ((size_t)-1) / 2 / esz)
            return 0;
        cap *= 2;
    }
    void *p = realloc(v->p, cap * esz);
    if (!p)
        return 0;
    v->p = p;
    v->cap = cap;
    return 1;
}

static int vec_push(Vec *v, size_t esz, const void *e)
{
    if (!vec_reserve(v, esz, v->n + 1))
        return 0;
    memcpy((char *)v->p + v->n * esz, e, esz);
    v->n++;
    return 1;
}

typedef struct Value { uint8_t known; int64_t v; } Value;

enum { MD_OTHER, MD_STRING, MD_VALUE, MD_NODE };
typedef struct Md { uint8_t kind; size_t off, n; } Md;

typedef struct BlockInfo { uint32_t bid; Vec abbrevs; /* uint32_t */ } BlockInfo;

typedef struct Reader {
    const uint8_t *p;
    size_t nbits, pos;
    int err;

    Vec abbrev_pool;  /* Abbrev */
    Vec block_info;   /* BlockInfo */
    Vec ops;          /* uint64_t: operands of the record just read */

    Vec values;       /* Value */
    Vec mds;          /* Md */
    Vec md_ops;       /* uint64_t */
    char md_name[32];
    int md_name_is_entry_points;
    Vec entry_points;  /* uint64_t: !dx.entryPoints operands (metadata ids) */
    int have_entry_points;
} Reader;

/* ---------- bitstream ---------- */

static uint64_t read_bits(Reader *r, unsigned n)
{
    if (r->err || n > 64 || r->pos > r->nbits || n > r->nbits - r->pos) {
        r->err = 1;
        return 0;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++, r->pos++)
        v |= (uint64_t)((r->p[r->pos >> 3] >> (r->pos & 7)) & 1) << i;
    return v;
}

static uint64_t read_vbr(Reader *r, unsigned w)
{
    if (w < 2 || w > 32) {
        r->err = 1;
        return 0;
    }
    const uint64_t cont = 1ull << (w - 1);
    uint64_t v = 0;
    for (unsigned shift = 0; ; shift += w - 1) {
        const uint64_t chunk = read_bits(r, w);
        const uint64_t data = chunk & (cont - 1);
        if (r->err || shift >= 64 || (shift && (data >> (64 - shift)))) {
            r->err = 1;
            return 0;
        }
        v |= data << shift;
        if (!(chunk & cont))
            return v;
    }
}

static void align_to32(Reader *r)
{
    const size_t a = (r->pos + 31) & ~(size_t)31;
    if (a > r->nbits)
        r->err = 1;
    else
        r->pos = a;
}

static int64_t decode_signed(uint64_t v)
{
    if (!(v & 1))
        return (int64_t)(v >> 1);
    if (v != 1)
        return -(int64_t)(v >> 1);
    return INT64_MIN;
}

static const char char6[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";

/* ---------- abbreviations ---------- */

static Vec *block_info_abbrevs(Reader *r, uint32_t bid, int create)
{
    BlockInfo *bi = (BlockInfo *)r->block_info.p;
    for (size_t i = 0; i < r->block_info.n; i++)
        if (bi[i].bid == bid)
            return &bi[i].abbrevs;
    if (!create)
        return NULL;
    BlockInfo nb;
    memset(&nb, 0, sizeof(nb));
    nb.bid = bid;
    if (!vec_push(&r->block_info, sizeof(nb), &nb)) {
        r->err = 1;
        return NULL;
    }
    return &((BlockInfo *)r->block_info.p)[r->block_info.n - 1].abbrevs;
}

/* Read a DEFINE_ABBREV body into the pool and append its index to list. */
static void define_abbrev(Reader *r, Vec *list)
{
    Abbrev a;
    memset(&a, 0, sizeof(a));
    const uint64_t n = read_vbr(r, 5);
    if (r->err || n == 0 || n > MAX_ABBREV_OPS ||
        r->abbrev_pool.n >= MAX_ABBREVS) {
        r->err = 1;
        return;
    }
    for (uint32_t i = 0; i < n && !r->err; i++) {
        AbbrevOp *op = &a.op[a.n++];
        if (read_bits(r, 1)) {
            op->kind = OP_LITERAL;
            op->val = read_vbr(r, 8);
            continue;
        }
        const uint64_t enc = read_bits(r, 3);
        if (enc == 1 || enc == 2) {
            op->val = read_vbr(r, 5);
            /* A zero-width field reads nothing: LLVM turns it into a
             * literal 0. */
            if (op->val == 0)
                op->kind = OP_LITERAL;
            else if ((enc == 1 && op->val > 64) || (enc == 2 && op->val > 32))
                r->err = 1;
            else
                op->kind = enc == 1 ? OP_FIXED : OP_VBR;
        } else if (enc == 3) {
            op->kind = OP_ARRAY;
        } else if (enc == 4) {
            op->kind = OP_CHAR6;
        } else if (enc == 5) {
            op->kind = OP_BLOB;
        } else {
            r->err = 1;
        }
    }
    if (r->err)
        return;
    /* An array is followed by exactly one element operand that consumes
     * input; a blob ends the abbreviation. */
    for (uint32_t i = 0; i < a.n; i++) {
        if (a.op[i].kind == OP_ARRAY) {
            if (i + 2 != a.n ||
                (a.op[i + 1].kind != OP_FIXED && a.op[i + 1].kind != OP_VBR &&
                 a.op[i + 1].kind != OP_CHAR6)) {
                r->err = 1;
                return;
            }
            break;
        }
        if (a.op[i].kind == OP_BLOB && i + 1 != a.n) {
            r->err = 1;
            return;
        }
    }
    const uint32_t index = (uint32_t)r->abbrev_pool.n;
    if (!vec_push(&r->abbrev_pool, sizeof(a), &a) ||
        !vec_push(list, sizeof(index), &index))
        r->err = 1;
}

static uint64_t read_scalar(Reader *r, const AbbrevOp *op)
{
    switch (op->kind) {
    case OP_LITERAL: return op->val;
    case OP_FIXED:   return read_bits(r, (unsigned)op->val);
    case OP_VBR:     return read_vbr(r, (unsigned)op->val);
    case OP_CHAR6:   return (uint8_t)char6[read_bits(r, 6)];
    default:         r->err = 1; return 0;
    }
}

static void push_op(Reader *r, uint64_t v)
{
    if (!vec_push(&r->ops, sizeof(v), &v))
        r->err = 1;
}

/* Read one record into r->ops (code first). */
static void read_record(Reader *r, uint64_t abbrev_id, const Vec *local)
{
    r->ops.n = 0;
    if (abbrev_id == ABBREV_UNABBREV) {
        const uint64_t code = read_vbr(r, 6);
        const uint64_t n = read_vbr(r, 6);
        /* Each operand takes at least 6 bits. */
        if (r->err || n > (r->nbits - r->pos) / 6) {
            r->err = 1;
            return;
        }
        push_op(r, code);
        for (uint64_t i = 0; i < n && !r->err; i++)
            push_op(r, read_vbr(r, 6));
        return;
    }
    const uint64_t idx = abbrev_id - 4;
    if (idx >= local->n) {
        r->err = 1;
        return;
    }
    const Abbrev *a =
        &((const Abbrev *)r->abbrev_pool.p)[((const uint32_t *)local->p)[idx]];
    for (uint32_t i = 0; i < a->n && !r->err; i++) {
        const AbbrevOp *op = &a->op[i];
        if (op->kind == OP_ARRAY) {
            const AbbrevOp *elt = &a->op[i + 1];
            const unsigned min_bits = elt->kind == OP_CHAR6 ? 6
                                    : elt->kind == OP_FIXED ? (unsigned)elt->val
                                    : (unsigned)elt->val;
            const uint64_t n = read_vbr(r, 6);
            if (r->err || n > (r->nbits - r->pos) / min_bits) {
                r->err = 1;
                return;
            }
            for (uint64_t k = 0; k < n && !r->err; k++)
                push_op(r, read_scalar(r, elt));
            return;
        }
        if (op->kind == OP_BLOB) {
            const uint64_t n = read_vbr(r, 6);
            align_to32(r);
            if (r->err || n > (r->nbits - r->pos) / 8) {
                r->err = 1;
                return;
            }
            for (uint64_t k = 0; k < n && !r->err; k++)
                push_op(r, read_bits(r, 8));
            align_to32(r);
            return;
        }
        push_op(r, read_scalar(r, op));
    }
}

/* ---------- module contents ---------- */

static void push_value(Reader *r, int known, int64_t v)
{
    Value val = { (uint8_t)known, v };
    if (r->values.n >= r->nbits) {
        r->err = 1;
        return;
    }
    if (!vec_push(&r->values, sizeof(val), &val))
        r->err = 1;
}

static void on_module_record(Reader *r, uint64_t code)
{
    if (code == MODULE_CODE_GLOBALVAR || code == MODULE_CODE_FUNCTION ||
        code == MODULE_CODE_ALIAS)
        push_value(r, 0, 0);
}

static void on_constants_record(Reader *r, uint64_t code)
{
    const uint64_t *ops = (const uint64_t *)r->ops.p;
    if (code == CST_CODE_SETTYPE)
        return;
    if (code == CST_CODE_INTEGER && r->ops.n >= 2)
        push_value(r, 1, decode_signed(ops[1]));
    else if (code == CST_CODE_NULL)
        push_value(r, 1, 0);
    else
        push_value(r, 0, 0);
}

static void push_md(Reader *r, uint8_t kind)
{
    Md md;
    md.kind = kind;
    md.off = r->md_ops.n;
    md.n = r->ops.n - 1;
    /* An abbreviation of literal operands yields operands without reading
     * input; real metadata never stores more operands than it has bits. */
    if (r->md_ops.n + md.n > r->nbits || r->mds.n >= r->nbits) {
        r->err = 1;
        return;
    }
    if (!vec_reserve(&r->md_ops, sizeof(uint64_t), r->md_ops.n + md.n)) {
        r->err = 1;
        return;
    }
    if (md.n)
        memcpy((uint64_t *)r->md_ops.p + r->md_ops.n,
               (const uint64_t *)r->ops.p + 1, md.n * sizeof(uint64_t));
    r->md_ops.n += md.n;
    if (!vec_push(&r->mds, sizeof(md), &md))
        r->err = 1;
}

static void on_metadata_record(Reader *r, uint64_t code)
{
    const uint64_t *ops = (const uint64_t *)r->ops.p;
    const size_t nops = r->ops.n - 1;
    switch (code) {
    case METADATA_STRING:
        push_md(r, MD_STRING);
        break;
    case METADATA_VALUE:
        if (nops != 2)
            r->err = 1;
        else
            push_md(r, MD_VALUE);
        break;
    case METADATA_NODE:
    case METADATA_DISTINCT_NODE:
        push_md(r, MD_NODE);
        break;
    case METADATA_LOCATION:
    case METADATA_OLD_NODE:
    case METADATA_OLD_FN_NODE:
        push_md(r, MD_OTHER);
        break;
    case METADATA_NAME: {
        static const char entry_points[] = "dx.entryPoints";
        r->md_name_is_entry_points = nops == sizeof(entry_points) - 1;
        for (size_t i = 0; i < nops && r->md_name_is_entry_points; i++)
            r->md_name_is_entry_points = ops[1 + i] == (uint8_t)entry_points[i];
        break;
    }
    case METADATA_NAMED_NODE:
        if (r->md_name_is_entry_points && !r->have_entry_points) {
            if (!vec_reserve(&r->entry_points, sizeof(uint64_t), nops)) {
                r->err = 1;
                break;
            }
            if (nops)
                memcpy(r->entry_points.p, ops + 1, nops * sizeof(uint64_t));
            r->entry_points.n = nops;
            r->have_entry_points = 1;
        }
        r->md_name_is_entry_points = 0;
        break;
    default:
        /* Debug-info records each define a metadata id; KIND and the
         * attachment records do not.  Later LLVMs' records cannot appear in
         * DXIL, and guessing whether they define an id would misnumber
         * everything after them. */
        if (code >= METADATA_GENERIC_DEBUG && code <= METADATA_LAST)
            push_md(r, MD_OTHER);
        else if (code > METADATA_LAST)
            r->err = 1;
        break;
    }
}

/* ---------- blocks ---------- */

static void parse_block(Reader *r, uint32_t bid, unsigned width, size_t end,
                        int depth);

static void enter_subblock(Reader *r, uint32_t parent, size_t parent_end,
                           int depth)
{
    const uint64_t bid = read_vbr(r, 8);
    const uint64_t width = read_vbr(r, 4);
    align_to32(r);
    const uint64_t words = read_bits(r, 32);
    if (r->err || width == 0 || width > 32 || r->pos > parent_end ||
        words > (parent_end - r->pos) / 32) {
        r->err = 1;
        return;
    }
    const size_t end = r->pos + (size_t)words * 32;
    const int wanted =
        bid == BLOCK_BLOCKINFO ||
        (parent == BLOCK_TOP && bid == BLOCK_MODULE) ||
        (parent == BLOCK_MODULE &&
         (bid == BLOCK_CONSTANTS || bid == BLOCK_METADATA));
    if (wanted && depth < MAX_BLOCK_DEPTH)
        parse_block(r, (uint32_t)bid, (unsigned)width, end, depth + 1);
    if (!r->err && r->pos > end)
        r->err = 1;
    if (!r->err)
        r->pos = end;
}

static void parse_block(Reader *r, uint32_t bid, unsigned width, size_t end,
                        int depth)
{
    Vec local = { 0 };
    const Vec *inherited = block_info_abbrevs(r, bid, 0);
    if (inherited && inherited->n) {
        if (!vec_reserve(&local, sizeof(uint32_t), inherited->n))
            r->err = 1;
        else {
            memcpy(local.p, inherited->p, inherited->n * sizeof(uint32_t));
            local.n = inherited->n;
        }
    }
    int64_t cur_info_bid = -1;
    while (!r->err) {
        if (r->pos >= end) {
            r->err = 1;
            break;
        }
        const uint64_t id = read_bits(r, width);
        if (id == ABBREV_END_BLOCK) {
            align_to32(r);
            break;
        }
        if (id == ABBREV_ENTER_SUBBLOCK) {
            enter_subblock(r, bid, end, depth);
            continue;
        }
        if (id == ABBREV_DEFINE) {
            if (bid == BLOCK_BLOCKINFO) {
                Vec *target = cur_info_bid < 0
                    ? NULL : block_info_abbrevs(r, (uint32_t)cur_info_bid, 1);
                if (!target)
                    r->err = 1;
                else
                    define_abbrev(r, target);
            } else {
                define_abbrev(r, &local);
            }
            continue;
        }
        read_record(r, id, &local);
        if (r->err || !r->ops.n)
            break;
        const uint64_t code = ((const uint64_t *)r->ops.p)[0];
        switch (bid) {
        case BLOCK_BLOCKINFO:
            if (code == 1 /* SETBID */) {
                if (r->ops.n < 2 || ((const uint64_t *)r->ops.p)[1] > 0xFFFFFFFEu)
                    r->err = 1;
                else
                    cur_info_bid = (int64_t)((const uint64_t *)r->ops.p)[1];
            }
            break;
        case BLOCK_MODULE:    on_module_record(r, code); break;
        case BLOCK_CONSTANTS: on_constants_record(r, code); break;
        case BLOCK_METADATA:  on_metadata_record(r, code); break;
        default: break;
        }
    }
    free(local.p);
}

/* ---------- signature extraction ---------- */

/* Metadata id (0-based) -> entry, or NULL. */
static const Md *md_at(const Reader *r, uint64_t id)
{
    return id < r->mds.n ? &((const Md *)r->mds.p)[id] : NULL;
}

/* A node operand: metadata id + 1, 0 for null. */
static const Md *md_operand(const Reader *r, const Md *node, size_t i)
{
    if (!node || node->kind != MD_NODE || i >= node->n)
        return NULL;
    const uint64_t v = ((const uint64_t *)r->md_ops.p)[node->off + i];
    return v ? md_at(r, v - 1) : NULL;
}

static int md_int(const Reader *r, const Md *md, int64_t *out)
{
    if (!md || md->kind != MD_VALUE)
        return 0;
    const uint64_t vid = ((const uint64_t *)r->md_ops.p)[md->off + 1];
    if (vid >= r->values.n)
        return 0;
    const Value *v = &((const Value *)r->values.p)[vid];
    if (!v->known)
        return 0;
    *out = v->v;
    return 1;
}

static int md_int_operand(const Reader *r, const Md *node, size_t i,
                          int64_t lo, int64_t hi, int64_t *out)
{
    return md_int(r, md_operand(r, node, i), out) && *out >= lo && *out <= hi;
}

typedef struct ElemInfo {
    const Md *name, *indices;
    int64_t kind, rows, cols, start_row, start_col, stream;
} ElemInfo;

/* kDxilSignatureElementOutputStreamTag in the extended properties. */
#define DXIL_SIG_TAG_OUTPUT_STREAM 0

/* which: 0 the input signature, 1 the output signature. */
static TritonDxilInputSig *build_sig(const Reader *r, size_t which)
{
    if (!r->have_entry_points || !r->entry_points.n)
        return NULL;
    const Md *entry = md_at(r, ((const uint64_t *)r->entry_points.p)[0]);
    if (!entry || entry->kind != MD_NODE || entry->n < 3)
        return NULL;
    /* Both a null signature list and a null element list mean none. */
    const Md *sigs = md_operand(r, entry, 2);
    const Md *inputs = sigs ? md_operand(r, sigs, which) : NULL;
    if ((sigs && sigs->kind != MD_NODE) || (inputs && inputs->kind != MD_NODE))
        return NULL;
    const size_t count = inputs ? inputs->n : 0;
    /* Up to 32 rows per stream, and a geometry shader's output signature
     * has four streams. */
    if (count > MAX_SIG_ROWS * 4)
        return NULL;

    ElemInfo info[MAX_SIG_ROWS * 4];
    size_t rows = 0, name_bytes = 0;
    for (size_t i = 0; i < count; i++) {
        const Md *e = md_operand(r, inputs, i);
        ElemInfo *ei = &info[i];
        if (!e || e->kind != MD_NODE || e->n < 10)
            return NULL;
        ei->name = md_operand(r, e, 1);
        ei->indices = md_operand(r, e, 4);
        if (!ei->name || ei->name->kind != MD_STRING ||
            !ei->indices || ei->indices->kind != MD_NODE ||
            !md_int_operand(r, e, 3, 0, 255, &ei->kind) ||
            !md_int_operand(r, e, 6, 1, MAX_SIG_ROWS, &ei->rows) ||
            !md_int_operand(r, e, 7, 1, 4, &ei->cols) ||
            !md_int_operand(r, e, 8, -1, MAX_SIG_ROWS - 1, &ei->start_row) ||
            !md_int_operand(r, e, 9, -1, 3, &ei->start_col))
            return NULL;
        ei->stream = 0;
        const Md *props = e->n > 10 ? md_operand(r, e, 10) : NULL;
        if (props && props->kind == MD_NODE) {
            for (size_t k = 0; k + 1 < props->n; k += 2) {
                int64_t tag = 0;
                if (!md_int_operand(r, props, k, 0, 0xFFFFFFFFll, &tag))
                    break;
                if (tag == DXIL_SIG_TAG_OUTPUT_STREAM &&
                    !md_int_operand(r, props, k + 1, 0, 3, &ei->stream))
                    return NULL;
            }
        }
        /* A system value without an index carries an empty index vector,
         * read as index 0 (DxilMDHelper::LoadSignatureElement). */
        if (ei->indices->n != (size_t)ei->rows &&
            !(ei->indices->n == 0 && ei->rows == 1))
            return NULL;
        for (size_t k = 0; k < ei->name->n; k++)
            if (((const uint64_t *)r->md_ops.p)[ei->name->off + k] == 0)
                return NULL;
        rows += (size_t)ei->rows;
        name_bytes += ei->name->n + 1;
    }

    const size_t cb = sizeof(TritonDxilInputSig) +
                      count * sizeof(TritonDxilInput) +
                      rows * sizeof(uint32_t) + name_bytes;
    unsigned char *mem = (unsigned char *)calloc(1, cb);
    if (!mem)
        return NULL;
    TritonDxilInputSig *sig = (TritonDxilInputSig *)mem;
    TritonDxilInput *elems = (TritonDxilInput *)(sig + 1);
    uint32_t *idx = (uint32_t *)(elems + count);
    char *names = (char *)(idx + rows);
    sig->count = (uint32_t)count;
    sig->elems = elems;
    for (size_t i = 0; i < count; i++) {
        const ElemInfo *ei = &info[i];
        TritonDxilInput *el = &elems[i];
        for (size_t k = 0; k < (size_t)ei->rows; k++) {
            int64_t v = 0;
            if (ei->indices->n &&
                !md_int(r, md_operand(r, ei->indices, k), &v)) {
                free(mem);
                return NULL;
            }
            if (v < 0 || v > 0xFFFFFFFFll) {
                free(mem);
                return NULL;
            }
            idx[k] = (uint32_t)v;
        }
        for (size_t k = 0; k < ei->name->n; k++)
            names[k] = (char)((const uint64_t *)r->md_ops.p)[ei->name->off + k];
        names[ei->name->n] = '\0';
        el->name = names;
        el->semantic_index = idx;
        el->start_row = (int32_t)ei->start_row;
        el->rows = (uint32_t)ei->rows;
        el->start_col = ei->start_col < 0 ? 0 : (uint32_t)ei->start_col;
        el->semantic_kind = (uint32_t)ei->kind;
        el->cols = (uint32_t)ei->cols;
        el->stream = (uint32_t)ei->stream;
        idx += ei->rows;
        names += ei->name->n + 1;
    }
    return sig;
}

/* ---------- entry points ---------- */

static TritonDxilInputSig *read_sig(const void *program, size_t program_size,
                                    size_t which)
{
    const unsigned char *p = (const unsigned char *)program;
    if (!p || program_size < 24)
        return NULL;
    uint32_t hdr[6];
    memcpy(hdr, p, sizeof(hdr));
    /* hdr: ProgramVersion, SizeInUint32, then the DxilBitcodeHeader:
     * 'DXIL', DxilVersion, BitcodeOffset (from that header), BitcodeSize. */
    if (hdr[2] != FOURCC_DXIL || hdr[4] < 16 ||
        (size_t)hdr[4] > program_size - 8 ||
        (size_t)hdr[5] > program_size - 8 - hdr[4] || hdr[5] < 8)
        return NULL;
    const unsigned char *bc = p + 8 + hdr[4];
    if (bc[0] != 'B' || bc[1] != 'C' || bc[2] != 0xC0 || bc[3] != 0xDE)
        return NULL;

    Reader r;
    memset(&r, 0, sizeof(r));
    r.p = bc;
    r.nbits = (size_t)hdr[5] * 8;
    r.pos = 32;
    while (!r.err && r.nbits - r.pos >= 32) {
        const uint64_t id = read_bits(&r, 2);
        if (id != ABBREV_ENTER_SUBBLOCK)
            break;
        enter_subblock(&r, BLOCK_TOP, r.nbits, 0);
    }

    TritonDxilInputSig *sig = r.err ? NULL : build_sig(&r, which);

    BlockInfo *bi = (BlockInfo *)r.block_info.p;
    for (size_t i = 0; i < r.block_info.n; i++)
        free(bi[i].abbrevs.p);
    free(r.block_info.p);
    free(r.abbrev_pool.p);
    free(r.ops.p);
    free(r.values.p);
    free(r.mds.p);
    free(r.md_ops.p);
    free(r.entry_points.p);
    return sig;
}

TritonDxilInputSig *triton_dxil_read_input_sig(const void *program,
                                               size_t program_size)
{
    return read_sig(program, program_size, 0);
}

TritonDxilInputSig *triton_dxil_read_output_sig(const void *program,
                                                size_t program_size)
{
    return read_sig(program, program_size, 1);
}

void triton_dxil_free_input_sig(TritonDxilInputSig *sig)
{
    free(sig);
}

const char *triton_dxil_input_semantic(const TritonDxilInputSig *sig,
                                       uint32_t reg, uint32_t *sem_index)
{
    for (uint32_t i = 0; sig && i < sig->count; i++) {
        const TritonDxilInput *e = &sig->elems[i];
        if (e->start_row < 0 || reg < (uint32_t)e->start_row ||
            reg - (uint32_t)e->start_row >= e->rows)
            continue;
        *sem_index = e->semantic_index[reg - (uint32_t)e->start_row];
        return e->name;
    }
    return NULL;
}
