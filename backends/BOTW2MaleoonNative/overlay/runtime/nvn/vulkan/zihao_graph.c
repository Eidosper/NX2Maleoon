// zihao_graph.c - Zihao's frame graph recorder and merge judge. See zihao_graph.h for the contract.
// Plain C: stdio/stdlib/string and the header only.

#include "zihao_graph.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------- formats

typedef struct {
    const char *name;
    uint8_t bpp, srgb, depth;
} ZihaoFmtInfo;

static const ZihaoFmtInfo zihao_fmts[ZIHAO_FMT_COUNT] = {
    [ZIHAO_FMT_UNKNOWN] = {"?", 0, 0, 0},
    [ZIHAO_FMT_R8] = {"R8", 1, 0, 0},
    [ZIHAO_FMT_R8G8] = {"R8G8", 2, 0, 0},
    [ZIHAO_FMT_RGBA8] = {"RGBA8", 4, 0, 0},
    [ZIHAO_FMT_RGBA8_SRGB] = {"RGBA8_SRGB", 4, 1, 0},
    [ZIHAO_FMT_R11G11B10] = {"R11G11B10", 4, 0, 0},
    [ZIHAO_FMT_R16F] = {"R16F", 2, 0, 0},
    [ZIHAO_FMT_RG16F] = {"RG16F", 4, 0, 0},
    [ZIHAO_FMT_R32F] = {"R32F", 4, 0, 0},
    [ZIHAO_FMT_RGBA16F] = {"RGBA16F", 8, 0, 0},
    [ZIHAO_FMT_RGBA16] = {"RGBA16", 8, 0, 0},
    [ZIHAO_FMT_RGBA32F] = {"RGBA32F", 16, 0, 0},
    [ZIHAO_FMT_D16] = {"D16", 2, 0, 1},
    [ZIHAO_FMT_D32F] = {"D32F", 4, 0, 1},
    [ZIHAO_FMT_D24S8] = {"D24S8", 4, 0, 1},
    [ZIHAO_FMT_D32FS8] = {"D32FS8", 8, 0, 1},
    [ZIHAO_FMT_R32] = {"R32", 4, 0, 0},
    [ZIHAO_FMT_RG32F] = {"RG32F", 8, 0, 0},
    [ZIHAO_FMT_R16] = {"R16", 2, 0, 0},
    [ZIHAO_FMT_RG16] = {"RG16", 4, 0, 0},
    [ZIHAO_FMT_PACK16] = {"PACK16", 2, 0, 0},
    [ZIHAO_FMT_X8D24] = {"X8D24", 4, 0, 1},
    [ZIHAO_FMT_S8] = {"S8", 1, 0, 1},
};

uint8_t zihao_fmt_bpp(ZihaoFmt f) { return (unsigned)f < ZIHAO_FMT_COUNT ? zihao_fmts[f].bpp : 0; }
bool zihao_fmt_srgb(ZihaoFmt f) { return (unsigned)f < ZIHAO_FMT_COUNT && zihao_fmts[f].srgb; }
bool zihao_fmt_depth(ZihaoFmt f) { return (unsigned)f < ZIHAO_FMT_COUNT && zihao_fmts[f].depth; }
const char *zihao_fmt_name(ZihaoFmt f) { return (unsigned)f < ZIHAO_FMT_COUNT ? zihao_fmts[f].name : "?"; }

// ---------------------------------------------------------------- storage

typedef struct {
    uint64_t res;
    uint8_t kind;  // ZihaoReadKind
    uint8_t slot;  // the shader's texture slot, 0xFF: not a texture slot
} ZihaoRead;

typedef struct {
    ZihaoPassDesc d;
    uint32_t written;  // bit k: colour slot k, ZIHAO_DEPTH_BIT: depth / stencil (draws and clears)
    uint32_t wclear;   // what zihao_pass_write reported only: the clears of this pass
    uint32_t ndraws;
    uint64_t begin_seq, end_seq;
    uint8_t open, closed;
    uint8_t unclosed;  // never ended by zihao_pass_end: closed by the next pass_begin / frame_end (ZIHAO_WHY_UNCLOSED)
    ZihaoRead *reads;
    int nreads, cap_reads;
} ZihaoPassRec;

typedef struct {
    uint64_t res;
    uint8_t write;
    uint64_t seq;
} ZihaoOp;

struct ZihaoGraph {
    uint64_t frame_no;
    uint64_t seq;
    ZihaoPassRec *p;
    int np, cap_p;
    ZihaoOp *ops;
    int nops, cap_ops;
    ZihaoGroup *groups;
    int ngroups, cap_groups;
    int nunclosed;
    bool ended;
};

static bool zihao_grow(void **arr, int *cap, int need, size_t elem) {
    if (need <= *cap) return true;
    int c = *cap ? *cap : 16;
    while (c < need) c *= 2;
    void *q = realloc(*arr, (size_t)c * elem);
    if (!q) return false;
    *arr = q;
    *cap = c;
    return true;
}

ZihaoGraph *zihao_graph_new(void) { return calloc(1, sizeof(ZihaoGraph)); }

void zihao_graph_free(ZihaoGraph *g) {
    if (!g) return;
    for (int i = 0; i < g->cap_p; i++) free(g->p[i].reads);
    free(g->p);
    free(g->ops);
    free(g->groups);
    free(g);
}

