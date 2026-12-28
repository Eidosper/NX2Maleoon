// Pass debugger, runtime side (both backends: legacy NVN exec.c and MLN mln_vk.c). The PC tool tools/pass_debugger.py
// reads the dump and writes the control files; everything here works on the app's sandbox files folder:
//
//   <rt_data_root()>/android/skipfs         comma-separated fs key prefixes (hex, normally the first 8 of 16 digits):
//                                           draws of those fragment shaders are not drawn (hot reload)
//   <rt_data_root()>/android/attctl         "prefix:hexmask,..." bit0=c0 ..: those draws' pipelines get colorWriteMask 0
//                                           on the listed attachments (hot reload; MLN: separate pipeline variant,
//                                           NVN: pipeline key changed and rebuilt)
//   <rt_data_root()>/android/drawctl        b267: per-pass control, comma-separated tokens (hot reload):
//                                           "p<id>:<fshexprefix>"  skip that fs only inside pass <id> of the frame
//                                           "p<id>:*" or "p<id>"   skip every draw of pass <id> (same as toggle_pass)
//                                           <id> = the 0-based pass ordinal index.txt lists (frame-local, see sig= below)
//   <rt_data_root()>/android/passdump_req   "next" (or a frame number): dump that frame's passes
//   <rt_data_root()>/android/passdump/f<N>/index.txt   the dump listed in pass order
//   <rt_data_root()>/android/botw-native.log           "passdump: frame <N> ..." appended per dump (the tool finds
//                                                      the newest frame there)
//   env LARECOMP_PASSDUMP=<frame>|next     the same request without a file
//
// index.txt format (what pass_debugger.py's regexes expect):
//   pass <id>: <draws> draws [sig <hex16>]
//     c0: ser <ser> <w>x<h> nvnfmt 0x<fmt> vk <vkfmt>
//     depth: ser <ser> <w>x<h> vk <vkfmt>
//     draw: vs <hex16> fs <hex16> blend 0x<hex> colour mask 0x<hex> count <n> vp <x>,<y>,<w>x<h> sc <x>,<y>,<w>x<h> tgt <w>x<h>
//   (vp/sc/tgt: the draw's viewport, scissor and render-target size - appended fields, old readers stop at count)
#include "passdbg.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../../paths.h"

#define PD_MAX_PASS 256
#define PD_MAX_DRAW 16384
#define PD_MAX_ATT 8
#define PD_MAX_SER 4096
#define PD_MAX_SKIP 64
#define PD_MAX_ATTCTL 64
// b266: draws submitted with no open pass (outside nvnCommandBufferBeginPass/EndPass, or after PD_MAX_PASS was hit)
// used to be dropped from the dump.  They go to their own bucket, written as one extra "pass 65535" at the end, so
// the GUI lists their fs keys and can stop them (skipfs/onlyfs match fs globally, pass or not).
#define PD_MAX_NOPASS 8192
#define PD_NOPASS_ID 65535u
#define PD_MAX_CTL 64  // b267: drawctl per-pass rules

typedef struct {
    uint32_t id;
    uint32_t first_draw;
    int ncolor;
    PassdbgAtt col[PD_MAX_ATT];
    int has_depth;
    PassdbgAtt depth;
} PdPass;

typedef struct {
    uint64_t vs, fs;
    uint32_t blend, cmask, count;
    PassdbgGeom geom;
    uint8_t has_geom;
} PdDraw;

typedef struct {  // b267: one <base>/drawctl rule (b268: also p<id>:#<n> / p<id>:#<n>-<m> = draw index range in the pass)
    uint32_t pass;  // frame-local pass id (the ordinal index.txt prints)
    uint8_t all;    // 1 = the whole pass ("p<id>" / "p<id>:*")
    uint8_t kind;   // b268: 0 = fs rule (all / fs prefix), 1 = draw-ordinal range d_lo..d_hi (inclusive, 0-based in pass)
    uint32_t d_lo, d_hi;
    uint8_t fs_len;
    uint64_t fs_val;
} PdCtl;

