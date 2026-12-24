// zihao_pass.c - Zihao's multi-subpass render-pass plan. See zihao_pass.h for the contract.
// Plain C: stdio/stdarg/string and the headers only.

#include "zihao_pass.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void zihao_plan_why(char *why, size_t whylen, const char *fmt, ...) {
    if (!why || !whylen) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, whylen, fmt, ap);
    va_end(ap);
}

static int zihao_plan_find(const ZihaoPlan *pl, uint64_t res) {
    for (int i = 0; i < pl->natt; i++)
        if (pl->att[i].res == res) return i;
    return -1;
}

// the effective rectangle of the plan's first pass (FULL: 0, 0, width, height)
static void zihao_plan_rect(const ZihaoPassDesc *d, bool scissor, ZihaoRect *out) {
    if (!scissor && d->view_kind == ZIHAO_VIEW_RECT) {
        *out = d->view;
        return;
    }
    if (scissor && d->scissor_kind == ZIHAO_VIEW_RECT) {
        *out = d->scissor;
        return;
    }
    out->x = 0;
    out->y = 0;
    out->w = (int32_t)d->width;
    out->h = (int32_t)d->height;
}

// a new attachment of the plan from the pass that introduces it: load op, clear value, Vulkan format
static void zihao_plan_att_init(ZihaoPlanAtt *at, uint64_t res, const ZihaoAtt *src, uint8_t depth, uint8_t intro) {
    memset(at, 0, sizeof *at);
    at->res = res;
    at->vkfmt = src->vkfmt;
    at->fmt = src->fmt;
    at->depth = depth;
    at->bpp = zihao_fmt_bpp((ZihaoFmt)src->fmt);
    at->load = src->load;
    at->intro = intro;
    at->use_mask = (uint8_t)(1u << intro);
    if (src->load == ZIHAO_LOAD_CLEAR) {
        if (depth) {
            at->clear_depth = src->clear_depth;
            at->clear_stencil = src->clear_stencil;
        } else {
            memcpy(at->clear_color, src->clear_color, sizeof at->clear_color);
        }
    }
}

static const struct {
    uint32_t bit;
    const char *name;
} zihao_gap_names[] = {
    {ZIHAO_GAP_SRGB, "srgb"},       {ZIHAO_GAP_FEEDBACK, "feedback"}, {ZIHAO_GAP_REWRITE, "rewrite"},
    {ZIHAO_GAP_DEPTH_DIFF, "depth-diff"}, {ZIHAO_GAP_MSAA, "msaa"},   {ZIHAO_GAP_DUP_SLOT, "dup-slot"},
    {ZIHAO_GAP_FMT, "fmt"},         {ZIHAO_GAP_VIEW, "view"},         {ZIHAO_GAP_OTHER, "other"},
};

size_t zihao_plan_gap_text(uint32_t bits, char *buf, size_t len) {
    if (!buf || !len) return 0;
    buf[0] = 0;
    size_t l = 0;
    for (size_t i = 0; i < sizeof zihao_gap_names / sizeof zihao_gap_names[0]; i++) {
        if (!(bits & zihao_gap_names[i].bit)) continue;
        int n = snprintf(buf + l, len - l, "%s%s", l ? " " : "", zihao_gap_names[i].name);
        if (n <= 0) break;
        l += (size_t)n;
        if (l >= len) {
            l = len - 1;
            break;
        }
    }
    return l;
}