// ---------------------------------------------------------------- recording

void zihao_frame_begin(ZihaoGraph *g, uint64_t frame_no) {
    if (!g) return;
    g->frame_no = frame_no;
    g->np = 0;
    g->nops = 0;
    g->ngroups = 0;
    g->nunclosed = 0;
    g->seq = 1;
    g->ended = false;
}

// closes a pass nobody ended: its boundary is unknown, it can be neither a subpass nor a chain's stop (ZIHAO_WHY_UNCLOSED)
static void zihao_close_unclosed(ZihaoGraph *g, ZihaoPassRec *r) {
    r->open = 0;
    r->closed = 1;
    r->unclosed = 1;
    r->end_seq = g->seq++;
    g->nunclosed++;
}

int zihao_pass_begin(ZihaoGraph *g, const ZihaoPassDesc *d) {
    if (!g || !d) return -1;
    if (g->np > 0 && g->p[g->np - 1].open) zihao_close_unclosed(g, &g->p[g->np - 1]);  // (the caller forgot its pass_end)
    if (g->np + 1 > g->cap_p) {
        int old = g->cap_p;
        if (!zihao_grow((void **)&g->p, &g->cap_p, g->np + 1, sizeof *g->p)) return -1;
        memset(&g->p[old], 0, (size_t)(g->cap_p - old) * sizeof *g->p);
    }
    ZihaoPassRec *r = &g->p[g->np];
    r->nreads = 0;  // (the reads array itself is kept from the previous frame)
    r->ndraws = 0;
    r->written = 0;
    r->wclear = 0;
    r->open = 1;
    r->closed = 0;
    r->unclosed = 0;
    r->begin_seq = g->seq++;
    r->end_seq = UINT64_MAX;
    r->d = *d;
    if (r->d.ncolor > ZIHAO_MAX_COLOR) r->d.ncolor = ZIHAO_MAX_COLOR;
    return g->np++;
}

void zihao_pass_write(ZihaoGraph *g, int pass, uint32_t mask) {
    if (!g || pass < 0 || pass >= g->np) return;
    g->p[pass].written |= mask;
    g->p[pass].wclear |= mask;
}

void zihao_pass_draw(ZihaoGraph *g, int pass, uint32_t written, uint64_t prog) {
    (void)prog;
    if (!g || pass < 0 || pass >= g->np) return;
    g->p[pass].written |= written;
    g->p[pass].ndraws++;
}

void zihao_pass_read(ZihaoGraph *g, int pass, uint64_t res, ZihaoReadKind kind, uint8_t slot) {
    if (!g || pass < 0 || pass >= g->np || !res) return;
    ZihaoPassRec *r = &g->p[pass];
    if (!zihao_grow((void **)&r->reads, &r->cap_reads, r->nreads + 1, sizeof *r->reads)) return;
    r->reads[r->nreads].res = res;
    r->reads[r->nreads].kind = (uint8_t)kind;
    r->reads[r->nreads].slot = slot;
    r->nreads++;
}

void zihao_pass_end(ZihaoGraph *g, int pass) {
    if (!g || pass < 0 || pass >= g->np) return;
    ZihaoPassRec *r = &g->p[pass];
    if (!r->open) return;  // (already closed: ended twice, or closed as unclosed by the next pass's begin)
    r->open = 0;
    r->closed = 1;
    r->end_seq = g->seq++;
}

static void zihao_add_op(ZihaoGraph *g, uint64_t res, bool write) {
    if (!g || !res) return;
    if (!zihao_grow((void **)&g->ops, &g->cap_ops, g->nops + 1, sizeof *g->ops)) return;
    g->ops[g->nops].res = res;
    g->ops[g->nops].write = (uint8_t)write;
    g->ops[g->nops].seq = g->seq++;
    g->nops++;
}

void zihao_frame_copy(ZihaoGraph *g, uint64_t src, uint64_t dst) {
    zihao_add_op(g, src, false);
    zihao_add_op(g, dst, true);
}

void zihao_frame_access(ZihaoGraph *g, uint64_t res, bool write) { zihao_add_op(g, res, write); }

// ---------------------------------------------------------------- analysis

// distinct colour images of a pass: one image bound to several colour slots counts once
static int zihao_desc_ncolor(const ZihaoPassDesc *d) {
    int n = 0;
    for (int i = 0; i < d->ncolor && i < ZIHAO_MAX_COLOR; i++) {
        uint64_t r = d->color[i].res;
        if (!r) continue;
        bool seen = false;
        for (int k = 0; k < i && !seen; k++) seen = d->color[k].res == r;
        if (!seen) n++;
    }
    return n;
}

// the first resource a pass binds to more than one colour slot (0: none)
static uint64_t zihao_desc_dup_slot(const ZihaoPassDesc *d) {
    for (int i = 1; i < d->ncolor && i < ZIHAO_MAX_COLOR; i++) {
        uint64_t r = d->color[i].res;
        if (!r) continue;
        for (int k = 0; k < i; k++)
            if (d->color[k].res == r) return r;
    }
    return 0;
}