static struct {
    // ---- armed recording
    uint64_t armed_for;  // frame number this recording belongs to; 0 = not armed
    int cur_open;        // a pass is open
    uint32_t npass, ndraw;
    PdPass passes[PD_MAX_PASS];
    PdDraw draws[PD_MAX_DRAW];
    uint32_t nnopass;  // b266: draws seen outside any open pass (armed frame)
    PdDraw nopass[PD_MAX_NOPASS];
    const void *ser_ptr[PD_MAX_SER];
    int nser;

    // ---- control lists (re-read every 150 ms)
    int nskip;
    uint64_t skip_val[PD_MAX_SKIP];
    uint8_t skip_len[PD_MAX_SKIP];
    int nonly;                     // b133: <base>/onlyfs - keep-list: when set, skip every fs NOT matching an entry
    uint64_t only_val[PD_MAX_SKIP];
    uint8_t only_len[PD_MAX_SKIP];
    int natt;
    uint64_t att_val[PD_MAX_ATTCTL];
    uint8_t att_len[PD_MAX_ATTCTL];
    uint32_t att_mask[PD_MAX_ATTCTL];
    int nctl;  // b267: <base>/drawctl per-pass rules
    PdCtl ctl[PD_MAX_CTL];
    uint64_t lists_poll_ms;

    // ---- b267: live pass tracking (every frame, armed or not) so drawctl "p<id>:..." can tell which pass a draw is in
    uint32_t live_pass;  // number of passes begun this frame; the open pass (if live_open) is live_pass - 1
    int live_open;
    uint32_t live_draw;  // b268: draws counted in the pass that is open right now (0-based ordinal = the dump's per-pass order)
    uint64_t live_frame;
    int live_frame_set;
    uint64_t live_sig;  // content signature of the open pass: pd_att_sig(attachments) + sum pd_mix64(fs of each draw)

    // ---- request polling
    int init_done;
    uint64_t env_frame;  // LARECOMP_PASSDUMP=<frame>
    int env_next;        // LARECOMP_PASSDUMP=next
    uint64_t req_poll_ms;

    char base[1200];     // <data root>/android
} g;

static uint64_t pd_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

// <rt_data_root()>/android, created on first use. NULL before the data root is known.
static const char *pd_base(void) {
    if (!g.base[0]) {
        const char *root = rt_data_root();
        if (!root || !*root) return NULL;
        size_t n = strlen(root);
        while (n > 1 && (root[n - 1] == '/' || root[n - 1] == '\\')) n--;
        snprintf(g.base, sizeof g.base, "%.*s/android", (int)n, root);
        mkdir(g.base, 0755);  // (EEXIST is the normal case; the parent is the app's own files folder)
    }
    return g.base;
}

uint64_t passdbg_key(uint64_t code_addr) {
    if (!code_addr) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)(code_addr + 0x30);
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 0x200; i++) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

static int pd_prefix_match(uint64_t pref, int len, uint64_t key) {
    if (len >= 16) return pref == key;
    if (len <= 0) return 0;
    return (key >> (64 - 4 * len)) == pref;
}

// b267: pass content signature (printed as "sig <hex16>" in index.txt). Order-independent sum of a mix of the pass's
// fs keys plus a hash of its attachments: the same pass drawn again (next frame / next session, same screen) gets the
// same sig, while the pass id is only the frame's ordinal.  Not used for control (drawctl is keyed by p<id>).
static uint64_t pd_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
static uint64_t pd_att_sig(int ncolor, const PassdbgAtt *col, const PassdbgAtt *depth) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < ncolor && i < PD_MAX_ATT; i++) {
        const PassdbgAtt *a = &col[i];
        if (!a->tex && !a->w && !a->h) continue;
        h = (h ^ ((uint64_t)(uint32_t)a->w << 32 | (uint32_t)a->h)) * 1099511628211ull;
        h = (h ^ a->vk) * 1099511628211ull;
    }
    if (depth && depth->tex) h = (h ^ depth->vk) * 1099511628211ull;
    return h;
}

// Split a control file on commas / whitespace; each token is a hex prefix of 1..16 digits.
static int pd_parse_prefixes(char *buf, uint64_t *val, uint8_t *len, int max) {
    int n = 0;
    char *p = buf;
    while (*p && n < max) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        char *start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ',') p++;
        char save = *p;
        *p = 0;
        char *end = NULL;
        unsigned long long v = strtoull(start, &end, 16);
        int digits = end ? (int)(end - start) : 0;
        if (digits > 16) digits = 16;
        if (digits > 0 && end && *end == 0) {
            val[n] = (uint64_t)v;
            len[n] = (uint8_t)digits;
            n++;
        }
        if (save) p++;
    }
    return n;
}