// the group's MAYBE reasons as the semantics the plan does not express
static uint32_t zihao_plan_gap_of(uint32_t why) {
    uint32_t m = 0;
    if (why & ZIHAO_WHY_SRGB) m |= ZIHAO_GAP_SRGB;
    if (why & ZIHAO_WHY_FEEDBACK) m |= ZIHAO_GAP_FEEDBACK;
    if (why & ZIHAO_WHY_REWRITE) m |= ZIHAO_GAP_REWRITE;
    if (why & ZIHAO_WHY_DEPTH_DIFF) m |= ZIHAO_GAP_DEPTH_DIFF;
    if (why & ZIHAO_WHY_MSAA) m |= ZIHAO_GAP_MSAA;
    if (why & ZIHAO_WHY_DUP_SLOT) m |= ZIHAO_GAP_DUP_SLOT;
    if (why & ZIHAO_WHY_FMT) m |= ZIHAO_GAP_FMT;
    if (why & ZIHAO_WHY_VIEW) m |= ZIHAO_GAP_VIEW;
    if (why & ~(uint32_t)(ZIHAO_WHY_SRGB | ZIHAO_WHY_FEEDBACK | ZIHAO_WHY_REWRITE | ZIHAO_WHY_DEPTH_DIFF | ZIHAO_WHY_MSAA |
                          ZIHAO_WHY_DUP_SLOT | ZIHAO_WHY_FMT | ZIHAO_WHY_VIEW))
        m |= ZIHAO_GAP_OTHER;
    return m;
}