// the effective rectangle of a pass's viewport (scissor == false) or scissor; false: MIXED / unknown
static bool zihao_rect_of(const ZihaoPassDesc *d, bool scissor, ZihaoRect *out) {
    uint8_t k = scissor ? d->scissor_kind : d->view_kind;
    if (k == ZIHAO_VIEW_FULL) {
        out->x = 0;
        out->y = 0;
        out->w = (int32_t)d->width;
        out->h = (int32_t)d->height;
        return true;
    }
    if (k == ZIHAO_VIEW_RECT) {
        *out = scissor ? d->scissor : d->view;
        return true;
    }
    return false;
}

// slot of res among the pass's attachments (0..7 colour, ZIHAO_ATT_DEPTH), -1: not an attachment of d
static int zihao_att_slot(const ZihaoPassDesc *d, uint64_t res) {
    for (int i = 0; i < d->ncolor && i < ZIHAO_MAX_COLOR; i++)
        if (d->color[i].res == res) return i;
    return d->depth.res == res ? ZIHAO_ATT_DEPTH : -1;
}

// what a group being built holds; the passes are g->p[first .. first + count)
#define ZIHAO_MAX_DEPTH_IMG ZIHAO_MAX_SUBPASS

typedef struct {
    int first, count;
    uint32_t why;
    uint64_t col[ZIHAO_MAX_COLOR];  // distinct colour images, in order of appearance
    uint8_t col_fmt[ZIHAO_MAX_COLOR];
    int ncol;
    uint64_t depth_res[ZIHAO_MAX_DEPTH_IMG];  // every distinct depth / stencil image (more than one: DEPTH_DIFF)
    uint8_t depth_fmt[ZIHAO_MAX_DEPTH_IMG];
    int ndepth;
    bool depth_written;  // some subpass writes depth / stencil
} ZihaoBuild;

static int zihao_depth_index(const ZihaoBuild *b, uint64_t res) {
    for (int i = 0; i < b->ndepth; i++)
        if (b->depth_res[i] == res) return i;
    return -1;
}

// was res written as a colour target by a subpass in [first, upto)
static bool zihao_written_before(const ZihaoGraph *g, const ZihaoBuild *b, int upto, uint64_t res) {
    for (int i = b->first; i < upto; i++) {
        const ZihaoPassRec *p = &g->p[i];
        for (int k = 0; k < p->d.ncolor && k < ZIHAO_MAX_COLOR; k++)
            if (p->d.color[k].res == res && (p->written & (1u << k))) return true;
    }
    return false;
}

// res was written by a pass of the group (bit set in its written mask): its slot and format there
static bool zihao_group_written(const ZihaoGraph *g, const ZihaoBuild *b, uint64_t res, int *slot, ZihaoFmt *fmt) {
    for (int i = b->first; i < b->first + b->count; i++) {
        const ZihaoPassRec *p = &g->p[i];
        const ZihaoPassDesc *d = &p->d;
        for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++)
            if (d->color[k].res == res && (p->written & (1u << k))) {
                if (slot) *slot = k;
                if (fmt) *fmt = (ZihaoFmt)d->color[k].fmt;
                return true;
            }
        if (d->depth.res == res && (p->written & ZIHAO_DEPTH_BIT)) {
            if (slot) *slot = ZIHAO_ATT_DEPTH;
            if (fmt) *fmt = (ZihaoFmt)d->depth.fmt;
            return true;
        }
    }
    return false;
}

// res as an attachment (colour or depth) of a pass of the group, written or not: its slot and format
static bool zihao_group_att_info(const ZihaoGraph *g, const ZihaoBuild *b, uint64_t res, int *slot, ZihaoFmt *fmt) {
    for (int i = b->first; i < b->first + b->count; i++) {
        const ZihaoPassDesc *d = &g->p[i].d;
        for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++)
            if (d->color[k].res == res) {
                if (slot) *slot = k;
                if (fmt) *fmt = (ZihaoFmt)d->color[k].fmt;
                return true;
            }
        if (d->depth.res == res) {
            if (slot) *slot = ZIHAO_ATT_DEPTH;
            if (fmt) *fmt = (ZihaoFmt)d->depth.fmt;
            return true;
        }
    }
    return false;
}

// res is an attachment (colour or depth) of a pass of the group
static bool zihao_group_att(const ZihaoGraph *g, const ZihaoBuild *b, uint64_t res) {
    return zihao_group_att_info(g, b, res, NULL, NULL);
}

// the pass reads one of its own colour attachments as a same-pixel input attachment (subpassLoad feedback)
static bool zihao_pass_self_read(const ZihaoPassRec *p) {
    for (int q = 0; q < p->nreads; q++) {
        if (p->reads[q].kind != ZIHAO_READ_FETCH) continue;
        int slot = zihao_att_slot(&p->d, p->reads[q].res);
        if (slot >= 0 && slot != ZIHAO_ATT_DEPTH) return true;
    }
    return false;
}