static void pd_reload_lists(void) {
    uint64_t now = pd_now_ms();
    if (g.lists_poll_ms && now - g.lists_poll_ms < 150) return;
    g.lists_poll_ms = now;
    const char *base = pd_base();
    if (!base) return;
    char path[1300];
    char buf[2048];

    snprintf(path, sizeof path, "%s/skipfs", base);
    g.nskip = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        g.nskip = pd_parse_prefixes(buf, g.skip_val, g.skip_len, PD_MAX_SKIP);
    }

    snprintf(path, sizeof path, "%s/onlyfs", base);  // b133: keep-list (draw only fs keys matching an entry)
    g.nonly = 0;
    f = fopen(path, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        g.nonly = pd_parse_prefixes(buf, g.only_val, g.only_len, PD_MAX_SKIP);
    }

    snprintf(path, sizeof path, "%s/attctl", base);
    g.natt = 0;
    f = fopen(path, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        char *p = buf;
        while (*p && g.natt < PD_MAX_ATTCTL) {
            while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
            if (!*p) break;
            char *start = p;
            while (*p && *p != ':' && *p != ',' && !isspace((unsigned char)*p)) p++;
            int len = (int)(p - start);
            if (len > 16) len = 16;
            uint64_t pref = 0;
            for (int i = 0; i < len; i++) {
                char c = start[i];
                if (!isxdigit((unsigned char)c)) { len = 0; break; }
                pref = (pref << 4) | (uint64_t)(isdigit((unsigned char)c) ? c - '0' : (tolower((unsigned char)c) - 'a' + 10));
            }
            uint32_t mask = 0;
            if (*p == ':') {
                p++;
                char *ms = p;
                while (*p && *p != ',' && !isspace((unsigned char)*p)) p++;
                char msave = *p;
                *p = 0;
                mask = (uint32_t)strtoul(ms, NULL, 16);
                if (msave) p++;
            }
            if (len > 0 && mask) {
                g.att_val[g.natt] = pref;
                g.att_len[g.natt] = (uint8_t)len;
                g.att_mask[g.natt] = mask;
                g.natt++;
            }
        }
    }

    // b267: drawctl - "p<id>:<fshexprefix>" (skip that fs in pass <id> only) or "p<id>:*" / "p<id>" (the whole pass)
    // b268: also "p<id>:#<n>" / "p<id>:#<n>-<m>" - skip draw ordinal n (or n..m inclusive) of that pass, whatever fs it is
    snprintf(path, sizeof path, "%s/drawctl", base);
    g.nctl = 0;
    f = fopen(path, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        char *p = buf;
        while (*p && g.nctl < PD_MAX_CTL) {
            while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
            if (!*p) break;
            char *start = p;
            while (*p && !isspace((unsigned char)*p) && *p != ',') p++;
            char save = *p;
            *p = 0;
            if (start[0] == 'p' || start[0] == 'P') {
                char *q = start + 1, *end = NULL;
                unsigned long id = strtoul(q, &end, 10);
                if (end && end > q) {
                    PdCtl c;
                    memset(&c, 0, sizeof c);
                    c.pass = (uint32_t)id;
                    if (*end == 0 || (end[0] == ':' && end[1] == '*' && end[2] == 0)) {
                        c.all = 1;
                        g.ctl[g.nctl++] = c;
                    } else if (end[0] == ':' && end[1] == '#') {  // b268: p<id>:#<n> / p<id>:#<n>-<m> (draw ordinals in the pass)
                        char *q2 = end + 2, *e2 = NULL;
                        unsigned long lo = strtoul(q2, &e2, 10);
                        if (e2 && e2 > q2) {
                            unsigned long hi = lo;
                            int ok = 1;
                            if (*e2 == '-') {
                                char *e3 = NULL;
                                hi = strtoul(e2 + 1, &e3, 10);
                                if (!e3 || e3 == e2 + 1 || *e3) ok = 0;
                            } else if (*e2) ok = 0;
                            if (ok && hi >= lo) {
                                c.kind = 1;
                                c.d_lo = (uint32_t)lo;
                                c.d_hi = (uint32_t)hi;
                                g.ctl[g.nctl++] = c;
                            }
                        }
                    } else if (end[0] == ':') {
                        char *fs = end + 1, *fe = NULL;
                        unsigned long long v = strtoull(fs, &fe, 16);
                        int digits = fe ? (int)(fe - fs) : 0;
                        if (digits > 0 && digits <= 16 && fe && *fe == 0) {
                            c.fs_val = (uint64_t)v;
                            c.fs_len = (uint8_t)digits;
                            g.ctl[g.nctl++] = c;
                        }
                    }
                }
            }
            if (save) p++;
        }
    }
}