bool zihao_plan_build(const ZihaoGraph *g, int group, ZihaoPlan *out, char *why, size_t whylen) {
    if (why && whylen) why[0] = 0;
    if (!g || !out) return false;
    const ZihaoGroup *gr = zihao_group(g, group);
    if (!gr) {
        zihao_plan_why(why, whylen, "no group %d", group);
        return false;
    }
    if (gr->count < 1 || gr->count > ZIHAO_MAX_SUBPASS) {
        zihao_plan_why(why, whylen, "group has %d passes (1..%d)", gr->count, ZIHAO_MAX_SUBPASS);
        return false;
    }
    if (gr->why & ZIHAO_WHY_FMT) {  // one res, two formats / kinds: no attachment table can express that
        zihao_plan_why(why, whylen, "group %d: the same resource has conflicting formats or kinds across subpasses", group);
        return false;
    }
    if (gr->why & ZIHAO_WHY_VIEW) {  // the plan assumes every subpass draws the same rectangle
        zihao_plan_why(why, whylen, "group %d: viewport / scissor is MIXED, the plan needs one rectangle", group);
        return false;
    }
    memset(out, 0, sizeof *out);
    out->group = group;
    out->first = gr->first;
    out->count = gr->count;
    out->width = gr->width;
    out->height = gr->height;
    out->missing = zihao_plan_gap_of(gr->why);
    {
        const ZihaoPassDesc *d0 = zihao_pass_desc(g, gr->first);
        if (!d0) {
            zihao_plan_why(why, whylen, "pass %d missing", gr->first);
            return false;
        }
        out->view_kind = d0->view_kind;
        out->scissor_kind = d0->scissor_kind;
        zihao_plan_rect(d0, false, &out->view);
        zihao_plan_rect(d0, true, &out->scissor);
    }
    int total = zihao_pass_count(g);
    for (int s = 0; s < gr->count; s++) {
        int pi = gr->first + s;
        const ZihaoPassDesc *d = pi >= 0 && pi < total ? zihao_pass_desc(g, pi) : NULL;
        if (!d) {
            zihao_plan_why(why, whylen, "pass %d missing", pi);
            return false;
        }
        ZihaoPlanSub *ps = &out->sub[s];
        uint32_t pw = zihao_pass_written(g, pi);
        uint32_t pc = zihao_pass_clear_written(g, pi);
        ps->depth = ZIHAO_PLAN_ATT_NONE;
        for (int k = 0; k < ZIHAO_MAX_COLOR; k++) ps->color[k] = ZIHAO_PLAN_ATT_NONE;
        ps->ncolor = d->ncolor > ZIHAO_MAX_COLOR ? (uint8_t)ZIHAO_MAX_COLOR : d->ncolor;
        int used = 0;
        for (int k = 0; k < d->ncolor && k < ZIHAO_MAX_COLOR; k++) {
            uint64_t res = d->color[k].res;
            if (!res) continue;
            if (zihao_fmt_depth((ZihaoFmt)d->color[k].fmt)) {
                zihao_plan_why(why, whylen, "subpass %d colour slot %d has a depth format", s, k);
                return false;
            }
            int a = zihao_plan_find(out, res);
            if (a >= 0) {
                // one image in several slots of this pass (or a colour slot of an image another subpass has as depth)
                if (out->att[a].depth || out->att[a].fmt != d->color[k].fmt) {
                    zihao_plan_why(why, whylen, "subpass %d colour slot %d: res %llu conflicts with attachment %d (%s %s)", s, k,
                                   (unsigned long long)res, a, zihao_fmt_name((ZihaoFmt)out->att[a].fmt),
                                   out->att[a].depth ? "depth" : "colour");
                    return false;
                }
                bool dup = false;
                // the same colour image in another slot of this subpass: one colour attachment, the slot stays unbound
                for (int q = 0; q < k; q++)
                    if (d->color[q].res == res) dup = true;
                if (dup) {
                    out->missing |= ZIHAO_GAP_DUP_SLOT;
                    continue;  // ps->color[k] stays ZIHAO_PLAN_ATT_NONE
                }
                ps->color[k] = (uint8_t)a;  // rewritten by this subpass: the attachment an earlier subpass wrote
                out->att[a].use_mask |= (uint8_t)(1u << s);
                used++;
                continue;
            }
            a = out->natt;
            if (a >= ZIHAO_PLAN_MAX_ATT) {
                zihao_plan_why(why, whylen, "more than %d attachments", ZIHAO_PLAN_MAX_ATT);
                return false;
            }
            out->natt++;
            ZihaoPlanAtt *at = &out->att[a];
            // make the discardable check with the finished attachment list: storeOp after the merged render pass
            zihao_plan_att_init(at, res, &d->color[k], 0, (uint8_t)s);
            at->store = zihao_group_discardable(g, group, res) ? (uint8_t)ZIHAO_STORE_DONT_CARE : (uint8_t)ZIHAO_STORE_STORE;
            ps->color[k] = (uint8_t)a;
            used++;
        }
        if (s > 0 && used > 4) {  // Maleoon: subpasses after the first hold at most 4 colour attachments
            zihao_plan_why(why, whylen, "subpass %d has %d colour attachments (the merge allows 4 after the first)", s, used);
            return false;
        }
        if (d->depth.res) {
            int a = zihao_plan_find(out, d->depth.res);
            if (a >= 0) {
                if (!out->att[a].depth || out->att[a].fmt != d->depth.fmt) {
                    zihao_plan_why(why, whylen, "subpass %d depth res %llu conflicts with attachment %d (%s %s)", s,
                                   (unsigned long long)d->depth.res, a, zihao_fmt_name((ZihaoFmt)out->att[a].fmt),
                                   out->att[a].depth ? "depth" : "colour");
                    return false;
                }
                out->att[a].use_mask |= (uint8_t)(1u << s);
            } else {
                a = out->natt;
                if (a >= ZIHAO_PLAN_MAX_ATT) {
                    zihao_plan_why(why, whylen, "more than %d attachments", ZIHAO_PLAN_MAX_ATT);
                    return false;
                }
                out->natt++;
                ZihaoPlanAtt *at = &out->att[a];
                zihao_plan_att_init(at, d->depth.res, &d->depth, 1, (uint8_t)s);
                at->store = zihao_group_discardable(g, group, d->depth.res) ? (uint8_t)ZIHAO_STORE_DONT_CARE
                                                                             : (uint8_t)ZIHAO_STORE_STORE;
            }
            ps->depth = (uint8_t)a;
        }
        // what this subpass writes: clears (zihao_pass_write) and draws (zihao_pass_draw) kept apart
        for (int k = 0; k < ps->ncolor; k++) {
            if (ps->color[k] == ZIHAO_PLAN_ATT_NONE) continue;
            uint8_t w = 0;
            if (pw & (1u << k)) w |= ZIHAO_WRITE_DRAW;
            if (pc & (1u << k)) w |= ZIHAO_WRITE_CLEAR;
            ps->write[k] = w;
        }
        if (ps->depth != ZIHAO_PLAN_ATT_NONE) {
            uint8_t w = 0;
            if (pw & ZIHAO_DEPTH_BIT) w |= ZIHAO_WRITE_DRAW;
            if (pc & ZIHAO_DEPTH_BIT) w |= ZIHAO_WRITE_CLEAR;
            ps->write_depth = w;
        }
        // input attachments: colour images of earlier subpasses this subpass reads as subpassLoad
        int nr = zihao_pass_read_count(g, pi);
        for (int q = 0; q < nr; q++) {
            ZihaoReadInfo rd;
            if (!zihao_pass_read_at(g, pi, q, &rd)) continue;
            if (rd.kind != ZIHAO_READ_FETCH) continue;
            int a = zihao_plan_find(out, rd.res);
            if (a < 0 || out->att[a].depth) continue;  // an external texture, or depth (zihao_graph refused it)
            bool earlier = false;
            for (int t = 0; t < s && !earlier; t++) {
                const ZihaoPlanSub *pt = &out->sub[t];
                for (int k = 0; k < pt->ncolor && !earlier; k++) earlier = pt->color[k] == (uint8_t)a;
            }
            if (!earlier) continue;  // the subpass's own colour (feedback): flagged by ZIHAO_WHY_FEEDBACK -> GAP_FEEDBACK
            bool seen = false;
            for (int k = 0; k < ps->ninput && !seen; k++) seen = ps->input[k] == (uint8_t)a;
            if (seen) continue;
            if (ps->ninput >= ZIHAO_MAX_COLOR) {
                zihao_plan_why(why, whylen, "subpass %d has more than %d input attachments", s, ZIHAO_MAX_COLOR);
                return false;
            }
            ps->input[ps->ninput] = (uint8_t)a;
            ps->input_res[ps->ninput] = rd.res;
            ps->ninput++;
        }
        out->nsub = s + 1;
    }
    // subpass dependencies: which earlier subpass an attachment this subpass reads (input attachment, read after
    // write) or writes (rewrite, write after write) came from. A rewrite also makes the plan non-executable through
    // ZIHAO_GAP_REWRITE (group why), but the plan stays complete for the report and the future executor.
    for (int s = 0; s < out->nsub; s++) {
        ZihaoPlanSub *ps = &out->sub[s];
        uint32_t sm_w = 0;  // attachments subpass s writes
        uint32_t sm_r = 0;  // attachments subpass s reads as input attachments
        for (int k = 0; k < ps->ncolor && k < ZIHAO_MAX_COLOR; k++)
            if (ps->color[k] != ZIHAO_PLAN_ATT_NONE && ps->write[k]) sm_w |= 1u << ps->color[k];
        if (ps->depth != ZIHAO_PLAN_ATT_NONE && ps->write_depth) sm_w |= 1u << ps->depth;
        for (int k = 0; k < ps->ninput && k < ZIHAO_MAX_COLOR; k++) sm_r |= 1u << ps->input[k];
        for (int t = 0; t < s; t++) {
            const ZihaoPlanSub *pt = &out->sub[t];
            uint32_t tm_w = 0;
            for (int k = 0; k < pt->ncolor && k < ZIHAO_MAX_COLOR; k++)
                if (pt->color[k] != ZIHAO_PLAN_ATT_NONE && pt->write[k]) tm_w |= 1u << pt->color[k];
            if (pt->depth != ZIHAO_PLAN_ATT_NONE && pt->write_depth) tm_w |= 1u << pt->depth;
            for (int a = 0; a < out->natt; a++) {
                uint8_t kind = 0;
                if ((sm_r & tm_w) & (1u << a)) kind |= ZIHAO_DEP_READ_AFTER_WRITE;
                if ((sm_w & tm_w) & (1u << a)) kind |= ZIHAO_DEP_REWRITE;
                if (!kind) continue;
                if (kind & ZIHAO_DEP_REWRITE) out->rewrite = 1;
                if (ps->ndep < ZIHAO_PLAN_MAX_DEP) {
                    ps->dep_sub[ps->ndep] = (uint8_t)t;
                    ps->dep_att[ps->ndep] = (uint8_t)a;
                    ps->dep_kind[ps->ndep] = kind;
                    ps->ndep++;
                }
            }
        }
    }
    out->executable = (gr->verdict == ZIHAO_MERGE_SURE && out->missing == 0) ? 1 : 0;
    return true;
}