// Can g->p[j] be the next subpass of the group? true: joins, *why gets its MAYBE bits.
// false: refuses, *block is the ZIHAO_WHY_* that says why.
static bool zihao_can_join(const ZihaoGraph *g, const ZihaoBuild *b, int j, uint32_t *why, uint32_t *block) {
    const ZihaoPassRec *pr = &g->p[j];
    const ZihaoPassDesc *d = &pr->d;
    const ZihaoPassDesc *a = &g->p[b->first].d;
    *why = 0;
    *block = 0;
    if (pr->unclosed) {
        *block = ZIHAO_WHY_UNCLOSED;
        return false;
    }
    if (!d->width || !d->height || d->width != a->width || d->height != a->height || d->samples != a->samples) {
        *block = ZIHAO_WHY_SHAPE;
        return false;
    }
    {   // one framebuffer, one pixel: viewport and scissor of every subpass must be the same rectangle
        if (a->view_kind == ZIHAO_VIEW_MIXED || d->view_kind == ZIHAO_VIEW_MIXED || a->scissor_kind == ZIHAO_VIEW_MIXED ||
            d->scissor_kind == ZIHAO_VIEW_MIXED) {
            *why |= ZIHAO_WHY_VIEW;  // unknown rectangle: MAYBE (the plan refuses MIXED)
        } else {
            ZihaoRect av, pv, asc, psc;
            if (!zihao_rect_of(a, false, &av) || !zihao_rect_of(d, false, &pv) || av.x != pv.x || av.y != pv.y || av.w != pv.w ||
                av.h != pv.h || !zihao_rect_of(a, true, &asc) || !zihao_rect_of(d, true, &psc) || asc.x != psc.x || asc.y != psc.y ||
                asc.w != psc.w || asc.h != psc.h) {
                *block = ZIHAO_WHY_VIEW;
                return false;
            }
        }
    }
    int pcol = zihao_desc_ncolor(d);
    if (pcol == 0 && d->depth.res == 0) {
        *block = ZIHAO_WHY_EMPTY;
        return false;
    }
    if (b->count + 1 > ZIHAO_MAX_SUBPASS) {
        *block = ZIHAO_WHY_LIMIT;
        return false;
    }
    if (pcol > 4) {  // Maleoon: subpasses after the first hold at most 4 colour attachments (distinct images)
        *block = ZIHAO_WHY_MANY_COLOR;
        return false;
    }
    if (zihao_desc_dup_slot(d)) *why |= ZIHAO_WHY_DUP_SLOT;
    // distinct colour images: an image per attachment, at most 8 in the whole render pass
    int ncol = b->ncol;
    for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++) {
        uint64_t r = d->color[k].res;
        if (!r) continue;
        bool seen = false;
        for (int q = 0; q < b->ncol && !seen; q++) seen = b->col[q] == r;
        for (int q = 0; q < k && !seen; q++) seen = d->color[q].res == r;
        if (!seen) ncol++;
    }
    if (ncol > 8) {
        *block = ZIHAO_WHY_MANY_COLOR;
        return false;
    }
    // same res, same format: a resource is one attachment of the render pass, its format fixed by the first pass
    for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++) {
        uint64_t r = d->color[k].res;
        uint8_t f = d->color[k].fmt;
        if (!r) continue;
        if (zihao_fmt_depth((ZihaoFmt)f)) *why |= ZIHAO_WHY_FMT;
        for (int q = 0; q < b->ncol; q++)
            if (b->col[q] == r && b->col_fmt[q] != f) *why |= ZIHAO_WHY_FMT;
        if (zihao_depth_index(b, r) >= 0) *why |= ZIHAO_WHY_FMT;
        for (int q = 0; q < k; q++)
            if (d->color[q].res == r && d->color[q].fmt != f) *why |= ZIHAO_WHY_FMT;
    }
    if (d->samples > 1) *why |= ZIHAO_WHY_MSAA;
    // depth / stencil: written by at most one subpass; a depth image the group does not have yet is DEPTH_DIFF
    if (d->depth.res) {
        int di = zihao_depth_index(b, d->depth.res);
        bool pw = (pr->written & ZIHAO_DEPTH_BIT) != 0;
        if (di < 0) {
            if (b->ndepth >= ZIHAO_MAX_DEPTH_IMG) {
                *block = ZIHAO_WHY_LIMIT;
                return false;
            }
            if (b->ndepth > 0) *why |= ZIHAO_WHY_DEPTH_DIFF;
            if (!zihao_fmt_depth((ZihaoFmt)d->depth.fmt)) *why |= ZIHAO_WHY_FMT;
            for (int q = 0; q < b->ncol; q++)
                if (b->col[q] == d->depth.res) *why |= ZIHAO_WHY_FMT;
        } else if (b->depth_fmt[di] != d->depth.fmt) {
            *why |= ZIHAO_WHY_FMT;
        }
        if (pw && b->depth_written) {
            *block = ZIHAO_WHY_DEPTH_BOTH;
            return false;
        }
    }
    // nothing outside the passes may touch a group attachment between the group's first pass and this one
    for (int q = 0; q < g->nops; q++) {
        const ZihaoOp *op = &g->ops[q];
        if (op->seq <= g->p[b->first].begin_seq || op->seq >= pr->begin_seq) continue;
        if (zihao_group_att(g, b, op->res)) {
            *block = ZIHAO_WHY_EXTERNAL;
            return false;
        }
    }
    // read before write: an attachment this pass introduces may not have been read by an earlier pass of the group
    // (being sampled there wants the whole image; only a same-pixel input attachment read of an already-written
    // colour image is fine, which cannot be new)
    {
        uint64_t newres[ZIHAO_MAX_COLOR + 1];
        int nnew = 0;
        for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++) {
            uint64_t r = d->color[k].res;
            if (!r || zihao_group_att_info(g, b, r, NULL, NULL)) continue;
            bool dup = false;
            for (int q = 0; q < nnew; q++) dup |= newres[q] == r;
            if (!dup) newres[nnew++] = r;
        }
        if (d->depth.res && !zihao_group_att_info(g, b, d->depth.res, NULL, NULL)) {
            uint64_t r = d->depth.res;
            bool dup = false;
            for (int q = 0; q < nnew; q++) dup |= newres[q] == r;
            if (!dup) newres[nnew++] = r;
        }
        for (int n = 0; n < nnew; n++) {
            uint64_t r = newres[n];
            bool is_depth = d->depth.res == r;
            if (!is_depth) {  // a colour slot bound to a depth format is DEPTH_READ territory too
                for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++)
                    if (d->color[k].res == r && zihao_fmt_depth((ZihaoFmt)d->color[k].fmt)) is_depth = true;
            }
            for (int i = b->first; i < j; i++) {
                const ZihaoPassRec *pi = &g->p[i];
                for (int q = 0; q < pi->nreads; q++) {
                    const ZihaoRead *rd = &pi->reads[q];
                    if (rd->res != r) continue;
                    if (rd->kind == ZIHAO_READ_VERTEX) {
                        *block = ZIHAO_WHY_VERTEX;
                        return false;
                    }
                    if (rd->kind != ZIHAO_READ_FETCH) {
                        *block = ZIHAO_WHY_SAMPLED;
                        return false;
                    }
                    if (is_depth) {
                        *block = ZIHAO_WHY_DEPTH_READ;
                        return false;
                    }
                    if (zihao_written_before(g, b, i, r)) continue;  // the normal input-attachment dependency
                    *block = ZIHAO_WHY_RBW;
                    return false;
                }
            }
        }
    }
    // reads of a group attachment (written by an earlier subpass or not: being in the same render pass is enough):
    // only a colour image read as a same-pixel input attachment (FETCH) is allowed. A sampled, vertex or copy read
    // wants the whole image, depth / stencil is never an input attachment, and sRGB needs the device probe.
    for (int q = 0; q < pr->nreads; q++) {
        const ZihaoRead *rd = &pr->reads[q];
        int slot;
        ZihaoFmt fmt;
        if (!zihao_group_att_info(g, b, rd->res, &slot, &fmt)) continue;  // not a group attachment: an external texture
        switch (rd->kind) {
        case ZIHAO_READ_FETCH:
            if (slot == ZIHAO_ATT_DEPTH) {
                *block = ZIHAO_WHY_DEPTH_READ;
                return false;
            }
            if (zihao_fmt_srgb(fmt)) *why |= ZIHAO_WHY_SRGB;
            break;
        case ZIHAO_READ_VERTEX:
            *block = ZIHAO_WHY_VERTEX;
            return false;
        case ZIHAO_READ_SAMPLED:
        case ZIHAO_READ_COPY:
        default:
            *block = ZIHAO_WHY_SAMPLED;
            return false;
        }
    }
    if (zihao_pass_self_read(pr)) *why |= ZIHAO_WHY_FEEDBACK;
    // colour targets the pass writes again: the same image an earlier subpass of the group already wrote
    for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++) {
        uint64_t r = d->color[k].res;
        if (!r || !(pr->written & (1u << k))) continue;
        for (int q = 0; q < b->ncol; q++)
            if (b->col[q] == r) *why |= ZIHAO_WHY_REWRITE;
        if (zihao_depth_index(b, r) >= 0) *why |= ZIHAO_WHY_REWRITE;
    }
    return true;
}