bool passdbg_watch(void) {
    pd_reload_lists();
    return g.armed_for != 0 || g.nskip > 0 || g.nonly > 0 || g.natt > 0 || g.nctl > 0;
}

bool passdbg_armed(void) { return g.armed_for != 0; }

bool passdbg_pass_open(void) { return g.cur_open != 0; }

// b267: does a drawctl rule cover this fs in the pass that is open right now?
static int pd_ctl_hit(uint64_t fs_key, uint32_t di) {
    if (!g.nctl || !g.live_open || !g.live_pass) return 0;
    uint32_t id = g.live_pass - 1;
    for (int i = 0; i < g.nctl; i++) {
        const PdCtl *c = &g.ctl[i];
        if (c->pass != id) continue;
        if (c->kind == 1) {  // b268: draw-ordinal rule (p<id>:#<n>[-<m>])
            if (di >= c->d_lo && di <= c->d_hi) return 1;
            continue;
        }
        if (c->all || pd_prefix_match(c->fs_val, c->fs_len, fs_key)) return 1;
    }
    return 0;
}

bool passdbg_skip_fs(uint64_t fs_key) {
    pd_reload_lists();
    uint32_t di = g.live_draw++;  // b268: ordinal of this draw inside the open pass (same order as the armed dump)
    if (pd_ctl_hit(fs_key, di)) return true;
    for (int i = 0; i < g.nskip; i++)
        if (pd_prefix_match(g.skip_val[i], g.skip_len[i], fs_key)) return true;
    if (g.nonly) {  // b133 onlyfs: keep-list -> anything not listed is skipped
        for (int i = 0; i < g.nonly; i++)
            if (pd_prefix_match(g.only_val[i], g.only_len[i], fs_key)) return false;
        return true;
    }
    return false;
}

uint32_t passdbg_att_mask(uint64_t fs_key) {
    pd_reload_lists();
    uint32_t m = 0;
    for (int i = 0; i < g.natt; i++)
        if (pd_prefix_match(g.att_val[i], g.att_len[i], fs_key)) m |= g.att_mask[i];
    return m;
}

static int pd_ser(const void *ptr) {
    if (!ptr) return 0;
    for (int i = 0; i < g.nser; i++)
        if (g.ser_ptr[i] == ptr) return i + 1;
    if (g.nser >= PD_MAX_SER) return 0;
    g.ser_ptr[g.nser] = ptr;
    return ++g.nser;
}

void passdbg_pass_end(void) {
    g.cur_open = 0;
    g.live_open = 0;
}

void passdbg_pass_begin(int ncolor, const PassdbgAtt *col, const PassdbgAtt *depth) {
    if (g.cur_open) passdbg_pass_end();
    // b267: live pass numbering runs every frame (drawctl "p<id>:..." needs the pass a draw is in), armed or not
    uint32_t live_id = g.live_pass++;
    g.live_open = 1;
    g.live_draw = 0;  // b268: draw ordinals restart with every pass
    if (!g.armed_for) return;
    if (g.npass >= PD_MAX_PASS) return;
    PdPass *p = &g.passes[g.npass];
    memset(p, 0, sizeof *p);
    p->id = live_id;
    p->first_draw = g.ndraw;
    if (ncolor < 0) ncolor = 0;
    if (ncolor > PD_MAX_ATT) ncolor = PD_MAX_ATT;
    p->ncolor = ncolor;
    for (int i = 0; i < ncolor; i++) p->col[i] = col[i];
    if (depth && depth->tex) {
        p->has_depth = 1;
        p->depth = *depth;
    }
    g.npass++;
    g.cur_open = 1;
}