bool zihao_plan_build_executable(const ZihaoGraph *g, int group, ZihaoPlan *out, char *why, size_t whylen) {
    if (why && whylen) why[0] = 0;
    if (!zihao_plan_build(g, group, out, why, whylen)) return false;
    const ZihaoGroup *gr = zihao_group(g, group);
    if (!gr) {
        zihao_plan_why(why, whylen, "no group %d", group);
        return false;
    }
    if (gr->verdict != ZIHAO_MERGE_SURE) {
        char gw[96], gp[96];
        zihao_why_text(gr->why, gw, sizeof gw);
        zihao_plan_gap_text(out->missing, gp, sizeof gp);
        zihao_plan_why(why, whylen, "group %d is MAYBE (%s): executable plans are SURE only; missing: %s", group, gw,
                       gp[0] ? gp : "none");
        return false;
    }
    if (!out->executable || out->missing) {
        char gp[96];
        zihao_plan_gap_text(out->missing, gp, sizeof gp);
        zihao_plan_why(why, whylen, "group %d: the plan does not express %s", group, gp[0] ? gp : "the group's semantics");
        return false;
    }
    return true;
}

int zihao_plan_input(const ZihaoPlan *pl, int sub, uint64_t res) {
    if (!pl || sub < 0 || sub >= pl->nsub) return -1;
    const ZihaoPlanSub *ps = &pl->sub[sub];
    for (int k = 0; k < ps->ninput; k++)
        if (ps->input_res[k] == res) return k;
    return -1;
}