static void zihao_build_add(ZihaoBuild *b, const ZihaoPassRec *pr, uint32_t why) {
    const ZihaoPassDesc *d = &pr->d;
    b->why |= why;
    b->count++;
    for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++) {
        uint64_t r = d->color[k].res;
        if (!r) continue;
        bool seen = false;
        for (int q = 0; q < b->ncol && !seen; q++) seen = b->col[q] == r;
        if (!seen && b->ncol < ZIHAO_MAX_COLOR) {
            b->col[b->ncol] = r;
            b->col_fmt[b->ncol] = d->color[k].fmt;
            b->ncol++;
        }
    }
    if (d->depth.res) {
        if (zihao_depth_index(b, d->depth.res) < 0 && b->ndepth < ZIHAO_MAX_DEPTH_IMG) {
            b->depth_res[b->ndepth] = d->depth.res;
            b->depth_fmt[b->ndepth] = d->depth.fmt;
            b->ndepth++;
        }
        if (pr->written & ZIHAO_DEPTH_BIT) b->depth_written = true;
    }
}

// does anything after pass `from` still want res: a read, a load of an attachment, an out-of-pass access?
static bool zihao_read_after(const ZihaoGraph *g, int from, uint64_t res, uint64_t after_seq) {
    for (int i = from; i < g->np; i++) {
        const ZihaoPassRec *p = &g->p[i];
        for (int q = 0; q < p->nreads; q++)
            if (p->reads[q].res == res) return true;
        const ZihaoPassDesc *d = &p->d;
        for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++)
            if (d->color[k].res == res && d->color[k].load == ZIHAO_LOAD_LOAD) return true;
        if (d->depth.res == res && d->depth.load == ZIHAO_LOAD_LOAD) return true;
    }
    for (int q = 0; q < g->nops; q++)
        if (g->ops[q].seq > after_seq && g->ops[q].res == res) return true;
    return false;
}