void passdbg_draw(uint64_t vs_key, uint64_t fs_key, uint32_t blend, uint32_t cmask, uint32_t count, const PassdbgGeom *geom) {
    if (!g.armed_for) return;
    if (!g.cur_open) {  // b266: no open pass -> no-pass bucket (was dropped)
        if (g.nnopass >= PD_MAX_NOPASS) return;
        PdDraw *d = &g.nopass[g.nnopass++];
        memset(d, 0, sizeof *d);
        d->vs = vs_key;
        d->fs = fs_key;
        d->blend = blend;
        d->cmask = cmask;
        d->count = count;
        if (geom) {
            d->geom = *geom;
            d->has_geom = 1;
        }
        return;
    }
    if (g.ndraw >= PD_MAX_DRAW) return;
    PdDraw *d = &g.draws[g.ndraw++];
    d->vs = vs_key;
    d->fs = fs_key;
    d->blend = blend;
    d->cmask = cmask;
    d->count = count;
    if (geom) {
        d->geom = *geom;
        d->has_geom = 1;
    }
}

static void pd_write_draw(FILE *f, const PdDraw *d) {
    fprintf(f, "  draw: vs %016llx fs %016llx blend 0x%x colour mask 0x%x count %u", (unsigned long long)d->vs,
            (unsigned long long)d->fs, d->blend, d->cmask, d->count);
    if (d->has_geom)
        fprintf(f, " vp %.1f,%.1f,%.1fx%.1f sc %d,%d,%dx%d tgt %ux%u", d->geom.vp_x, d->geom.vp_y, d->geom.vp_w,
                d->geom.vp_h, d->geom.sc_x, d->geom.sc_y, d->geom.sc_w, d->geom.sc_h, d->geom.tgt_w, d->geom.tgt_h);
    fprintf(f, "\n");
}

static void pd_write_index(FILE *f) {
    for (uint32_t pi = 0; pi < g.npass; pi++) {
        const PdPass *p = &g.passes[pi];
        uint32_t last = pi + 1 < g.npass ? g.passes[pi + 1].first_draw : g.ndraw;
        uint32_t nd = last > p->first_draw ? last - p->first_draw : 0;
        // b267: content signature (see pd_mix64 / pd_att_sig): stable across frames/sessions for the same pass content
        uint64_t sig = pd_att_sig(p->ncolor, p->col, p->has_depth ? &p->depth : NULL);
        for (uint32_t di = p->first_draw; di < last; di++) sig += pd_mix64(g.draws[di].fs);
        fprintf(f, "pass %u: %u draws sig %016llx\n", p->id, nd, (unsigned long long)sig);
        for (int i = 0; i < p->ncolor; i++) {
            const PassdbgAtt *a = &p->col[i];
            int ser = pd_ser(a->tex);
            if (!ser && !a->w && !a->h) continue;
            fprintf(f, "  c%d: ser %d %dx%d nvnfmt 0x%x vk %u\n", i, ser, a->w, a->h, a->fmt, a->vk);
        }
        if (p->has_depth)
            fprintf(f, "  depth: ser %d %dx%d vk %u\n", pd_ser(p->depth.tex), p->depth.w, p->depth.h, p->depth.vk);
        for (uint32_t di = p->first_draw; di < last; di++) pd_write_draw(f, &g.draws[di]);
    }
    if (g.nnopass) {  // b266: draws that ran with no open pass (not in BeginPass/EndPass) — listed as the last "pass"
        fprintf(f, "pass %u: %u draws (no-pass)\n", PD_NOPASS_ID, g.nnopass);
        for (uint32_t i = 0; i < g.nnopass; i++) pd_write_draw(f, &g.nopass[i]);
    }
}

static void pd_arm(uint64_t frame) {
    g.armed_for = frame;
    g.cur_open = 0;
    g.npass = 0;
    g.ndraw = 0;
    g.nnopass = 0;
    g.nser = 0;
    fprintf(stderr, "[passdbg] armed for frame %llu\n", (unsigned long long)frame);
}

