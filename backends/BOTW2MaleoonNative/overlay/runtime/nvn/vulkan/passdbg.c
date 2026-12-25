// Pass debugger, runtime side (both backends: legacy NVN exec.c and MLN mln_vk.c). The PC tool tools/pass_debugger.py
// reads the dump and writes the control files; everything here works on the app's sandbox files folder:
//
//   <rt_data_root()>/android/skipfs         comma-separated fs key prefixes (hex, normally the first 8 of 16 digits):
//                                           draws of those fragment shaders are not drawn (hot reload)
//   <rt_data_root()>/android/attctl         "prefix:hexmask,..." bit0=c0 ..: those draws' pipelines get colorWriteMask 0
//                                           on the listed attachments (hot reload; MLN: separate pipeline variant,
//                                           NVN: pipeline key changed and rebuilt)
//   <rt_data_root()>/android/passdump_req   "next" (or a frame number): dump that frame's passes
//   <rt_data_root()>/android/passdump/f<N>/index.txt   the dump listed in pass order
//   <rt_data_root()>/android/botw-native.log           "passdump: frame <N> ..." appended per dump (the tool finds
//                                                      the newest frame there)
//   env LARECOMP_PASSDUMP=<frame>|next     the same request without a file
//
// index.txt format (what pass_debugger.py's regexes expect):
//   pass <id>: <draws> draws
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

static struct {
    // ---- armed recording
    uint64_t armed_for;  // frame number this recording belongs to; 0 = not armed
    int cur_open;        // a pass is open
    uint32_t npass, ndraw;
    PdPass passes[PD_MAX_PASS];
    PdDraw draws[PD_MAX_DRAW];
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
    uint64_t lists_poll_ms;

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
}

bool passdbg_watch(void) {
    pd_reload_lists();
    return g.armed_for != 0 || g.nskip > 0 || g.nonly > 0 || g.natt > 0;
}

bool passdbg_armed(void) { return g.armed_for != 0; }

bool passdbg_pass_open(void) { return g.cur_open != 0; }

bool passdbg_skip_fs(uint64_t fs_key) {
    pd_reload_lists();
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
}

void passdbg_pass_begin(int ncolor, const PassdbgAtt *col, const PassdbgAtt *depth) {
    if (!g.armed_for) return;
    if (g.cur_open) passdbg_pass_end();
    if (g.npass >= PD_MAX_PASS) return;
    PdPass *p = &g.passes[g.npass];
    memset(p, 0, sizeof *p);
    p->id = g.npass;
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
    if (!g.armed_for || !g.cur_open || g.ndraw >= PD_MAX_DRAW) return;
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

static void pd_write_index(FILE *f) {
    for (uint32_t pi = 0; pi < g.npass; pi++) {
        const PdPass *p = &g.passes[pi];
        uint32_t last = pi + 1 < g.npass ? g.passes[pi + 1].first_draw : g.ndraw;
        uint32_t nd = last > p->first_draw ? last - p->first_draw : 0;
        fprintf(f, "pass %u: %u draws\n", p->id, nd);
        for (int i = 0; i < p->ncolor; i++) {
            const PassdbgAtt *a = &p->col[i];
            int ser = pd_ser(a->tex);
            if (!ser && !a->w && !a->h) continue;
            fprintf(f, "  c%d: ser %d %dx%d nvnfmt 0x%x vk %u\n", i, ser, a->w, a->h, a->fmt, a->vk);
        }
        if (p->has_depth)
            fprintf(f, "  depth: ser %d %dx%d vk %u\n", pd_ser(p->depth.tex), p->depth.w, p->depth.h, p->depth.vk);
        for (uint32_t di = p->first_draw; di < last; di++) {
            const PdDraw *d = &g.draws[di];
            fprintf(f, "  draw: vs %016llx fs %016llx blend 0x%x colour mask 0x%x count %u",
                    (unsigned long long)d->vs, (unsigned long long)d->fs, d->blend, d->cmask, d->count);
            if (d->has_geom)
                fprintf(f, " vp %.1f,%.1f,%.1fx%.1f sc %d,%d,%dx%d tgt %ux%u", d->geom.vp_x, d->geom.vp_y, d->geom.vp_w,
                        d->geom.vp_h, d->geom.sc_x, d->geom.sc_y, d->geom.sc_w, d->geom.sc_h, d->geom.tgt_w, d->geom.tgt_h);
            fprintf(f, "\n");
        }
    }
}

static void pd_arm(uint64_t frame) {
    g.armed_for = frame;
    g.cur_open = 0;
    g.npass = 0;
    g.ndraw = 0;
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
    uint32_t npass = g.npass, ndraw = g.ndraw;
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
            fclose(lf);
        }
        fprintf(stderr, "[passdbg] frame %llu dumped: %u passes, %u draws\n", (unsigned long long)frame, npass, ndraw);
    }
    g.armed_for = 0;
    g.cur_open = 0;
    g.npass = 0;
    g.ndraw = 0;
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