static void zihao_finish_group(ZihaoGraph *g, const ZihaoBuild *b, uint32_t stop) {
    if (!zihao_grow((void **)&g->groups, &g->cap_groups, g->ngroups + 1, sizeof *g->groups)) return;
    ZihaoGroup gr;
    memset(&gr, 0, sizeof gr);
    gr.first = b->first;
    gr.count = b->count;
    gr.verdict = (uint8_t)(b->why ? ZIHAO_MERGE_MAYBE : ZIHAO_MERGE_SURE);
    gr.why = b->why;
    gr.stop = stop;
    gr.width = g->p[b->first].d.width;
    gr.height = g->p[b->first].d.height;
    gr.ncolor_images = (uint16_t)b->ncol;
    uint32_t bpp = 0;
    for (int q = 0; q < b->ncol; q++) bpp += zihao_fmt_bpp((ZihaoFmt)b->col_fmt[q]);
    for (int q = 0; q < b->ndepth; q++) bpp += zihao_fmt_bpp((ZihaoFmt)b->depth_fmt[q]);
    gr.n_depth = (uint8_t)b->ndepth;
    gr.bpp = bpp;
    static const uint32_t tiles[3] = {16, 32, 64};
    for (int t = 0; t < 3; t++) gr.tile_kb[t] = (bpp * tiles[t] * tiles[t] + 1023) / 1024;
    // store traffic that disappears: written attachments nothing after the group loads, reads or touches
    // (every distinct depth image is counted on its own, DEPTH_DIFF groups included)
    int last = b->first + b->count;
    uint64_t last_end = g->p[last - 1].end_seq;
    for (int q = 0; q < b->ncol; q++) {
        if (!zihao_group_written(g, b, b->col[q], NULL, NULL)) continue;
        if (!zihao_read_after(g, last, b->col[q], last_end)) {
            gr.store_save_px += zihao_fmt_bpp((ZihaoFmt)b->col_fmt[q]);
            gr.n_store_save++;
        }
    }
    for (int q = 0; q < b->ndepth; q++) {
        if (!zihao_group_written(g, b, b->depth_res[q], NULL, NULL)) continue;
        if (!zihao_read_after(g, last, b->depth_res[q], last_end)) {
            gr.store_save_px += zihao_fmt_bpp((ZihaoFmt)b->depth_fmt[q]);
            gr.n_store_save++;
        }
    }
    gr.store_save_bytes = (uint64_t)gr.store_save_px * gr.width * gr.height;
    g->groups[g->ngroups++] = gr;
}

void zihao_frame_end(ZihaoGraph *g) {
    if (!g) return;
    for (int i = 0; i < g->np; i++)
        if (g->p[i].open) zihao_close_unclosed(g, &g->p[i]);  // (the caller forgot the last pass_end)
    g->ngroups = 0;
    g->ended = true;
    int i = 0;
    while (i < g->np) {
        const ZihaoPassDesc *d = &g->p[i].d;
        if (g->p[i].unclosed || !d->width || !d->height || (zihao_desc_ncolor(d) == 0 && d->depth.res == 0)) {
            i++;  // not a render pass, or its extent is unknown (unclosed)
            continue;
        }
        ZihaoBuild b;
        memset(&b, 0, sizeof b);
        b.first = i;
        if (d->samples > 1) b.why |= ZIHAO_WHY_MSAA;
        if (zihao_pass_self_read(&g->p[i])) b.why |= ZIHAO_WHY_FEEDBACK;
        if (zihao_desc_dup_slot(d)) b.why |= ZIHAO_WHY_DUP_SLOT;
        if (d->view_kind == ZIHAO_VIEW_MIXED || d->scissor_kind == ZIHAO_VIEW_MIXED) b.why |= ZIHAO_WHY_VIEW;
        if (d->depth.res) {
            if (!zihao_fmt_depth((ZihaoFmt)d->depth.fmt)) b.why |= ZIHAO_WHY_FMT;
            for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++)
                if (d->color[k].res == d->depth.res) b.why |= ZIHAO_WHY_FMT;
        }
        zihao_build_add(&b, &g->p[i], 0);
        int j = i + 1;
        uint32_t stop = 0;
        for (; j < g->np; j++) {
            uint32_t why = 0, block = 0;
            if (!zihao_can_join(g, &b, j, &why, &block)) {
                stop = block ? block : ZIHAO_WHY_SHAPE;
                break;
            }
            zihao_build_add(&b, &g->p[j], why);
        }
        if (b.count >= 2) zihao_finish_group(g, &b, stop);
        i = j;
    }
}

// ---------------------------------------------------------------- accessors