// ---------------------------------------------------------------- report

typedef struct {
    ZihaoWriteFn fn;
    void *ctx;
} ZihaoPlanSink;

static void zihao_plan_out(ZihaoPlanSink *s, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    s->fn(s->ctx, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
}

static const char *zihao_plan_oaddr(int load) {
    switch (load) {
    case ZIHAO_LOAD_LOAD: return "LOAD";
    case ZIHAO_LOAD_CLEAR: return "CLEAR";
    case ZIHAO_LOAD_DONT_CARE: return "DONT_CARE";
    default: return "?";
    }
}

static const char *zihao_plan_wname(uint8_t w) {
    switch (w) {
    case ZIHAO_WRITE_DRAW: return "draw";
    case ZIHAO_WRITE_CLEAR: return "clear";
    case ZIHAO_WRITE_DRAW | ZIHAO_WRITE_CLEAR: return "draw+clear";
    default: return "-";
    }
}

void zihao_plan_report(const ZihaoPlan *pl, ZihaoWriteFn fn, void *ctx) {
    if (!pl || !fn) return;
    ZihaoPlanSink s = {fn, ctx};
    zihao_plan_out(&s, "[zihao] plan group %d: passes %d..%d %ux%u, %d subpass%s, %d attachment%s, rewrite %s\n", pl->group,
                   pl->first, pl->first + pl->count - 1, pl->width, pl->height, pl->nsub, pl->nsub == 1 ? "" : "es",
                   pl->natt, pl->natt == 1 ? "" : "s", pl->rewrite ? "yes" : "no");
    if (pl->executable) {
        zihao_plan_out(&s, "[zihao]   executable: yes\n");
    } else {
        char gp[128];
        zihao_plan_gap_text(pl->missing, gp, sizeof gp);
        zihao_plan_out(&s, "[zihao]   executable: no (missing: %s)\n", gp[0] ? gp : "unspecified");
    }
    for (int a = 0; a < pl->natt; a++) {
        const ZihaoPlanAtt *at = &pl->att[a];
        char cl[96];
        cl[0] = 0;
        if (at->load == ZIHAO_LOAD_CLEAR) {
            if (at->depth)
                snprintf(cl, sizeof cl, " clear d=%.4g s=%u", at->clear_depth, at->clear_stencil);
            else
                snprintf(cl, sizeof cl, " clear %.4g %.4g %.4g %.4g", at->clear_color[0], at->clear_color[1], at->clear_color[2],
                         at->clear_color[3]);
        }
        char um[16];
        int ul = 0;
        for (int q = 0; q < pl->nsub && ul < (int)sizeof um - 2; q++)
            if (at->use_mask & (1u << q)) um[ul++] = (char)('0' + q);
        um[ul] = 0;
        zihao_plan_out(&s, "[zihao]   att %d: res %llu %s %s %u B/px vkfmt %#x store %s, load %s%s (subpass %u), used by [%s]\n", a,
                       (unsigned long long)at->res, zihao_fmt_name((ZihaoFmt)at->fmt), at->depth ? "depth" : "colour", at->bpp,
                       at->vkfmt, at->store == (uint8_t)ZIHAO_STORE_DONT_CARE ? "DONT_CARE" : "STORE",
                       zihao_plan_oaddr(at->load), cl, at->intro, um);
    }
    for (int sp = 0; sp < pl->nsub; sp++) {
        const ZihaoPlanSub *ps = &pl->sub[sp];
        char col[96], dep[16], in[256], wr[160];
        int cl = 0, il = 0, wl = 0;
        col[0] = in[0] = wr[0] = 0;
        for (int k = 0; k < ps->ncolor && k < ZIHAO_MAX_COLOR; k++) {
            if (ps->color[k] == ZIHAO_PLAN_ATT_NONE) continue;
            cl += snprintf(col + cl, sizeof col - (size_t)cl, "%s%d", cl ? " " : "", ps->color[k]);
            wl += snprintf(wr + wl, sizeof wr - (size_t)wl, "%sc%d=%s", wl ? " " : "", k, zihao_plan_wname(ps->write[k]));
        }
        if (ps->depth == ZIHAO_PLAN_ATT_NONE) snprintf(dep, sizeof dep, "-");
        else {
            snprintf(dep, sizeof dep, "%d", ps->depth);
            wl += snprintf(wr + wl, sizeof wr - (size_t)wl, "%sd=%s", wl ? " " : "", zihao_plan_wname(ps->write_depth));
        }
        for (int k = 0; k < ps->ninput && il < (int)sizeof in - 24; k++)
            il += snprintf(in + il, sizeof in - (size_t)il, "%sk%d=att%d", il ? " " : "", k, ps->input[k]);
        zihao_plan_out(&s, "[zihao]   subpass %d: pass %d, colour [%s], depth [%s], inputs [%s], writes [%s]\n", sp,
                       pl->first + sp, cl ? col : "-", dep, il ? in : "-", wl ? wr : "-");
        for (int d = 0; d < ps->ndep; d++) {
            char k[48];
            int kl = 0;
            k[0] = 0;
            if (ps->dep_kind[d] & ZIHAO_DEP_READ_AFTER_WRITE) kl += snprintf(k + kl, sizeof k - (size_t)kl, "read-after-write");
            if (ps->dep_kind[d] & ZIHAO_DEP_REWRITE)
                kl += snprintf(k + kl, sizeof k - (size_t)kl, "%srewrite", kl ? "+" : "");
            zihao_plan_out(&s, "[zihao]     depends on subpass %u: att %u %s\n", ps->dep_sub[d], ps->dep_att[d], k);
        }
    }
}