// b94: the armed frame's passdump directory (same path passdbg_frame_flush() writes index.txt into).
const char *passdbg_dump_dir(char *buf, size_t n) {
    if (!buf || n < 2 || !g.armed_for) return NULL;
    const char *base = pd_base();
    if (!base) return NULL;
    char dir[1300];
    snprintf(dir, sizeof dir, "%s/passdump", base);
    mkdir(dir, 0755);
    snprintf(dir, sizeof dir, "%s/passdump/f%llu", base, (unsigned long long)g.armed_for);
    mkdir(dir, 0755);
    snprintf(buf, n, "%s", dir);
    return buf;
}

int passdbg_cur_id(void) { return g.cur_open && g.npass ? (int)g.npass - 1 : -1; }

void passdbg_frame_flush(uint64_t frame) {
    if (!g.armed_for || g.armed_for != frame) return;
    if (g.cur_open) passdbg_pass_end();
    uint32_t npass = g.npass, ndraw = g.ndraw, nnopass = g.nnopass;
    const char *base = pd_base();
    if (base) {
        char dir[1300], path[1400];
        snprintf(dir, sizeof dir, "%s/passdump", base);
        mkdir(dir, 0755);
        snprintf(dir, sizeof dir, "%s/passdump/f%llu", base, (unsigned long long)frame);
        mkdir(dir, 0755);
        snprintf(path, sizeof path, "%s/passdump/f%llu/index.txt", base, (unsigned long long)frame);
        FILE *f = fopen(path, "wb");
        if (f) {
            pd_write_index(f);
            fclose(f);
        }
        snprintf(path, sizeof path, "%s/botw-native.log", base);
        FILE *lf = fopen(path, "ab");
        if (lf) {
            fprintf(lf, "passdump: frame %llu passes=%u draws=%u\n", (unsigned long long)frame, npass, ndraw);
            if (nnopass) fprintf(lf, "passdbg nopass: frame %llu draws=%u\n", (unsigned long long)frame, nnopass);
            fclose(lf);
        }
        fprintf(stderr, "[passdbg] frame %llu dumped: %u passes, %u draws, %u no-pass\n", (unsigned long long)frame, npass,
                ndraw, nnopass);
    }
    g.armed_for = 0;
    g.cur_open = 0;
    g.npass = 0;
    g.ndraw = 0;
    g.nnopass = 0;
    g.nser = 0;
}

void passdbg_frame_arm_check(uint64_t cur_frame) {
    if (!g.init_done) {
        g.init_done = 1;
        const char *e = getenv("LARECOMP_PASSDUMP");
        if (e && *e) {
            if (!strncmp(e, "next", 4)) g.env_next = 1;
            else g.env_frame = strtoull(e, NULL, 10);
        }
    }
    // b267: a new frame starts its own live pass numbering (drawctl p<id> is the pass ordinal inside one frame)
    if (!g.live_frame_set || g.live_frame != cur_frame) {
        g.live_frame_set = 1;
        g.live_frame = cur_frame;
        g.live_pass = 0;
        g.live_open = 0;
        g.live_draw = 0;  // b268
        g.live_sig = 0;
        g.cur_open = 0;  // (no pass carries over a frame boundary; NVN groups passes by RT run and reopens on the next draw)
    }
    if (g.armed_for) return;
    if (g.env_next) {
        g.env_next = 0;
        pd_arm(cur_frame + 1);
        return;
    }
    if (g.env_frame) {
        if (g.env_frame == cur_frame + 1) {
            g.env_frame = 0;
            pd_arm(cur_frame + 1);
            return;
        }
        if (g.env_frame <= cur_frame) g.env_frame = 0;  // (passed while the game was starting: dropped)
    }
    uint64_t now = pd_now_ms();
    if (g.req_poll_ms && now - g.req_poll_ms < 100) return;
    g.req_poll_ms = now;
    const char *base = pd_base();
    if (!base) return;
    char path[1300];
    snprintf(path, sizeof path, "%s/passdump_req", base);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    (void)n;
    fclose(f);
    remove(path);  // (one request, one dump)
    char *p = buf;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!strncmp(p, "next", 4)) {
        pd_arm(cur_frame + 1);
    } else if (isdigit((unsigned char)*p)) {
        uint64_t want = strtoull(p, NULL, 10);
        if (want == cur_frame + 1) pd_arm(want);
        else if (want > cur_frame + 1) g.env_frame = want;
    }
}