int zihao_pass_count(const ZihaoGraph *g) { return g ? g->np : 0; }
const ZihaoPassDesc *zihao_pass_desc(const ZihaoGraph *g, int i) { return g && i >= 0 && i < g->np ? &g->p[i].d : NULL; }
uint32_t zihao_pass_written(const ZihaoGraph *g, int i) { return g && i >= 0 && i < g->np ? g->p[i].written : 0; }
uint32_t zihao_pass_clear_written(const ZihaoGraph *g, int i) { return g && i >= 0 && i < g->np ? g->p[i].wclear : 0; }
uint32_t zihao_pass_draws(const ZihaoGraph *g, int i) { return g && i >= 0 && i < g->np ? g->p[i].ndraws : 0; }
uint64_t zihao_frame_no(const ZihaoGraph *g) { return g ? g->frame_no : 0; }
int zihao_group_count(const ZihaoGraph *g) { return g ? g->ngroups : 0; }
const ZihaoGroup *zihao_group(const ZihaoGraph *g, int i) { return g && i >= 0 && i < g->ngroups ? &g->groups[i] : NULL; }

int zihao_pass_read_count(const ZihaoGraph *g, int i) { return g && i >= 0 && i < g->np ? g->p[i].nreads : 0; }
int zihao_unclosed_count(const ZihaoGraph *g) { return g ? g->nunclosed : 0; }
bool zihao_pass_read_at(const ZihaoGraph *g, int i, int k, ZihaoReadInfo *out) {
    if (!g || i < 0 || i >= g->np || k < 0 || k >= g->p[i].nreads) return false;
    const ZihaoRead *r = &g->p[i].reads[k];
    if (out) {
        out->res = r->res;
        out->kind = r->kind;
        out->slot = r->slot;
    }
    return true;
}

bool zihao_group_discardable(const ZihaoGraph *g, int group, uint64_t res) {
    if (!g || !res || group < 0 || group >= g->ngroups) return false;
    const ZihaoGroup *gr = &g->groups[group];
    ZihaoBuild b;
    memset(&b, 0, sizeof b);
    b.first = gr->first;
    b.count = gr->count;
    if (!zihao_group_written(g, &b, res, NULL, NULL)) return false;
    int last = gr->first + gr->count;
    return !zihao_read_after(g, last, res, g->p[last - 1].end_seq);
}

const char *zihao_verdict_name(ZihaoMerge v) {
    switch (v) {
    case ZIHAO_MERGE_SURE: return "SURE";
    case ZIHAO_MERGE_MAYBE: return "MAYBE";
    default: return "NO";
    }
}

size_t zihao_why_text(uint32_t bits, char *buf, size_t len) {
    static const struct { uint32_t bit; const char *name; } tab[] = {
        {ZIHAO_WHY_SHAPE, "shape"}, {ZIHAO_WHY_SAMPLED, "sampled"}, {ZIHAO_WHY_VERTEX, "vertex"},
        {ZIHAO_WHY_DEPTH_READ, "depth-read"}, {ZIHAO_WHY_DEPTH_BOTH, "depth-both"}, {ZIHAO_WHY_MANY_COLOR, "many-colour"},
        {ZIHAO_WHY_SRGB, "srgb"}, {ZIHAO_WHY_MSAA, "msaa"}, {ZIHAO_WHY_EXTERNAL, "external"},
        {ZIHAO_WHY_REWRITE, "rewrite"}, {ZIHAO_WHY_DEPTH_DIFF, "depth-diff"}, {ZIHAO_WHY_LIMIT, "limit"},
        {ZIHAO_WHY_EMPTY, "empty"}, {ZIHAO_WHY_FEEDBACK, "feedback"}, {ZIHAO_WHY_DUP_SLOT, "dup-slot"},
        {ZIHAO_WHY_FMT, "fmt"}, {ZIHAO_WHY_VIEW, "view"}, {ZIHAO_WHY_RBW, "read-before-write"},
        {ZIHAO_WHY_UNCLOSED, "unclosed"},
    };
    if (!buf || !len) return 0;
    buf[0] = 0;
    size_t n = 0;
    for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++) {
        if (!(bits & tab[i].bit)) continue;
        size_t l = strlen(tab[i].name);
        if (n + l + 2 > len) break;
        if (n) buf[n++] = '|';
        memcpy(buf + n, tab[i].name, l);
        n += l;
    }
    buf[n] = 0;
    return n;
}

// ---------------------------------------------------------------- reports

typedef struct {
    ZihaoWriteFn fn;
    void *ctx;
} ZihaoSink;

static void zihao_out(ZihaoSink *s, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    s->fn(s->ctx, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
}

void zihao_report_text(const ZihaoGraph *g, ZihaoWriteFn fn, void *ctx) {
    if (!g || !fn) return;
    ZihaoSink s = {fn, ctx};
    int sure = 0, maybe = 0;
    for (int i = 0; i < g->ngroups; i++) {
        if (g->groups[i].verdict == ZIHAO_MERGE_SURE) sure++;
        else if (g->groups[i].verdict == ZIHAO_MERGE_MAYBE) maybe++;
    }
    zihao_out(&s, "[zihao] frame %llu: %d passes, %d merge candidate%s (%d SURE, %d MAYBE)\n",
           (unsigned long long)g->frame_no, g->np, g->ngroups, g->ngroups == 1 ? "" : "s", sure, maybe);
    for (int i = 0; i < g->np; i++) {
        const ZihaoPassRec *p = &g->p[i];
        const ZihaoPassDesc *d = &p->d;
        char line[512];
        int l = 0;
        l += snprintf(line + l, sizeof line - (size_t)l, "[zihao] pass %d: %ux%u x%u", i, d->width, d->height, d->samples);
        for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR && l < (int)sizeof line - 32; k++) {
            if (!d->color[k].res) continue;
            l += snprintf(line + l, sizeof line - (size_t)l, " c%d=%s%s", k, zihao_fmt_name((ZihaoFmt)d->color[k].fmt),
                          (p->written & (1u << k)) ? " w" : "");
        }
        if (d->depth.res && l < (int)sizeof line - 32)
            l += snprintf(line + l, sizeof line - (size_t)l, " d=%s%s", zihao_fmt_name((ZihaoFmt)d->depth.fmt),
                          (p->written & ZIHAO_DEPTH_BIT) ? " w" : "");
        if (l < (int)sizeof line - 24)
            l += snprintf(line + l, sizeof line - (size_t)l, " draws=%u%s\n", p->ndraws, p->unclosed ? " unclosed" : "");
        s.fn(s.ctx, line, (size_t)l);
    }
    for (int i = 0; i < g->ngroups; i++) {
        const ZihaoGroup *gr = &g->groups[i];
        char wt[160];
        zihao_why_text(gr->why, wt, sizeof wt);
        zihao_out(&s, "[zihao] group %d: passes %d..%d (%d subpasses) %s%s%s\n", i, gr->first, gr->first + gr->count - 1,
               gr->count, zihao_verdict_name((ZihaoMerge)gr->verdict), wt[0] ? " why: " : "", wt);
        for (int q = 0; q < gr->count; q++) {
            int pi = gr->first + q;
            const ZihaoPassRec *p = &g->p[pi];
            const ZihaoPassDesc *d = &p->d;
            if (q == 0) {
                zihao_out(&s, "[zihao]   subpass 0: pass %d, %d colour + %s, %u draws\n", pi, zihao_desc_ncolor(d),
                       d->depth.res ? zihao_fmt_name((ZihaoFmt)d->depth.fmt) : "no depth", p->ndraws);
            } else {
                char rd[256];
                int rl = 0;
                rd[0] = 0;
                int cnt[ZIHAO_ATT_DEPTH + 1] = {0};
                for (int k = 0; k < p->nreads; k++) {
                    if (p->reads[k].kind != ZIHAO_READ_FETCH) continue;
                    int slot;
                    if (!zihao_group_written(g, &(ZihaoBuild){.first = gr->first, .count = q}, p->reads[k].res, &slot, NULL))
                        continue;
                    cnt[slot]++;
                }
                for (int k = 0; k <= ZIHAO_ATT_DEPTH && rl < (int)sizeof rd - 24; k++)
                    if (cnt[k]) rl += snprintf(rd + rl, sizeof rd - (size_t)rl, "%s%c%d(%d)", rl ? ", " : "", k == ZIHAO_ATT_DEPTH ? 'd' : 'c', k, cnt[k]);
                zihao_out(&s, "[zihao]   subpass %d: pass %d, %d colour, %u draws, input-attachment reads: %s\n", q, pi,
                       zihao_desc_ncolor(d), p->ndraws, rl ? rd : "none");
            }
        }
        zihao_out(&s, "[zihao]   tile memory %u B/px: 16x16 %u KB, 32x32 %u KB, 64x64 %u KB; %u colour image%s + %u depth\n",
               gr->bpp, gr->tile_kb[0], gr->tile_kb[1], gr->tile_kb[2], gr->ncolor_images, gr->ncolor_images == 1 ? "" : "s",
               gr->n_depth);
        zihao_out(&s, "[zihao]   store saving: %u B/px = %llu B/frame (%u of %u attachments not read after the group)\n",
               gr->store_save_px, (unsigned long long)gr->store_save_bytes, gr->n_store_save, gr->ncolor_images + gr->n_depth);
        if (gr->stop) {
            char st[160];
            zihao_why_text(gr->stop, st, sizeof st);
            zihao_out(&s, "[zihao]   stopped at pass %d: %s\n", gr->first + gr->count, st);
        }
    }
}

void zihao_report_csv(const ZihaoGraph *g, ZihaoWriteFn fn, void *ctx) {
    if (!g || !fn) return;
    ZihaoSink s = {fn, ctx};
    for (int i = 0; i < g->ngroups; i++) {
        const ZihaoGroup *gr = &g->groups[i];
        zihao_out(&s, "%llu,%d,%d,%d,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu\n",
               (unsigned long long)g->frame_no, i, gr->first, gr->count, zihao_verdict_name((ZihaoMerge)gr->verdict),
               gr->why, gr->stop, gr->width, gr->height, gr->bpp, gr->tile_kb[0], gr->tile_kb[1], gr->tile_kb[2],
               gr->ncolor_images, gr->n_depth, gr->store_save_px, gr->n_store_save, (unsigned long long)gr->store_save_bytes);
    }
}