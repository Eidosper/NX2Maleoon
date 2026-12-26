// MLN Vulkan emission layer (M2-c part B): implements MlnLowerHooks with real Vulkan calls on the shared device.
//
// b51: first complete emission pass.  Everything legacy's single-target Vulkan path does for fixed function is done
// here in MLN's own terms (MLN state is NVN-semantic; the conversions happen here, never in the shim):
//   - guest buffers (UBOs, SSBOs, vertex/index buffers) are snapshotted into per-submission transient memory
//     (vk_transient_copy) -- the Maleoon "copy mode" cannot wrap guest memory in a VkBuffer (vk_guest_span fails);
//     snapshots are cached per (addr, size, submission) and invalidated when UpdateUniform rewrites the range.
//   - textures are uploaded once from the guest storage (linear stride rows or Tegra block-linear GOs, level 0, all
//     layers; block-compressed / RGB8 / depth textures are not uploaded yet), then owned by the GPU.
//   - fixed-function enums are mapped NVN -> Vulkan exactly like legacy's tables (upstream/runtime/nvn/vulkan/exec.c).
//   - all images live in VK_IMAGE_LAYOUT_GENERAL (classic render passes on Maleoon, rpcompat.c), with a full barrier
//     after each pass; present hands the image over from GENERAL.
//   - samplers are real VkSamplers built from MlnSampler (legacy make_sampler semantics), cached by value.
//   - viewport uses legacy's y-down convention (y + h, negative height); scissor is clamped to the pass area.
#include "mln_vk.h"
#include "mln_lower.h"
#include "mln_shader.h"
#include "../vulkan/passdbg.h"  // (pass debugger: passdump / skipfs / attctl; passdbg.c)
#include "../vulkan/nvn_probe.h"  // (LARECOMP_PROBE=1: game-visible event probe, shared with the NVN path)
#include "../vulkan/vk.h"
#include "../vulkan/shaders.h"
#include "../maxwell/shader.h"
#include "../tegra.h"

extern MlnTexture *mlnShimTextureOf(uint64_t guest);  // (mln_shim_more.c: guest texture handle -> MLN texture)
extern uint32_t mlnShimWindowOrigin(void);            // (mln_shim.c: nvnDeviceSetWindowOriginMode value)
extern uint32_t mlnShimDepthMode(void);               // (mln_shim.c: nvnDeviceSetDepthMode value)

#include <math.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// b107: BC textures on a GPU without BC (this Maleoon: [vk-cap] ... BC 0 ASTC 1 - textureCompressionBC is false).
// b72 uploaded the BC blocks as-is into a BC-format image ("the device samples BC natively"); that was wrong here:
// BC4 blocks came out as noise (the title's 512x512 BC4 swirl and 8x8 BC4 masks were the whole "花屏": grey stair
// blocks + speckled bands).  Now decoded on the CPU at upload with the same bcdec legacy's textures.c uses:
// BC4 -> R8, BC5 -> RG8, BC1/2/3/7 -> RGBA8, BC6H -> RGBA16F.
#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#define BCDEC_BC4BC5_PRECISE
#include "bcdec.h"

// b71: the process's resident set, MB (present log line): one number to follow the loading phase's memory growth from
// the log (the MLN path keeps every VkImage it made, so a growing rss through a load is expected; a runaway one says
// where to look).
static unsigned mln_rss_mb(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long sz = 0, res = 0;
    int n = fscanf(f, "%lu %lu", &sz, &res);
    fclose(f);
    if (n < 2) return 0;
    long pg = sysconf(_SC_PAGESIZE);
    if (pg <= 0) pg = 4096;
    return (unsigned)(res * (unsigned long)pg / (1024u * 1024u));
}

static int g_on = -1;
static int g_logged;
static uint32_t g_missing, g_hook_begin, g_hook_end, g_hook_clear, g_hook_draw, g_hook_dispatch, g_hook_uniform, g_hook_counter, g_hook_barrier;
// b77: where g_missing comes from (present log field "ms{...}", same order as the enum)
enum { MS_BR_CTX, MS_BR_NOIMG, MS_BR_NODEPTH, MS_BR_NOSIZE, MS_BR_BEGIN, MS_CLR_NOREND, MS_CLR_DS, MS_CLRTEX,
       MS_DESC_ALLOC, MS_DRAW_CTX, MS_DRAW_NOREND, MS_DRAW_NOSHD, MS_DRAW_NOPAIR, MS_DRAW_NOPIPE, MS_DRAW_IB,
       MS_DISPATCH, MS_N };
static uint32_t g_miss_src[MS_N];
#define MISS(site) do { g_missing++; g_miss_src[site]++; } while (0)
static uint32_t g_desc_fix, g_desc_miss;
static uint32_t g_ra_w, g_ra_h, g_ra_ncolor;
static VkFormat g_ra_cf[MLN_MAX_COLOR_ATTACH];  // b67: the view formats of the pass actually begun (UNDEFINED = no view)
static VkFormat g_ra_dsf;
static uint32_t g_ra_cmask;                    // b67: slots with a view
static VkImageAspectFlags g_ra_depth_asp;
// b94 (pass debugger, passdump frame): the open pass's primary colour target, kept for the pass-end PNG dump
// (passdump/f<frame>/p<id>.png, same pass ids as index.txt) so an NVN dump and an MLN dump can be compared per pass.
static VkImage g_pd_img;
static VkFormat g_pd_fmt;
static uint32_t g_pd_w, g_pd_h;
static int g_pd_id = -1;
static uint32_t g_tex_new, g_tex_uploads, g_tex_skip_comp, g_tex_skip_fmt, g_tex_skip_size, g_tex_upload_fail;
static uint32_t g_tex_bc;  // b107: BC textures created (CPU-decoded at upload)
static uint32_t g_bcdecodes;
static int g_rtv_probe;    // b108: temporary diagnostic (first 40 passes' color0 view: has_view / setmask / format)

// b150 probe (diagnostics only): how the game uses NVN texture views on render targets and array textures.
//   rtview#N  : one line per new render-target signature (first 40) - formats, layers, view setmask / layer range / level
//   rtstats   : running counters printed with the present line (layer views, level views, duplicate slots, array texs)
//   arrtex#N  : first 40 array textures created (format / size / layers / target)
//   texskip*  : the textures vk_tex_upload_now skips as too big / zero size (with sizes)
static uint32_t g_prt_calls, g_prt_arr, g_prt_layer, g_prt_layernz, g_prt_lvl, g_prt_dup, g_prt_darr, g_prt_dlayer, g_prt_dlvl,
    g_prt_txbv;
static uint32_t g_prt_hash[64];
static int g_prt_nseen;
static uint32_t g_arrtex_n, g_arrtex_log, g_texskip_log;

static uint32_t g_tex3d_n, g_tex3d_log;  // b153 probe: 3D textures created
// b154 probes (diagnostics only):
//   txview-nz#N : sampled texture views that really restrict something (layer range != full / level range != full / 3D)
//                 - the b150 txbindview count lumped in setmask-only binds (sm=0x3f with layer 0..0 = whole texture)
//   txv_type[i] : sampled binds by shader-declared texture type (TEXTYPE_*, 8 = other)
//   dupDraws    : draws inside passes that bind the same guest texture in two colour slots: was the first slot (pri),
//                 the repeat slot (sec), both, or neither actually written by the draw's channel mask?
static uint32_t g_txv_nz, g_txv_lrest, g_txv_vrest, g_txv_type[9];
static uint8_t g_dup_of[8];  // slot -> earlier slot index + 1 that it repeats (0 = not a repeat)
static uint32_t g_dup_draws, g_dup_d_both, g_dup_d_pri, g_dup_d_sec, g_dup_d_none, g_dup_d_log, g_dup_passes;
// b155: the same-texture test above lumps in multi-view passes (the 8x8x8 LUT: 8 slices of one 3D texture; cube faces).
// The aliasing case NVN's pass_dup_null cares about is the SAME image view in two colour slots - count those separately.
static uint8_t g_dup_sv[8];  // slot -> earlier slot+1 with an identical VkImageView
static uint32_t g_sv_passes, g_sv_draws, g_sv_both, g_sv_pri, g_sv_sec, g_sv_none, g_sv_log;
static void prt_probe(const MlnRenderTargets *rt, uint32_t nc) {
    g_prt_calls++;
    uint32_t h = 2166136261u;
    int dup = 0;
    for (uint32_t i = 0; i < nc; i++) {
        const MlnTexture *mt = rt->color[i];
        if (!mt) continue;
        if (mt->layers > 1) g_prt_arr++;
        for (uint32_t j = 0; j < i; j++)
            if (rt->color[j] == mt) dup = 1;
        uint32_t sm = rt->color_has_view[i] ? rt->color_view[i].setmask : 0;
        if (sm & 2) { g_prt_layer++; if (rt->color_view[i].layer_min || rt->color_view[i].layer_max) g_prt_layernz++; }
        if (sm & 1) g_prt_lvl++;
        uint32_t v[8] = {(uint32_t)mt->format, (uint32_t)mt->layers, (uint32_t)mt->width, (uint32_t)mt->height, sm,
                         (uint32_t)rt->color_view[i].layer_min, (uint32_t)rt->color_view[i].layer_max,
                         (uint32_t)rt->color_view[i].level_min};
        for (int k = 0; k < 8; k++) h = (h ^ v[k]) * 16777619u;
    }
    if (dup) g_prt_dup++;
    if (rt->depth) {
        if (rt->depth->layers > 1) g_prt_darr++;
        uint32_t sm = rt->depth_has_view ? rt->depth_view.setmask : 0;
        if (sm & 2) g_prt_dlayer++;
        if (sm & 1) g_prt_dlvl++;
        uint32_t v[6] = {(uint32_t)rt->depth->format, ((uint32_t)rt->depth->width << 16) | ((uint32_t)rt->depth->height & 0xffff),
                         (uint32_t)rt->depth->layers, sm, (uint32_t)rt->depth_view.layer_min, (uint32_t)rt->depth_view.layer_max};
        for (int k = 0; k < 6; k++) h = (h ^ v[k]) * 16777619u;
    } else {
        h = (h ^ 0xdeadbeefu) * 16777619u;
    }
    for (int i = 0; i < g_prt_nseen; i++)
        if (g_prt_hash[i] == h) return;
    if (g_prt_nseen >= 40) return;
    g_prt_hash[g_prt_nseen++] = h;
    char b[900];
    int w = snprintf(b, sizeof b, "[mln] rtview#%d %ux%u nc=%u", g_prt_nseen, nc ? (unsigned)rt->color[0]->width : 0u,
                     nc ? (unsigned)rt->color[0]->height : 0u, nc);
    for (uint32_t i = 0; i < nc && (size_t)w < sizeof b - 64; i++) {
        const MlnTexture *mt = rt->color[i];
        if (!mt) { w += snprintf(b + w, sizeof b - (size_t)w, " c%u=none", i); continue; }
        w += snprintf(b + w, sizeof b - (size_t)w, " c%u:%x/%ux%uL%u/sm%x/%d..%d@%d/%x", i, mt->format, (unsigned)mt->width,
                      (unsigned)mt->height, (unsigned)mt->layers, rt->color_has_view[i] ? rt->color_view[i].setmask : 0u,
                      (int)rt->color_view[i].layer_min, (int)rt->color_view[i].layer_max, (int)rt->color_view[i].level_min,
                      rt->color_has_view[i] ? rt->color_view[i].format : 0u);
    }
    if ((size_t)w < sizeof b - 64)
        w += snprintf(b + w, sizeof b - (size_t)w, " d=%x/%ux%uL%u/sm%x/%d..%d",
                      rt->depth ? rt->depth->format : 0u, rt->depth ? (unsigned)rt->depth->width : 0u,
                      rt->depth ? (unsigned)rt->depth->height : 0u, rt->depth ? (unsigned)rt->depth->layers : 0u,
                      rt->depth_has_view ? rt->depth_view.setmask : 0u, (int)rt->depth_view.layer_min,
                      (int)rt->depth_view.layer_max);
    if (dup) snprintf(b + (w < (int)sizeof b ? w : (int)sizeof b - 1), sizeof b - (size_t)(w < (int)sizeof b ? w : (int)sizeof b - 1), " DUP");
    LOG("%s\n", b);
}
static uint32_t g_vb_copies, g_ib_copies, g_ib_u8, g_span_new, g_span_hit;
static uint32_t g_partial_clears, g_gmem_pairs, g_pipe_fail_logged, g_shader_missing;
static uint32_t g_clr_sub;  // b73: clears that did not cover the whole target (scissor-limited), i.e. clears the guest scissor restricts
static uint32_t g_noview_logged;  // b67: diagnostics for passes whose color slot has no view
// b67 crash bisect knobs (env, read once): LARECOMP_MLN_NODRAW=1 skips every draw's vkCmdDraw*; LARECOMP_MLN_NOCLR=1
// skips every vkCmdClearAttachments.  Lets a single build tell passes/clears apart from draws when the GPU faults.
static int env_flag(const char *name) {
    const char *e = getenv(name);
    return e && *e && strcmp(e, "0") != 0;
}
static int mln_nodraw(void) { static int v = -1; if (v < 0) v = env_flag("LARECOMP_MLN_NODRAW"); return v; }
static int mln_noclr(void) { static int v = -1; if (v < 0) v = env_flag("LARECOMP_MLN_NOCLR"); return v; }
// b68: per-frame draw-index range bisect (LARECOMP_MLN_DRAWMIN=<n> LARECOMP_MLN_DRAWMAX=<n>): only draws whose index in
// the current submission (vk_pending_seq) is in [min, max) reach vkCmdDraw*; the index counts every hooked draw so a run
// with a different range still lines up with the same draws.
// b69: LARECOMP_MLN_DRAWLOG=<frames>: print the first 48 hooked draws of up to <frames> "heavy" frames (a frame that
// follows a frame with >= 1500 draws: the loading / world frames; b70: was 200 which only caught title frames).
static int g_dlog = -2;
static uint64_t g_dlog_seq;
static uint32_t g_dlog_idx, g_dlog_cnt, g_dlog_frames;
static int g_dlog_heavy;
static void dlog_format(char *o, size_t n, uint32_t idx, const MlnLowerDraw *d, const MlnLowerState *st) {
    const MlnPipeKey *k = d->key;
    int w = snprintf(o, n, "i=%u %s it=%u n=%u inst=%u fv=%u fi=%u vo=%d bi=%u topo=%u nc=%u df=%u dt=%u dw=%u dfn=%u cull=%u ff=%u poly=%u be=%x wm=%x na=%u ns=%u",
        idx, d->indexed ? "idx" : "nod", d->index_type, d->indexed ? d->index_count : d->vertex_count, d->instance_count,
        d->first_vertex, d->first_index, d->vertex_offset, d->base_instance, k->topology, k->color_count, k->depth_format,
        k->depth_test, k->depth_write, k->depth_func, k->cull, k->front_face, k->poly_mode, k->blend_enable_mask, k->write_mask[0],
        k->attrib_count, k->stream_count);
    if (w < 0) return;
    for (uint32_t i = 0; i < k->stream_count && i < 4 && (size_t)w < n; i++)
        w += snprintf(o + w, n - (size_t)w, " s%u=%u/%u", i, k->stream_stride[i], k->stream_divisor[i]);
    if ((size_t)w < n) w += snprintf(o + w, n - (size_t)w, " at=");
    for (uint32_t i = 0; i < k->attrib_count && i < 8 && (size_t)w < n; i++)
        w += snprintf(o + w, n - (size_t)w, "%s%x@%d", i ? "," : "", k->attrib_format[i], k->attrib_offset[i]);
    if (w < 0 || (size_t)w >= n) return;
    {   // b129: vs/fs key8 (same FNV as LARECOMP_MLN_GLSLDBG / DUMPFS) + the draw's cb6 bind (addr/size)
        uint32_t vk8 = 0, fk8 = 0;
        const MlnProgram *pr = st->program;
        if (pr) {
            for (int i = 0; i < MLN_MAX_SHADER_STAGES; i++) {
                if (!(pr->stage_mask & (1u << i)) || !pr->stages[i].code_addr) continue;
                if (pr->stages[i].stage == 0) vk8 = (uint32_t)(passdbg_key(pr->stages[i].code_addr) >> 32);
                else if (pr->stages[i].stage == 1) fk8 = (uint32_t)(passdbg_key(pr->stages[i].code_addr) >> 32);
            }
        }
        const MlnLowerBufBind *b6 = &st->uni[0][3];
        w += snprintf(o + w, n - (size_t)w, " vk=%08x fk=%08x cb6=%llx/%u", vk8, fk8, (unsigned long long)(b6->valid ? b6->addr : 0),
                      b6->valid ? b6->size : 0);
    }
    if (w < 0 || (size_t)w >= n) return;
    w += snprintf(o + w, n - (size_t)w, " vb0=%llx/%u/%u vp=%d,%d,%d,%d sc=%d,%d,%d,%d P=%ux%u cm=%x",
        (unsigned long long)st->vb[0].addr, st->vb[0].size, st->vb[0].stride,
        (int)st->vp_x, (int)st->vp_y, (int)st->vp_w, (int)st->vp_h, st->sc_x, st->sc_y, st->sc_w, st->sc_h,
        g_ra_w, g_ra_h, g_ra_cmask);
    if (w < 0 || (size_t)w >= n) return;
    // b75 diagnostics: blend factors of target 0 + the fragment stage's first bound textures (fmt / size / levels)
    w += snprintf(o + w, n - (size_t)w, " bl=%u:%u/%u/%u/%u/%u/%u ws=%x,%x,%x,%x",
        k->logic_op, k->blend[0].src_c, k->blend[0].dst_c, k->blend[0].src_a, k->blend[0].dst_a,
        k->blend[0].op_c, k->blend[0].op_a, k->write_mask[0], k->write_mask[1], k->write_mask[2], k->write_mask[3]);
    for (int q = 0; q < 4 && (size_t)w < n; q++) {
        const MlnLowerTexBind *tb = &st->tex[1][q];  // (fragment stage slot; st_slot(1) == 1)
        if (!tb->valid || !tb->texture) continue;
        const MlnTexture *mt = tb->texture;
        w += snprintf(o + w, n - (size_t)w, " t%d=%x/%x/%dx%d/L%d", q, tb->handle, (unsigned)mt->format,
            (int)mt->width, (int)mt->height, (int)mt->levels);
    }
}
// b120: LARECOMP_MLN_DLOGALL=<min>-<max>:<submits>[:<maxdraws>]
//   For submissions whose draw count lies in [min,max] (e.g. 200-230 = the save screen's 211), log every draw (up to
//   <maxdraws>, default 256) for up to <submits> such submissions.  The seq-based paths above never fire on the MLN
//   path (submit_seq only advances in legacy exec.c), so this one filters by draw count instead.
static char g_la_buf[4096 * 1024];
static size_t g_la_len;
static uint32_t g_la_draws;
static int g_la_min = -2, g_la_max, g_la_left, g_la_maxd;
static char g_la_vk[32];  // b130: LARECOMP_MLN_DLOGVK=<vk8>: only dump submissions whose buffered draws contain "vk=<vk8>"
static void la_init(void) {
    g_la_min = -1; g_la_max = 0; g_la_left = 0; g_la_maxd = 256;
    g_la_vk[0] = 0;
    const char *e = getenv("LARECOMP_MLN_DLOGALL");
    if (!e || !*e) return;
    int mn = 0, mx = 0, lf = 1, md = 256;
    if (sscanf(e, "%d-%d:%d:%d", &mn, &mx, &lf, &md) < 2) return;
    g_la_min = mn; g_la_max = mx; g_la_left = lf; g_la_maxd = md;
    const char *vk = getenv("LARECOMP_MLN_DLOGVK");
    if (vk && *vk) snprintf(g_la_vk, sizeof g_la_vk, "vk=%s", vk);
}
static void la_submit_begin(void) { if (g_la_min == -2) la_init(); g_la_len = 0; g_la_draws = 0; }
static void la_submit_end(void) {
    if (g_la_min < 0 || g_la_left <= 0) return;
    if ((int)g_la_draws >= g_la_min && (int)g_la_draws <= g_la_max && (!g_la_vk[0] || (g_la_len && strstr(g_la_buf, g_la_vk)))) {
        g_la_left--;
        LOG("[mln] dllall draws=%u len=%u\n", g_la_draws, (unsigned)g_la_len);
        char *p = g_la_buf, *end = g_la_buf + g_la_len;
        while (p < end) {
            char *nl = memchr(p, '\n', (size_t)(end - p));
            if (!nl) break;
            *nl = 0;
            LOG("[mln] dll %s\n", p);
            p = nl + 1;
        }
        g_la_len = 0;
    }
}
static void draw_log_hook(const MlnLowerDraw *d, const MlnLowerState *st) {
    if (g_la_min == -2) la_init();
    if (g_la_min >= 0 && g_la_left > 0 && d && d->key && st) {
        uint32_t i = g_la_draws;
        if (i < (uint32_t)g_la_maxd) {
            char b[768];
            dlog_format(b, sizeof b, i, d, st);
            size_t l = strlen(b);
            if (g_la_len + l + 48 < sizeof g_la_buf)
                g_la_len += (size_t)snprintf(g_la_buf + g_la_len, sizeof g_la_buf - g_la_len, "  [%u] %s\n", i, b);
        }
    }
    g_la_draws++;
    if (g_dlog == -2) { const char *e = getenv("LARECOMP_MLN_DRAWLOG"); g_dlog = e && *e ? atoi(e) : 0; }
    if (g_dlog <= 0) return;
    uint64_t seq = vk_pending_seq();
    // b75: LARECOMP_MLN_DLOGLIGHT=<from>:<count>: log up to <count> light submissions (<= 200 draws: title / menu frames)
    // from submission seq >= from (log tag "dll": every draw, first 64)
    static long g_ll_from = -1;
    static int g_ll_max, g_ll_n, g_ll_on;
    if (g_ll_from < 0) {
        g_ll_from = 0x7fffffffL;
        const char *e = getenv("LARECOMP_MLN_DLOGLIGHT");
        if (e && *e) { long f = atol(e); const char *c = strchr(e, ':'); g_ll_from = f; g_ll_max = c ? atoi(c + 1) : 8; }
    }
    if (seq != g_dlog_seq) {
        g_dlog_heavy = g_dlog_cnt >= 1500 && g_dlog_frames < (uint32_t)g_dlog;
        if (g_dlog_heavy) g_dlog_frames++;
        g_ll_on = g_dlog_cnt <= 200 && (long)seq >= g_ll_from && g_ll_n < g_ll_max;
        if (g_ll_on) g_ll_n++;
        g_dlog_seq = seq; g_dlog_idx = 0; g_dlog_cnt = 0;
    }
    uint32_t idx = g_dlog_idx++;
    g_dlog_cnt++;
    if (g_dlog_heavy && idx < 48 && d && d->key && st) {
        char b[512];
        dlog_format(b, sizeof b, idx, d, st);
        LOG("[mln] dl %s\n", b);
    }
    if (g_ll_on && idx < 256 && d && d->key && st) {
        char b[768];
        dlog_format(b, sizeof b, idx, d, st);
        LOG("[mln] dll #%llu %s\n", (unsigned long long)seq, b);
    }
}
static int g_dsel_min = -2, g_dsel_max = -2;
static uint64_t g_dsel_seq;
static uint32_t g_dsel_idx;
static int draw_sel_skip(void) {
    if (g_dsel_min == -2) {
        const char *a = getenv("LARECOMP_MLN_DRAWMIN"), *b = getenv("LARECOMP_MLN_DRAWMAX");
        g_dsel_min = (a && *a) ? atoi(a) : -1;
        g_dsel_max = (b && *b) ? atoi(b) : -1;
    }
    if (g_dsel_min < 0 && g_dsel_max < 0) return 0;
    uint64_t seq = vk_pending_seq();
    if (seq != g_dsel_seq) { g_dsel_seq = seq; g_dsel_idx = 0; }
    uint32_t i = g_dsel_idx++;
    if (g_dsel_min >= 0 && (int)i < g_dsel_min) return 1;
    if (g_dsel_max >= 0 && (int)i >= g_dsel_max) return 1;
    return 0;
}
// ---- emission ring (P0): last 256 events sent towards the GPU, dumped when the device is lost
static uint8_t g_ring_kind[256];
static uint32_t g_ring_x[256], g_ring_y[256];
static uint64_t g_ring_v[256], g_ring_h[256];
static uint32_t g_ring_n;
static void ring_push(uint8_t kind, uint32_t x, uint32_t y, uint64_t v, uint64_t h) {
    uint32_t i = g_ring_n++ & 255u;
    g_ring_kind[i] = kind; g_ring_x[i] = x; g_ring_y[i] = y; g_ring_v[i] = v; g_ring_h[i] = h;
}
static MlnLowerer g_low;
static int g_low_init;

static int vk_on(void) {
    if (g_on < 0) {
        const char *e = getenv("LARECOMP_MLN_VK");
        g_on = (e && *e && strcmp(e, "0") != 0);
    }
    return g_on;
}

// b51 crash bisect: LARECOMP_MLN_VKDBG=1 logs the first 400 emission steps in order; b54: also keeps this thread's
// last step in a buffer that rt_fatal_trace prints (a crash inside the driver names the step that was running).
static int g_vkdbg = -1;
static uint32_t g_vkdbg_n;
static __thread char t_last_vdbg[512];
const char *mlnVkLastDbg(void) { return t_last_vdbg; }
#define VDBG(...)                                                                                \
    do {                                                                                         \
        if (g_vkdbg < 0) {                                                                       \
            const char *e_ = getenv("LARECOMP_MLN_VKDBG");                                       \
            g_vkdbg = e_ && *e_ && strcmp(e_, "0") != 0;                                         \
        }                                                                                        \
        if (g_vkdbg) {                                                                           \
            snprintf(t_last_vdbg, sizeof t_last_vdbg, __VA_ARGS__);                              \
            if (g_vkdbg_n < 400) {                                                               \
                g_vkdbg_n++;                                                                     \
                LOG("[vkdbg] " __VA_ARGS__);                                                     \
            }                                                                                    \
        }                                                                                        \
    } while (0)

static bool have_device(void) { return g_vk.dev != VK_NULL_HANDLE; }

// ================================================================ transient snapshots of guest memory
// A per-submission cache of guest-range copies.  Keyed by (addr, size); the submission sequence number (vk_pending_seq)
// and the epoch bumped by UpdateUniform invalidate entries.  Replaced entries simply allocate a fresh span: draws
// recorded earlier keep referencing the old copy (correct: they saw the old bytes).
#define SPAN_SLOTS 8192
typedef struct MlnSpanEnt {
    uint64_t addr;
    uint32_t size;
    uint32_t epoch;
    VkSpan sp;
    uint8_t used;
} MlnSpanEnt;
static MlnSpanEnt g_span[SPAN_SLOTS];
static uint32_t g_span_epoch = 1;
static uint64_t g_span_seq;

static void span_sync_seq(void) {
    uint64_t s = vk_pending_seq();
    if (s != g_span_seq) { g_span_seq = s; g_span_epoch++; }
}

static void span_invalidate(uint64_t dst, uint32_t size) {
    if (!dst || !size) return;
    uint64_t lo = dst, hi = dst + size;
    for (uint32_t i = 0; i < SPAN_SLOTS; i++) {
        MlnSpanEnt *e = &g_span[i];
        if (!e->used || e->epoch != g_span_epoch) continue;
        uint64_t elo = e->addr, ehi = e->addr + e->size;
        if (elo < hi && lo < ehi) e->used = 0;
    }
}

static int g_span_nocache = -1;  // b131: LARECOMP_MLN_NOSPAN=1 -> never reuse a snapshot (fresh copy every call)
static VkSpan span_copy(uint64_t addr, uint32_t size, uint32_t align) {
    if (!addr) return (VkSpan){0};
    if (!size) size = 16;
    if (size > (48u << 20)) size = 48u << 20;
    span_sync_seq();
    if (g_span_nocache < 0) { const char *e = getenv("LARECOMP_MLN_NOSPAN"); g_span_nocache = e && *e && atoi(e) != 0; }
    if (g_span_nocache) { g_span_new++; return vk_transient_copy((const void *)(uintptr_t)addr, size, align); }
    uint32_t h = (uint32_t)(((addr >> 4) ^ ((uint64_t)size * 2654435761u)) * 2654435761u) & (SPAN_SLOTS - 1);
    for (uint32_t i = 0; i < 24; i++) {
        MlnSpanEnt *e = &g_span[(h + i) & (SPAN_SLOTS - 1)];
        if (e->used && e->epoch == g_span_epoch && e->addr == addr && e->size == size) { g_span_hit++; return e->sp; }
        if (!e->used || e->epoch != g_span_epoch) {
            VkSpan sp = vk_transient_copy((const void *)(uintptr_t)addr, size, align);
            if (!sp.buf) return sp;
            e->used = 1; e->addr = addr; e->size = size; e->epoch = g_span_epoch; e->sp = sp;
            g_span_new++;
            return sp;
        }
    }
    g_span_new++;
    return vk_transient_copy((const void *)(uintptr_t)addr, size, align);
}

// static zero / identity uniform blocks, cached per epoch
static VkSpan g_zero_span[2];  // [0]: 1 KB zeros for rscale-like scratch, [1]: 64 KB zeros (gmem stand-ins)
static uint32_t g_zero_epoch[2];
static VkSpan zero_span(int which) {
    span_sync_seq();
    uint32_t sz = which ? (64u << 10) : 2048;
    if (g_zero_span[which].buf && g_zero_epoch[which] == g_span_epoch) return g_zero_span[which];
    VkSpan sp = vk_transient(sz, 256);
    if (sp.ptr) memset(sp.ptr, 0, sz);
    g_zero_span[which] = sp; g_zero_epoch[which] = g_span_epoch;
    return sp;
}
static VkSpan rscale_identity_span(void) {
    span_sync_seq();
    static VkSpan s; static uint32_t se;
    if (s.buf && se == g_span_epoch) return s;
    VkSpan sp = vk_transient(66 * 16, 256);
    if (sp.ptr) {
        float *f = (float *)sp.ptr;
        memset(f, 0, 66 * 16);
        f[0] = 1.0f; f[1] = 1.0f;  // rscale[0].xy = render target scale (1: unchanged)
        for (int i = 0; i < 64; i++) { f[(1 + i) * 4 + 0] = 1.0f; f[(1 + i) * 4 + 1] = 1.0f; }  // per-texture scales
    }
    s = sp; se = g_span_epoch;
    return sp;
}

// ================================================================ texture image cache
// b152: a 2D view of one (mip level, array layer) for render targets bound through a view that selects a layer / level.
typedef struct MlnVkSlice { VkImageView v; uint32_t lv, ly; VkFormat fmt; } MlnVkSlice;
typedef struct MlnVkTex {
    MlnTexture *src;
    VkImage img;
    VmaAllocation alloc;
    VkImageView view;
    uint32_t w, h, layers, levels;
    uint32_t d3;            // b153: depth slices of a 3D texture (NVN target 2); 1 for everything else
    uint8_t is3d;
    VkFormat fmt;
    // b107: source was a BC format (fmt is the decoded plain format, bc_bpp bytes per texel); src_fmt = the BC format
    VkFormat src_fmt;
    uint32_t bc_bpp;
    uint8_t depth, stencil;
    uint8_t has_content;    // uploaded from guest memory or rendered into
    uint8_t upload_tried, upload_pending;
    // b76: NVN texture component swizzle (legacy textures.c vk_view): the view carries it as a VkComponentMapping.
    uint32_t swz_sig;       // signature of the mapping vt->view has (0 = identity)
    VkImageView alt[4];     // views of the same image under a bound-view swizzle (setmask & 8)
    uint32_t alt_sig[4];
    // b98: array view for a layer-1 texture sampled through an ARRAY sampler (sampler2DArray / samplerCubeArray).
    // Legacy picks the view type from the shader-declared texture type (exec.c:10157); on Maleoon a 2D view bound
    // to a sampler2DArray reads zero (all UI text = font atlas 2048x4096 R8 1 layer was discarded).
    VkImageView view_arr;
    uint32_t view_arr_sig;
    uint8_t has_view_arr;
    // b108: render-target format override (MlnRenderTargets.color_view, setmask & 4): NVN's "sRGB twin" - the display
    // target (p57, nvn 0x25) is drawn through its R8G8B8A8_SRGB view (legacy vk43), the game's alpha-blended layers end
    // up gamma-encoded. MLN drew into the plain UNORM view (vk37): the whole title screen came out visibly darker.
    VkImageView view_alt_fmt;
    VkFormat alt_fmt;
    // b96: dynamic texture refresh (guest-memory textures the CPU rewrites after the first upload, e.g. the font's
    // glyph cache R8 2048x4096 flags 0x14): the uploaded geometry, the hash of the uploaded bytes, and the OS page
    // write-tracking generation at the last upload/check (0 = no tracking: hash every 8th frame instead)
    uint8_t linear_up;
    uint32_t up_row, up_pitch, up_hb, up_layers;  // (guest row/stride the bytes were taken with)
    uint64_t upload_bytes;
    uint64_t data_hash;
    uint32_t wgen;
    uint32_t check_frame;
    uint8_t nalt;
    MlnVkSlice *slice;      // b152: (lv, ly, fmt) slice views for layered / mip-level render targets
    uint32_t nslice, cslice;
} MlnVkTex;

static MlnVkTex *g_tex;
static uint32_t g_ntex, g_ctex, g_texfail;

static int vf_is_depth(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_X8_D24_UNORM_PACK32 ||
           f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           f == VK_FORMAT_S8_UINT;
}
static VkImageAspectFlags tex_aspect(const MlnTexture *t) {
    uint32_t f = t->format;
    if (f == 0x31) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f == 0x35 || f == 0x36) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f >= 0x32 && f <= 0x34) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

static void vk_tex_upload(MlnVkTex *e);

// ---- b76: NVN component swizzle -> VkComponentMapping (same rule as legacy textures.c vk_view) ----
// NVN swizzle: 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1.  Formats whose alpha is not stored
// (RGB8 / BGRX / RGBX etc.) read alpha as one where the swizzle picks it.  All-zero swizzle = never set: identity.
static int mln_fmt_alpha_one(uint32_t f) {
    return f == 0x19 || f == 0x37 || f == 0x6D || f == 0x71 || f == 0x76 || f == 0x98 || f == 0x9A || f == 0x9B;
}
static VkComponentMapping mln_swz_map(const MlnTexture *t, const MlnTextureView *v, uint8_t has_view, uint32_t *sig) {
    const uint32_t *s = (has_view && v && (v->setmask & 8)) ? v->swizzle : t->swizzle;
    uint8_t c[4];
    VkComponentMapping id = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                             VK_COMPONENT_SWIZZLE_IDENTITY};
    for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? (uint8_t)s[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) {  // never set: identity
        if (mln_fmt_alpha_one(t->format)) { id.a = VK_COMPONENT_SWIZZLE_ONE; *sig = 0x100u; }
        else *sig = 0;
        return id;
    }
    if (mln_fmt_alpha_one(t->format))
        for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
    *sig = 1u | (uint32_t)c[0] | ((uint32_t)c[1] << 4) | ((uint32_t)c[2] << 8) | ((uint32_t)c[3] << 12);
    VkComponentMapping sw = {(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                             (VkComponentSwizzle)(c[3] + 1)};
    return sw;
}
static uint32_t g_swz_views;

// ---- b107: BC -> plain format (CPU decode at upload, device has no BC sampling) ----
static int vf_is_bc(VkFormat f) { return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK; }
static int mln_bc_plain(VkFormat bc, VkFormat *out, uint32_t *bpp) {
    switch (bc) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: *out = VK_FORMAT_R8G8B8A8_UNORM; *bpp = 4; return 1;
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: *out = VK_FORMAT_R8G8B8A8_SRGB; *bpp = 4; return 1;
    case VK_FORMAT_BC2_UNORM_BLOCK: *out = VK_FORMAT_R8G8B8A8_UNORM; *bpp = 4; return 1;
    case VK_FORMAT_BC2_SRGB_BLOCK: *out = VK_FORMAT_R8G8B8A8_SRGB; *bpp = 4; return 1;
    case VK_FORMAT_BC3_UNORM_BLOCK: *out = VK_FORMAT_R8G8B8A8_UNORM; *bpp = 4; return 1;
    case VK_FORMAT_BC3_SRGB_BLOCK: *out = VK_FORMAT_R8G8B8A8_SRGB; *bpp = 4; return 1;
    case VK_FORMAT_BC4_UNORM_BLOCK: *out = VK_FORMAT_R8_UNORM; *bpp = 1; return 1;
    case VK_FORMAT_BC4_SNORM_BLOCK: *out = VK_FORMAT_R8_SNORM; *bpp = 1; return 1;
    case VK_FORMAT_BC5_UNORM_BLOCK: *out = VK_FORMAT_R8G8_UNORM; *bpp = 2; return 1;
    case VK_FORMAT_BC5_SNORM_BLOCK: *out = VK_FORMAT_R8G8_SNORM; *bpp = 2; return 1;
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK: *out = VK_FORMAT_R16G16B16A16_SFLOAT; *bpp = 8; return 1;
    case VK_FORMAT_BC7_UNORM_BLOCK: *out = VK_FORMAT_R8G8B8A8_UNORM; *bpp = 4; return 1;
    case VK_FORMAT_BC7_SRGB_BLOCK: *out = VK_FORMAT_R8G8B8A8_SRGB; *bpp = 4; return 1;
    default: return 0;
    }
}
// wb x hb blocks (bsize bytes each) -> texel rows of wb*4 texels of bpp bytes (the block grid may exceed w x h).
static void mln_bc_decode(VkFormat bc, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bsize, uint8_t *out,
                          uint32_t bpp) {
    int pitch = (int)((uint64_t)wb * 4 * bpp);
    for (uint32_t y = 0; y < hb; y++)
        for (uint32_t x = 0; x < wb; x++) {
            const uint8_t *b = blocks + ((uint64_t)y * wb + x) * bsize;
            uint8_t *o = out + (uint64_t)y * 4 * (uint64_t)pitch + (uint64_t)x * 4 * bpp;
            switch (bc) {
            case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
            case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: bcdec_bc1(b, o, pitch); break;
            case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: bcdec_bc2(b, o, pitch); break;
            case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: bcdec_bc3(b, o, pitch); break;
            case VK_FORMAT_BC4_UNORM_BLOCK: bcdec_bc4(b, o, pitch, 0); break;
            case VK_FORMAT_BC4_SNORM_BLOCK: bcdec_bc4(b, o, pitch, 1); break;
            case VK_FORMAT_BC5_UNORM_BLOCK: bcdec_bc5(b, o, pitch, 0); break;
            case VK_FORMAT_BC5_SNORM_BLOCK: bcdec_bc5(b, o, pitch, 1); break;
            case VK_FORMAT_BC6H_UFLOAT_BLOCK: case VK_FORMAT_BC6H_SFLOAT_BLOCK: {
                uint16_t rgb[16 * 3];
                bcdec_bc6h_half(b, rgb, 4 * 3, bc == VK_FORMAT_BC6H_SFLOAT_BLOCK);
                for (int py = 0; py < 4; py++) {
                    uint16_t *d = (uint16_t *)(o + (uint64_t)py * (uint64_t)pitch);
                    for (int px = 0; px < 4; px++) {
                        d[px * 4 + 0] = rgb[(py * 4 + px) * 3 + 0];
                        d[px * 4 + 1] = rgb[(py * 4 + px) * 3 + 1];
                        d[px * 4 + 2] = rgb[(py * 4 + px) * 3 + 2];
                        d[px * 4 + 3] = 0x3C00;  // (alpha 1.0)
                    }
                }
                break;
            }
            default: bcdec_bc7(b, o, pitch); break;
            }
        }
}

static MlnVkTex *vk_tex_get(MlnTexture *t) {
    if (!t || !have_device() || t->width <= 0 || t->height <= 0) return NULL;
    for (uint32_t i = 0; i < g_ntex; i++)
        if (g_tex[i].src == t) {
            MlnVkTex *e = &g_tex[i];
            if (!e->upload_tried && !e->upload_pending && t->storage_addr && !e->depth) {
                if (vk_rendering_active()) e->upload_pending = 1;  // deferred: copies are not allowed inside a pass
                else vk_tex_upload(e);
            }
            return e;
        }
    VkFormat vf = vk_format(t->format);
    if (vf == VK_FORMAT_UNDEFINED) { g_texfail++; return NULL; }
    // b107: BC source -> plain-format image; decoded on the CPU at upload (vk_tex_upload_now). The device says BC 0.
    VkFormat src_vf = vf;
    uint32_t bc_bpp = 0, bc_n = 0;
    if (vf_is_bc(vf) && mln_bc_plain(vf, &vf, &bc_bpp)) { bc_n = 1; g_tex_bc++; }
    VDBG("tex create src=%p fmt=0x%x vf=%d%s %dx%dx%u layers=%u levels=%u target=%u\n", (void *)t, t->format, (int)vf,
         bc_n ? " (BC decoded)" : "", t->width, t->height, t->depth, t->layers, t->levels, t->target);
    if (g_ntex == g_ctex) {
        uint32_t cap = g_ctex ? g_ctex * 2 : 64;
        MlnVkTex *n = (MlnVkTex *)realloc(g_tex, (size_t)cap * sizeof(MlnVkTex));
        if (!n) return NULL;
        g_tex = n; g_ctex = cap;
    }
    MlnVkTex e;
    memset(&e, 0, sizeof e);
    e.src = t; e.w = (uint32_t)t->width; e.h = (uint32_t)t->height;
    e.layers = t->layers > 0 ? (uint32_t)t->layers : 1;
    e.levels = t->levels > 0 ? (uint32_t)t->levels : 1;
    // b153: 3D textures (NVN target 2: the pause menu's 8x8x8 colour LUT drawn as 8 slices in one pass, a 32x32x32
    // volume's mips drawn slice by slice).  Made as a real VK_IMAGE_TYPE_3D image (sampler3D) with
    // 2D_ARRAY_COMPATIBLE_BIT so the slices are rendered through 2D views (vk_tex_slice_view) - what legacy
    // textures.c vk_view(render=true) does for a 3D target.  Before this they were 2D 1-layer images: every slice
    // view clamped to layer 0 and all 8 LUT slots aliased the same 8x8 slice.
    e.is3d = (uint8_t)(t->target == 2);
    e.d3 = e.is3d ? (uint32_t)(t->depth > 0 ? t->depth : 1) : 1;
    if (e.is3d) {
        e.layers = 1;
        g_tex3d_n++;
        if (g_tex3d_log < 24) {
            g_tex3d_log++;
            LOG("[mln] tex3d#%u fmt=0x%x vf=%d %dx%dx%u levels=%u flags=%x storage=%llu\n", g_tex3d_log, t->format, (int)vf,
                t->width, t->height, e.d3, e.levels, t->flags, (unsigned long long)t->storage_addr);
        }
    }
    if (e.layers > 1) {  // b150 probe: array textures (and their views)
        g_arrtex_n++;
        if (g_arrtex_log < 40) {
            g_arrtex_log++;
            LOG("[mln] arrtex#%u fmt=0x%x vf=%d %dx%dx%u layers=%u levels=%u target=%u flags=%x storage=%llu\n", g_arrtex_log,
                t->format, (int)vf, t->width, t->height, t->depth, e.layers, e.levels, t->target, t->flags,
                (unsigned long long)t->storage_addr);
        }
    }
    e.fmt = vf;
    e.src_fmt = src_vf;
    e.bc_bpp = bc_bpp;
    VkImageAspectFlags asp = tex_aspect(t);
    e.depth = (uint8_t)vf_is_depth(vf);
    e.stencil = (uint8_t)((asp & VK_IMAGE_ASPECT_STENCIL_BIT) != 0);
    VkImageCreateInfo ici;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    if (t->target == 8) ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (e.is3d) ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;  // b153: its slices are 2D render targets
    if (!vf_is_depth(vf) && vf != VK_FORMAT_S8_UINT) ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // b108 (sRGB twin views)
    ici.imageType = e.is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ici.format = vf;
    ici.extent.width = e.w; ici.extent.height = e.h; ici.extent.depth = e.d3;
    ici.mipLevels = e.levels; ici.arrayLayers = e.layers;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                (e.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci;
    memset(&aci, 0, sizeof aci);
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (vmaCreateImage(g_vk.vma, &ici, &aci, &e.img, &e.alloc, NULL) != VK_SUCCESS) { g_texfail++; return NULL; }
    VkImageViewCreateInfo vci;
    memset(&vci, 0, sizeof vci);
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = e.img;
    vci.viewType = e.is3d ? VK_IMAGE_VIEW_TYPE_3D
                  : e.layers > 1 ? (t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D_ARRAY) : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = vf;
    vci.subresourceRange.aspectMask = asp;
    vci.subresourceRange.baseMipLevel = 0;
    vci.subresourceRange.levelCount = e.levels;
    vci.subresourceRange.baseArrayLayer = 0;
    vci.subresourceRange.layerCount = e.is3d ? 1 : e.layers;
    vci.components = (asp == VK_IMAGE_ASPECT_COLOR_BIT) ? mln_swz_map(t, NULL, 0, &e.swz_sig) : (VkComponentMapping){VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    if (e.swz_sig) {
        g_swz_views++;
        if (g_swz_views <= 24)
            LOG("[mln] texview swz fmt=0x%x %dx%d sig=%x (%s)\n", t->format, t->width, t->height, e.swz_sig,
                mln_fmt_alpha_one(t->format) ? "alpha_one" : "plain");
    }
    if (vkCreateImageView(g_vk.dev, &vci, NULL, &e.view) != VK_SUCCESS) {
        vmaDestroyImage(g_vk.vma, e.img, e.alloc);
        g_texfail++;
        return NULL;
    }
    g_ntex++;
    g_tex[g_ntex - 1] = e;
    g_tex_new++;
    MlnVkTex *ne = &g_tex[g_ntex - 1];
    VDBG("tex created img ok view=%p storage=0x%llx size=%u\n", (void *)ne->view, (unsigned long long)t->storage_addr, t->storage_size);
    if (t->storage_addr && !ne->depth) {
        if (vk_rendering_active()) ne->upload_pending = 1;
        else vk_tex_upload(ne);
    }
    return ne;
}

// b76: the view a draw samples tb (texture + optional NVN texture view) through: the texture's own swizzle view,
// or one carrying the bound view's swizzle override (setmask & 8) when that differs.
static VkImageView vk_tex_swz_view(MlnVkTex *vt, const MlnLowerTexBind *tb) {
    if (!tb || !tb->texture) return vt->view;
    if (tex_aspect(tb->texture) != VK_IMAGE_ASPECT_COLOR_BIT) return vt->view;
    uint32_t sig = 0;
    VkComponentMapping m = mln_swz_map(tb->texture, tb->has_view ? &tb->view : NULL, tb->has_view, &sig);
    if (sig == vt->swz_sig) return vt->view;
    for (int i = 0; i < vt->nalt; i++) if (vt->alt_sig[i] == sig) return vt->alt[i];
    const MlnTexture *t = tb->texture;
    VkImageViewCreateInfo vci;
    memset(&vci, 0, sizeof vci);
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = vt->img;
    vci.viewType = vt->is3d ? VK_IMAGE_VIEW_TYPE_3D
                  : vt->layers > 1 ? (t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D_ARRAY) : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = vt->fmt;
    vci.components = m;
    vci.subresourceRange.aspectMask = tex_aspect(t);
    vci.subresourceRange.baseMipLevel = 0;
    vci.subresourceRange.levelCount = vt->levels;
    vci.subresourceRange.baseArrayLayer = 0;
    vci.subresourceRange.layerCount = vt->is3d ? 1 : vt->layers;
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(g_vk.dev, &vci, NULL, &v) != VK_SUCCESS) return vt->view;
    g_swz_views++;
    if (g_swz_views <= 24 || (g_swz_views % 256) == 0)
        LOG("[mln] bound-view swz fmt=0x%x %dx%d sig=%x (tex %x)\n", t->format, t->width, t->height, sig, vt->swz_sig);
    if (vt->nalt < 4) { vt->alt[vt->nalt] = v; vt->alt_sig[vt->nalt] = sig; vt->nalt++; }  // (else: uncached, leaked with the image)
    return v;
}

// b108: the same image viewed as another (compatible) format, for a render-target view that overrides the format
// (MlnRenderTargets.color_view, setmask & 4) - e.g. the display image as R8G8B8A8_SRGB (NVN's sRGB twin view).
static VkImageView vk_tex_fmt_view(MlnVkTex *vt, VkFormat want) {
    if (want == vt->fmt) return vt->view;
    if (vt->alt_fmt == want && vt->view_alt_fmt) return vt->view_alt_fmt;
    if (vt->view_alt_fmt) return VK_NULL_HANDLE;  // (one format twin cached; others unsupported here)
    const MlnTexture *t = vt->src;
    uint32_t sig = 0;
    VkComponentMapping m = mln_swz_map(t, NULL, 0, &sig);
    VkImageViewCreateInfo vci;
    memset(&vci, 0, sizeof vci);
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = vt->img;
    vci.viewType = vt->is3d ? VK_IMAGE_VIEW_TYPE_3D
                  : vt->layers > 1 ? (t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D_ARRAY) : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = want;
    vci.components = m;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.baseMipLevel = 0;
    vci.subresourceRange.levelCount = vt->levels;
    vci.subresourceRange.baseArrayLayer = 0;
    vci.subresourceRange.layerCount = vt->is3d ? 1 : vt->layers;
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(g_vk.dev, &vci, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    vt->view_alt_fmt = v; vt->alt_fmt = want;
    LOG("[mln] rt format view fmt=0x%x %dx%d -> vk %d (image vk %d)\n", t->format, t->width, t->height, (int)want,
        (int)vt->fmt);
    return v;
}

// b152: the view a render target is drawn through when the bound NVN texture view selects a layer and/or mip level
// (MlnTextureView setmask 2 / 1: layer_min / level_min).  BOTW's sun shadow map is an 896x896x3 depth array drawn per
// cascade, the pause menu's 8x8x8 colour LUT is drawn slice by slice (8 targets), 32x32 / 1x1 arrays per layer.
// Before this the layer / level was ignored: every such draw went to layer 0 / level 0 (only the last cascade of the
// shadow map existed -> the black terrain shadows).  The legacy path renders through a 2D view of exactly (lv0, ly0)
// too (upstream textures.c vk_view, render=true: vk_image_view(2D, fmt, lv0, 1, ly0, 1)).
static uint32_t g_rtslice_views;
static VkImageView vk_tex_slice_view(MlnVkTex *vt, uint32_t lv, uint32_t ly, VkFormat fmt) {
    if (!fmt) fmt = vt->fmt;
    if (lv == 0 && ly == 0 && !vt->is3d && vt->layers <= 1 && vt->levels <= 1 && fmt == vt->fmt) return vt->view;
    if (lv >= vt->levels) lv = 0;
    if (vt->is3d) {  // b153: the view's "layer" of a 3D target is its depth slice at that level (2D view of a slice)
        uint32_t dz = vt->d3 >> lv;
        if (!dz) dz = 1;
        if (ly >= dz) ly = dz - 1;
    } else if (ly >= vt->layers) ly = 0;
    for (uint32_t i = 0; i < vt->nslice; i++)
        if (vt->slice[i].lv == lv && vt->slice[i].ly == ly && vt->slice[i].fmt == fmt) return vt->slice[i].v;
    const MlnTexture *t = vt->src;
    VkImageViewCreateInfo vci;
    memset(&vci, 0, sizeof vci);
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = vt->img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange.aspectMask = tex_aspect(t);
    vci.subresourceRange.baseMipLevel = lv;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.baseArrayLayer = ly;
    vci.subresourceRange.layerCount = 1;
    uint32_t sig = 0;
    VkComponentMapping ide = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                               VK_COMPONENT_SWIZZLE_IDENTITY};
    vci.components = (vci.subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) ? mln_swz_map(t, NULL, 0, &sig) : ide;
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(g_vk.dev, &vci, NULL, &v) != VK_SUCCESS) return vt->view;
    if (vt->nslice >= 128) return v;  // (cap; rare)
    if (vt->nslice == vt->cslice) {
        uint32_t nc = vt->cslice ? vt->cslice * 2 : 8;
        void *np = realloc(vt->slice, (size_t)nc * sizeof *vt->slice);
        if (!np) return v;
        vt->slice = (MlnVkSlice *)np;
        vt->cslice = nc;
    }
    vt->slice[vt->nslice].v = v; vt->slice[vt->nslice].lv = lv; vt->slice[vt->nslice].ly = ly; vt->slice[vt->nslice].fmt = fmt;
    vt->nslice++;
    g_rtslice_views++;
    if (g_rtslice_views <= 16)
        LOG("[mln] rt slice view fmt=0x%x %ux%u%s%u lv=%u ly=%u (#%u)\n", t->format, vt->w, vt->h, vt->is3d ? "x" : "L", vt->is3d ? vt->d3 : vt->layers, lv, ly, g_rtslice_views);
    return v;
}

// b98: the view for a texture sampled through an array sampler (sampler2DArray / samplerCubeArray).  A texture with
static uint32_t g_arr_views;
// layers > 1 already has an array view as its main view; a layer-1 texture (the UI font atlas: 2048x4096 R8, 1 layer,
// sampled by fs 28d0b545 3e284f700 via sampler2DArray) gets a 2D_ARRAY view built here on demand.  Legacy does the
// same from the shader-declared type (exec.c:10157: st_->type == TEXTYPE_2D_ARRAY -> VK_IMAGE_VIEW_TYPE_2D_ARRAY).
static VkImageView vk_tex_arr_view(MlnVkTex *vt, const MlnLowerTexBind *tb) {
    if (!tb || !tb->texture) return vt->view;
    if (vt->layers > 1 || vt->is3d) return vk_tex_swz_view(vt, tb);  // main view is already 2D_ARRAY / CUBE / 3D
    if (tex_aspect(tb->texture) != VK_IMAGE_ASPECT_COLOR_BIT) return vt->view;
    uint32_t sig = 0;
    VkComponentMapping m = mln_swz_map(tb->texture, tb->has_view ? &tb->view : NULL, tb->has_view, &sig);
    if (vt->has_view_arr && vt->view_arr_sig == sig) return vt->view_arr;
    VkImageViewCreateInfo vci;
    memset(&vci, 0, sizeof vci);
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = vt->img;
    vci.viewType = tb->texture->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vci.format = vt->fmt;
    vci.components = m;
    vci.subresourceRange.aspectMask = tex_aspect(tb->texture);
    vci.subresourceRange.baseMipLevel = 0;
    vci.subresourceRange.levelCount = vt->levels;
    vci.subresourceRange.baseArrayLayer = 0;
    vci.subresourceRange.layerCount = vt->layers;
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(g_vk.dev, &vci, NULL, &v) != VK_SUCCESS) return vt->view;
    if (vt->has_view_arr) g_swz_views++;  // (re-created for a different swizzle; the old one leaks with the image)
    vt->view_arr = v; vt->view_arr_sig = sig; vt->has_view_arr = 1;
    g_arr_views++;
    if (g_arr_views <= 12)
        LOG("[mln] array view fmt=0x%x %dx%d layers=%u sig=%x (tex %x)\n", tb->texture->format, tb->texture->width,
            tb->texture->height, vt->layers, sig, vt->swz_sig);
    return v;
}

extern int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);  // (overlay exec.c: OS page write tracking)

static uint64_t mln_fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *s = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { h ^= s[i]; h *= 0x100000001B3ull; }
    return h;
}

// b105: LARECOMP_MLN_TEXDUMP=<w>x<h>[,<max>] (0x0 = any shape) - write the first <max> (default 6) matching level-0
// uploads' deswizzled bytes to <rt_data_root>/android/texdump_<fmt>_<w>x<h>_<k>.bin for offline decode/inspection.
// Block-compressed formats are raw block rows (wb blocks per row), R8/RGBA8 are plain rows.
extern const char *rt_data_root(void);
typedef struct { int w, h, max, n; } MlnTexDumpSel;
static MlnTexDumpSel g_tdsel[16];
static int g_tdnsel, g_tdinit;
static void mln_tex_dump_bin(const uint8_t *dst, uint32_t w, uint32_t h, uint32_t fmt, uint64_t layer_bytes,
                             uint32_t layers) {
    if (!g_tdinit) {
        g_tdinit = 1;
        const char *e = getenv("LARECOMP_MLN_TEXDUMP");  // "WxH[,max];WxH[,max];..." (0x0 = any shape)
        while (e && *e && g_tdnsel < 16) {
            int dw = 0, dh = 0, m = 6, n = 0;
            if (sscanf(e, "%dx%d%n", &dw, &dh, &n) != 2) break;
            const char *p = e + n;
            if (*p == ',') m = atoi(p + 1);
            g_tdsel[g_tdnsel++] = (MlnTexDumpSel){dw, dh, m, 0};
            const char *semi = strpbrk(p, ";+");
            if (!semi) break;
            e = semi + 1;
        }
    }
    MlnTexDumpSel *s = NULL;
    for (int i = 0; i < g_tdnsel; i++) {
        MlnTexDumpSel *c = &g_tdsel[i];
        if (c->n >= c->max) continue;
        if (c->w && ((int)w != c->w || (int)h != c->h)) continue;
        s = c; break;
    }
    if (!s) return;
    const char *root = rt_data_root();
    if (!root || !*root) return;
    char path[1300];
    snprintf(path, sizeof path, "%s/android/texdump_%x_%ux%u_%d.bin", root, fmt, w, h, s->n);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(dst, 1, (size_t)(layer_bytes * layers), f);
    fclose(f);
    LOG("[mln] texdump %s (%llu bytes, layers=%u)\n", path, (unsigned long long)(layer_bytes * layers), layers);
    s->n++;
}

// Upload a guest texture into its VkImage: every level, every layer.  Called outside any render pass.
// b148: before this only level 0 was uploaded (since b72/b107 reshaped the function around it), while the image is
// created with the guest's level count (BOTW textures carry 9-11 levels): levels 1.. stayed undefined image memory.
// A mip-mapped sampler (the outdoor terrain, grass, far mountains) therefore sampled garbage - the Great Plateau
// terrain came out as yellow-green blocks while the close-up Link (level 0) was fine.  The legacy path (NVN path,
// upstream textures.c upload loop) uploads every level of every layer; this does the same (BC sources are decoded to
// their plain format per level, as level 0 already was).
static void vk_tex_upload_now(MlnVkTex *e) {
    MlnTexture *t = e->src;
    if (e->depth || !t->storage_addr || !t->storage_size) return;
    const FormatInfo *fi = nvn_format_info(t->format);
    if (!fi || !fi->bpb) { g_tex_skip_fmt++; return; }
    uint32_t w = e->w, h = e->h, bpb = fi->bpb;
    if (t->format == 0x19 || t->format == 0x98) { g_tex_skip_fmt++; return; }  // 3-byte texels expanded to 4 in vk_format
    // b72: block-compressed textures (BC1-7 / ASTC) are uploaded compressed, as the legacy textures.c path does on
    // OHOS (the device samples BC natively; before this the image stayed undefined: title background and the menu
    // font textures - BC1/BC4 - sampled garbage). The texel block is fi->bw x fi->bh with fi->bpb bytes; the tegra
    // layout works in blocks (ll.wb/ll.hb) the same way.
    uint32_t bw = fi->bw ? fi->bw : 1, bh = fi->bh ? fi->bh : 1;
    uint32_t wb = (w + bw - 1) / bw, hb = (h + bh - 1) / bh;
    uint32_t layers = e->layers ? e->layers : 1;
    uint32_t levels = e->levels ? e->levels : 1;
    uint32_t d3 = e->d3 ? e->d3 : 1;
    if (layers > 1 && (((t->flags & 0x50) != 0) || t->target == 10)) { g_tex_skip_fmt++; return; }  // linear arrays: not handled
    uint64_t row = (uint64_t)wb * bpb;
    uint64_t layer_bytes = row * hb;
    if (layer_bytes * layers * d3 > (256ull << 20)) {
        g_tex_skip_size++;  // b150 probe
        if (g_texskip_log < 32) { g_texskip_log++; LOG("[mln] texskip-big fmt=0x%x %dx%u bpb=%u layers=%u levels=%u flags=%x target=%u bytes=%llu\n", t->format, w, h, bpb, layers, levels, t->flags, t->target, (unsigned long long)(layer_bytes * layers)); }
        return;
    }
    VkCommandBuffer cb = vk_cmd();
    // b148: flag 0x40 too - BOTW's terrain height tiles (256x256 R16, rows packed at their width; the stride field does
    // not fit their storage), as the legacy uploader treats them (upstream textures.c: linear = flags & 0x50).
    int linear = ((t->flags & 0x50) != 0) || t->target == 10;
    VDBG("tex upload fmt=0x%x %ux%u bpb=%u layers=%u levels=%u linear=%d stride=%u\n", t->format, w, h, bpb, layers, levels,
         linear, t->stride);
    if (linear && !e->is3d) {  // CPU-written rows (flag 0x10, target 10): level 0 only, as before
        VkSpan st = vk_transient(layer_bytes * layers, 256);
        if (!st.buf || !st.ptr) { g_tex_upload_fail++; return; }
        uint8_t *dst = (uint8_t *)st.ptr;
        uint32_t pitch = ((t->flags & 0x10) && t->stride) ? t->stride : (uint32_t)row;
        if (pitch < row) pitch = (uint32_t)row;
        uint32_t up_pitch = pitch;
        const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
        if (pitch == row) memcpy(dst, src, (size_t)(layer_bytes * layers));
        else for (uint32_t y = 0; y < hb; y++) memcpy(dst + (uint64_t)y * row, src + (uint64_t)y * pitch, (size_t)row);
        mln_tex_dump_bin(dst, w, h, t->format, layer_bytes, layers);  // b105: LARECOMP_MLN_TEXDUMP
        e->linear_up = 1;
        e->up_row = (uint32_t)row; e->up_pitch = up_pitch; e->up_hb = hb; e->up_layers = layers;
        e->upload_bytes = (uint64_t)layer_bytes * layers * d3;
        e->data_hash = mln_fnv(1469598103934665603ull, dst, (size_t)e->upload_bytes);
        {   // page-tracking baseline for the dynamic refresh (b96)
            uint32_t now = 0;
            e->wgen = vk_pages_changed(t->storage_addr, e->upload_bytes, 0xFFFFFFFFu, &now) >= 0 ? now : 0;
        }
        vk_image_init_layout(cb, e->img, VK_IMAGE_ASPECT_COLOR_BIT);  // UNDEFINED -> GENERAL
        VkBufferImageCopy reg;
        memset(&reg, 0, sizeof reg);
        reg.bufferOffset = st.off;
        reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.mipLevel = 0;
        reg.imageSubresource.baseArrayLayer = 0;
        reg.imageSubresource.layerCount = layers;
        reg.imageExtent.width = w; reg.imageExtent.height = h; reg.imageExtent.depth = 1;
        if (bw > 1 || bh > 1) { reg.bufferRowLength = wb * bw; reg.bufferImageHeight = hb * bh; }
        vkCmdCopyBufferToImage(cb, st.buf, e->img, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
        vk_full_barrier(cb);
        e->has_content = 1;
        g_tex_uploads++;
        return;
    }
    TexLayout tl;
    memset(&tl, 0, sizeof tl);
    tl.width = w; tl.height = h; tl.depth = (uint32_t)(t->depth > 0 ? t->depth : 1);
    tl.layers = layers; tl.levels = levels; tl.fmt = fi;
    tegra_layout_init(&tl);
    if (t->block_height_log2) tl.block_height_log2 = t->block_height_log2;
    if (t->block_depth_log2) tl.block_depth_log2 = t->block_depth_log2;
    uint64_t lsize = tegra_layer_size(&tl);
    if (!lsize) {
        g_tex_skip_size++;  // b150 probe
        if (g_texskip_log < 32) { g_texskip_log++; LOG("[mln] texskip-lsize0 fmt=0x%x %dx%u layers=%u levels=%u flags=%x target=%u storage=%llu\n", t->format, w, h, layers, levels, t->flags, t->target, (unsigned long long)t->storage_size); }
        return;
    }
    uint32_t use_layers = layers;
    if ((uint64_t)use_layers * lsize > t->storage_size) {
        use_layers = (uint32_t)(t->storage_size / lsize);
        if (!use_layers) {
            g_tex_skip_size++;  // b150 probe
            if (g_texskip_log < 32) { g_texskip_log++; LOG("[mln] texskip-layers0 fmt=0x%x %dx%u layers=%u levels=%u flags=%x target=%u storage=%llu lsize=%llu\n", t->format, w, h, layers, levels, t->flags, t->target, (unsigned long long)t->storage_size, (unsigned long long)lsize); }
            return;
        }
        if (g_texskip_log < 32) { g_texskip_log++; LOG("[mln] texskip-partial fmt=0x%x %dx%u layers=%u use_layers=%u levels=%u flags=%x target=%u storage=%llu lsize=%llu\n", t->format, w, h, layers, use_layers, levels, t->flags, t->target, (unsigned long long)t->storage_size, (unsigned long long)lsize); }
    }
    e->linear_up = 0;
    e->up_row = (uint32_t)row; e->up_pitch = 0; e->up_hb = hb; e->up_layers = layers;
    e->upload_bytes = layer_bytes * layers * d3;
    vk_image_init_layout(cb, e->img, VK_IMAGE_ASPECT_COLOR_BIT);  // UNDEFINED -> GENERAL
    uint32_t lv_done = 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        LevelLayout ll = tegra_level(&tl, lv);
        uint64_t lbytes = (uint64_t)ll.wb * bpb * ll.hb;  // one slice (one layer)
        // b153: a 3D level is ll.d slices deep, tegra-tiled in depth blocks (block_depth_log2); deswizzled + copied
        // as one depth range (vkCmdCopyBufferToImage imageExtent.depth).  2D: lvd = 1.
        uint32_t lvd = e->is3d ? (ll.d ? ll.d : 1) : 1;
        if (!ll.wb || !ll.hb || !lbytes || ll.offset >= lsize || lbytes * lvd > lsize - ll.offset) break;
        if (e->bc_bpp && lvd > 1) break;  // (BC 3D: not handled)
        uint32_t dw = ll.wb * 4, dh = ll.hb * 4;
        uint64_t plain_layer = e->bc_bpp ? (uint64_t)dw * dh * e->bc_bpp : lbytes;  // one slice
        VkSpan st = vk_transient(plain_layer * lvd * use_layers, 256);
        if (!st.buf || !st.ptr) { g_tex_upload_fail++; return; }
        uint8_t *blocks = e->bc_bpp ? (uint8_t *)malloc((size_t)lbytes) : NULL;
        if (e->bc_bpp && !blocks) { g_tex_upload_fail++; return; }
        for (uint32_t l = 0; l < use_layers; l++) {
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr + (uint64_t)l * lsize + ll.offset;
            if (!blocks) {
                tegra_deswizzle(src, (uint8_t *)st.ptr + (uint64_t)l * plain_layer * lvd, ll.wb, ll.hb, lvd, bpb,
                                ll.block_height_log2, ll.block_depth_log2);
                continue;
            }
            tegra_deswizzle(src, blocks, ll.wb, ll.hb, 1, bpb, ll.block_height_log2, ll.block_depth_log2);
            mln_bc_decode(e->src_fmt, blocks, ll.wb, ll.hb, bpb, (uint8_t *)st.ptr + (uint64_t)l * plain_layer, e->bc_bpp);
        }
        if (lv == 0) {
            mln_tex_dump_bin(blocks ? blocks : (const uint8_t *)st.ptr, w, h, t->format, layer_bytes, use_layers * lvd);
            e->data_hash = mln_fnv(1469598103934665603ull, (const uint8_t *)st.ptr, (size_t)(plain_layer * lvd * use_layers));
            {   // page-tracking baseline for the dynamic refresh (b96)
                uint32_t now = 0;
                e->wgen = vk_pages_changed(t->storage_addr, e->upload_bytes, 0xFFFFFFFFu, &now) >= 0 ? now : 0;
            }
            if (e->bc_bpp && g_bcdecodes++ == 0)
                LOG("[mln] BC CPU decode: fmt=0x%x vf=%d -> vf=%d bpp=%u %ux%u (tex #%u)\n", t->format, (int)e->src_fmt,
                    (int)e->fmt, e->bc_bpp, dw, dh, g_tex_bc);
        }
        VkBufferImageCopy reg;
        memset(&reg, 0, sizeof reg);
        reg.bufferOffset = st.off;
        reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.mipLevel = lv;
        reg.imageSubresource.baseArrayLayer = 0;
        reg.imageSubresource.layerCount = use_layers;
        reg.imageExtent.width = ll.w; reg.imageExtent.height = ll.h; reg.imageExtent.depth = lvd;
        if (e->bc_bpp) { reg.bufferRowLength = dw; reg.bufferImageHeight = dh; }
        else if (bw > 1 || bh > 1) { reg.bufferRowLength = ll.wb * bw; reg.bufferImageHeight = ll.hb * bh; }
        vkCmdCopyBufferToImage(cb, st.buf, e->img, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
        free(blocks);
        lv_done++;
    }
    vk_full_barrier(cb);
    e->has_content = 1;
    g_tex_uploads++;
    {
        static uint32_t nmip;
        if (nmip++ < 24)
            LOG("[mln] tex upload fmt=#%x %ux%u levels=%u/%u layers=%u/%u bc=%u\n", t->format, w, h, lv_done, levels,
                use_layers, layers, e->bc_bpp);
    }
}

static void vk_tex_upload(MlnVkTex *e) {
    if (e->upload_tried) return;
    e->upload_tried = 1;
    e->upload_pending = 0;
    vk_tex_upload_now(e);
}

// b96: dynamic (CPU-written) texture refresh.  Legacy re-checks linear (flag 0x10) textures every frame and re-uploads
// the ones whose guest memory changed (textures.c upload_texture_impl; its comment: TOTK's font glyph cache R8
// 2048x4096, written a few letters at a time).  MLN uploaded every texture exactly once, so BOTW's same glyph cache -
// flags 0x14, linear, 2048x4096 R8 - kept the first upload's contents: the 360x70 menu text layers (fs 28d0b545) had
// only the glyphs that were in the atlas at that moment (the cursor arrow), the strings drawn later sampled zeros.
// Change detection: OS page write tracking when available (vk_pages_changed, shared with the vertex cache), else a
// full content hash every 8th lowering.  Either way the hash is compared before paying for an upload.
static void vk_tex_refresh_dyn(void) {
    if (!have_device() || vk_rendering_active()) return;
    static int off = -1, dbg = -1, dumptex = -1;
    if (off < 0) { off = env_flag("LARECOMP_MLN_NODYN"); dbg = env_flag("LARECOMP_MLN_DYNDBG"); dumptex = env_flag("LARECOMP_MLN_DUMPTEX"); }
    if (off) return;
    static uint32_t calls;
    static int dumped;
    calls++;
    extern uint64_t renderer_present_count(void);
    extern const char *rt_data_root(void);
    for (uint32_t i = 0; i < g_ntex; i++) {
        MlnVkTex *e = &g_tex[i];
        MlnTexture *t = e->src;
        if (!t || e->depth || !e->upload_tried || !e->has_content || !e->upload_bytes || !t->storage_addr) continue;
        if (!(t->flags & 0x50) || !e->linear_up) continue;  // b148: 0x40 (terrain height tiles) are CPU-filled too
        if (dumptex && !dumped && e->w == 2048 && e->h == 4096 && renderer_present_count() >= 2700) {
            dumped = 1;
            const FormatInfo *fi = nvn_format_info(t->format);
            if (fi && fi->bpb == 1) {
                const char *root = rt_data_root();
                if (root && *root) {
                    static uint8_t rgba[2048 * 4096 * 4];
                    const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
                    for (int y = 0; y < 4096; y++) {
                        const uint8_t *r = src + (uint64_t)y * (e->up_pitch ? e->up_pitch : e->up_row);
                        for (int x = 0; x < 2048; x++) {
                            uint8_t v = r[x];
                            uint8_t *d = &rgba[((size_t)y * 2048 + x) * 4];
                            d[0] = d[1] = d[2] = v; d[3] = 255;
                        }
                    }
                    char path[1300];
                    snprintf(path, sizeof path, "%s/android/dumptex_2048x4096.png", root);
                    vk_save_png(path, rgba, 2048, 4096);
                }
            }
        }
        int mode = 2;
        int ch = -2;
        if (e->wgen) {
            uint32_t now = 0;
            ch = vk_pages_changed(t->storage_addr, e->upload_bytes, e->wgen, &now);
            if (ch == 0) { if (dbg && (calls % 120) == 0) LOG("[mln] dyntex %u fmt=%#x %ux%u wgen=%u ch=0\n", i, t->format, e->w, e->h, e->wgen); continue; }
            if (ch > 0) { e->wgen = now; mode = 1; }
            else e->wgen = 0;
        }
        if (mode == 2 && (calls & 7)) continue;
        uint64_t h = 1469598103934665603ull;
        const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
        if (e->up_pitch == e->up_row) h = mln_fnv(h, src, (size_t)e->upload_bytes);
        else for (uint32_t y = 0; y < e->up_hb; y++) h = mln_fnv(h, src + (uint64_t)y * e->up_pitch, e->up_row);
        if (h == e->data_hash) {
            if (dbg) LOG("[mln] dyntex %u fmt=%#x %ux%u mode=%d ch=%d hash same %016llx\n", i, t->format, e->w, e->h, mode, ch,
                         (unsigned long long)h);
            continue;
        }
        uint64_t old = e->data_hash;
        uint32_t up0 = g_tex_uploads;
        VkCommandBuffer cb = vk_cmd();
        vk_tex_upload_now(e);
        LOG("[mln] tex refresh fmt=%#x %ux%u flags=%#x at %#llx (%llu bytes) hash %016llx -> %016llx up=%u\n", t->format,
            e->w, e->h, t->flags, (unsigned long long)t->storage_addr, (unsigned long long)e->upload_bytes,
            (unsigned long long)old, (unsigned long long)e->data_hash, g_tex_uploads - up0);
        (void)cb;
    }
}

static void vk_tex_flush_pending(void) {
    if (vk_rendering_active()) return;
    VDBG("tex_flush enter ntex=%u\n", g_ntex);
    for (uint32_t i = 0; i < g_ntex; i++)
        if (g_tex[i].upload_pending && !g_tex[i].upload_tried) vk_tex_upload(&g_tex[i]);
    VDBG("tex_flush ok\n");
}

// ================================================================ sampler cache (MlnSampler -> VkSampler)
static VkCompareOp nvn_compare_fn(uint8_t f) {
    switch (f) {
        case 1: return VK_COMPARE_OP_NEVER;
        case 2: return VK_COMPARE_OP_LESS;
        case 3: return VK_COMPARE_OP_EQUAL;
        case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case 5: return VK_COMPARE_OP_GREATER;
        case 6: return VK_COMPARE_OP_NOT_EQUAL;
        case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        default: return VK_COMPARE_OP_ALWAYS;
    }
}
typedef struct MlnVkSmp { MlnSampler k; VkSampler s; } MlnVkSmp;
static MlnVkSmp *g_smps;
static uint32_t g_nsmp, g_csmp;
static VkSampler g_smp_default;

static VkSampler vk_sampler_default(void) {
    if (g_smp_default) return g_smp_default;
    VkSamplerCreateInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = VK_FILTER_LINEAR; si.minFilter = VK_FILTER_LINEAR; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(g_vk.dev, &si, NULL, &g_smp_default) != VK_SUCCESS) g_smp_default = VK_NULL_HANDLE;
    return g_smp_default;
}

static VkSampler vk_smp_for(const MlnSampler *src) {
    if (!src) return vk_sampler_default();
    MlnSampler key = *src;
    key.finalized = true;
    for (uint32_t i = 0; i < g_nsmp; i++)
        if (memcmp(&g_smps[i].k, &key, sizeof key) == 0) return g_smps[i].s;
    VkSamplerCreateInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = key.mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = key.min_filter;
    si.minFilter = (mf == 1 || mf == 3 || mf == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = (mf == 4 || mf == 5) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    const uint32_t wrap[3] = { key.wrap_s, key.wrap_t, key.wrap_r };
    VkSamplerAddressMode modes[3];
    bool border = false;
    for (int i = 0; i < 3; i++) {
        switch (wrap[i]) {
            case 0: case 7: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
            case 1: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
            case 2: case 3: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; break;
            case 4: case 5: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; border = true; break;
            case 6: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
            default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        }
    }
    si.addressModeU = modes[0]; si.addressModeV = modes[1]; si.addressModeW = modes[2];
    si.minLod = key.lod_min;
    si.maxLod = key.lod_max > 1000.0f ? VK_LOD_CLAMP_NONE : key.lod_max;
    if (mf <= 1) si.maxLod = si.minLod + 0.25f;  // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    si.mipLodBias = key.lod_bias;
    if (key.max_aniso > 1.0f && g_vk.sampler_anisotropy) {
        si.anisotropyEnable = VK_TRUE;
        float an = key.max_aniso > 16.0f ? 16.0f : key.max_aniso;
        if (g_vk.props.limits.maxSamplerAnisotropy > 0 && an > g_vk.props.limits.maxSamplerAnisotropy) an = g_vk.props.limits.maxSamplerAnisotropy;
        si.maxAnisotropy = an;
    }
    if (key.compare) {
        si.compareEnable = VK_TRUE;
        si.compareOp = nvn_compare_fn((uint8_t)key.compare);
    }
    if (border) {
        uint32_t b0 = key.border_color[0], b1 = key.border_color[1], b2 = key.border_color[2], b3 = key.border_color[3];
        if (b0 == 0 && b1 == 0 && b2 == 0 && b3 == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (b0 == 0 && b1 == 0 && b2 == 0 && b3 == 0x3F800000u) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (b0 == 0x3F800000u && b1 == 0x3F800000u && b2 == 0x3F800000u && b3 == 0x3F800000u) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    VkSampler s = VK_NULL_HANDLE;
    if (vkCreateSampler(g_vk.dev, &si, NULL, &s) != VK_SUCCESS) return vk_sampler_default();
    if (g_nsmp == g_csmp) {
        uint32_t cap = g_csmp ? g_csmp * 2 : 32;
        MlnVkSmp *n = (MlnVkSmp *)realloc(g_smps, (size_t)cap * sizeof(MlnVkSmp));
        if (!n) return s;
        g_smps = n; g_csmp = cap;
    }
    g_smps[g_nsmp].k = key; g_smps[g_nsmp].s = s; g_nsmp++;
    return s;
}

// ================================================================ render scopes (GENERAL layout everywhere)
static void vk_begin_render(void *u, const MlnRenderTargets *rt, uint32_t scope_id) {
    (void)u; (void)scope_id;
    g_hook_begin++;
    if (!vk_on() || !have_device() || !rt) { MISS(MS_BR_CTX); return; }
    if (vk_rendering_active()) { vk_end_rendering(vk_cmd()); vk_full_barrier(vk_cmd()); }
    VDBG("begin_render rt color_count=%u depth=%p\n", rt->color_count, (void *)rt->depth);
    vk_tex_flush_pending();
    VkRenderingAttachmentInfo ca[MLN_MAX_COLOR_ATTACH];
    VkFormat fmts[MLN_MAX_COLOR_ATTACH];
    memset(ca, 0, sizeof ca);
    memset(fmts, 0, sizeof fmts);
    uint32_t nc = rt->color_count < MLN_MAX_COLOR_ATTACH ? rt->color_count : MLN_MAX_COLOR_ATTACH;
    while (nc > 0 && !rt->color[nc - 1]) nc--;
    prt_probe(rt, nc);  // b150 probe
    uint32_t rw = 0, rh = 0;
    PassdbgAtt pd_col[MLN_MAX_COLOR_ATTACH], pd_dep;  // (pass debugger: the attachments as passdbg lists them)
    memset(pd_col, 0, sizeof pd_col);
    memset(&pd_dep, 0, sizeof pd_dep);
    int pd_has_dep = 0;
    for (uint32_t i = 0; i < nc; i++) {
        fmts[i] = VK_FORMAT_UNDEFINED;
        MlnTexture *mt = rt->color[i];
        if (!mt) {
            if (g_noview_logged < 12) {
                g_noview_logged++;
                LOG("[mln] begin_render: colors %u (trimmed %u) slot %u: no guest texture\n", (unsigned)rt->color_count, (unsigned)nc, i);
            }
            continue;
        }
        MlnVkTex *t = vk_tex_get(mt);
        if (!t) {
            MISS(MS_BR_NOIMG);
            if (g_noview_logged < 12) {
                g_noview_logged++;
                LOG("[mln] begin_render: colors %u (trimmed %u) slot %u: tex=%p fmt=%#x %dx%dx%u levels=%u samples=%d storage=%#llx -> no VkImage\n",
                    (unsigned)rt->color_count, (unsigned)nc, i, (void *)mt, mt->format, mt->width, mt->height,
                    mt->depth, (unsigned)mt->levels, mt->samples, (unsigned long long)mt->storage_addr);
            }
            continue;
        }
        fmts[i] = t->fmt;
        VkImageView att_view = t->view;
        uint32_t att_fmt = mt->format;
        // b108: the render target is bound through a view that overrides the format (NVN's sRGB twin, setmask & 4).
        // b152: ... and one that selects a layer / mip level (setmask 2 / 1): draw through that slice view.
        VkFormat wfmt = t->fmt;
        if (rt->color_has_view[i] && (rt->color_view[i].setmask & 4) && rt->color_view[i].format) {
            VkFormat wv = vk_format(rt->color_view[i].format);
            if (wv != VK_FORMAT_UNDEFINED) { wfmt = wv; att_fmt = rt->color_view[i].format; }
        }
        uint32_t vlv = 0, vly = 0;
        if (rt->color_has_view[i]) {
            const MlnTextureView *cvv = &rt->color_view[i];
            if ((cvv->setmask & 2) && cvv->layer_min >= 0) vly = (uint32_t)cvv->layer_min;
            if ((cvv->setmask & 1) && cvv->level_min >= 0) vlv = (uint32_t)cvv->level_min;
        }
        if (vlv || vly || wfmt != t->fmt || t->layers > 1 || t->levels > 1 || t->is3d) {
            att_view = vk_tex_slice_view(t, vlv, vly, wfmt);
            fmts[i] = wfmt;
        }
        if (!rw) { rw = t->w; rh = t->h; }
        if (i == 0 && g_rtv_probe < 600 && t->w >= 1900 && rt->color_has_view[0] && rt->color_view[0].setmask) {
            g_rtv_probe++;
            const MlnTextureView *cv = &rt->color_view[0];
            LOG("[mln] rtprobe %ux%u hv0=%u sm0=%x vfmt0=%x texfmt0=%x att=%d\n", t->w, t->h, rt->color_has_view[0],
                cv->setmask, cv->format, mt->format, (int)fmts[i]);
        }
        if (i == 0 && passdbg_armed()) { g_pd_img = t->img; g_pd_fmt = fmts[i]; g_pd_w = t->w; g_pd_h = t->h; }
        if (passdbg_armed()) {
            pd_col[i].tex = mt;
            pd_col[i].w = t->w;
            pd_col[i].h = t->h;
            pd_col[i].fmt = att_fmt;
            pd_col[i].vk = (uint32_t)fmts[i];
        }
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = att_view;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = t->has_content ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        t->has_content = 1;
    }
    VkRenderingAttachmentInfo da, sa;
    memset(&da, 0, sizeof da);
    memset(&sa, 0, sizeof sa);
    VkFormat dsf = VK_FORMAT_UNDEFINED, ssf = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    g_ra_depth_asp = 0;
    if (rt->depth) {
        MlnVkTex *t = vk_tex_get(rt->depth);
        if (!t) { MISS(MS_BR_NODEPTH); }
        else {
            if (!rw) { rw = t->w; rh = t->h; }
            if (passdbg_armed()) {
                pd_dep.tex = rt->depth;
                pd_dep.w = t->w;
                pd_dep.h = t->h;
                pd_dep.fmt = rt->depth->format;
                pd_dep.vk = (uint32_t)t->fmt;
                pd_has_dep = 1;
            }
            VkRenderingAttachmentInfo a;
            memset(&a, 0, sizeof a);
            a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            {   // b152: a depth view that selects a layer (shadow-map cascades in a 3-array) / level draws into that slice
                uint32_t dlv = 0, dly = 0;
                if (rt->depth_has_view) {
                    const MlnTextureView *dv = &rt->depth_view;
                    if ((dv->setmask & 2) && dv->layer_min >= 0) dly = (uint32_t)dv->layer_min;
                    if ((dv->setmask & 1) && dv->level_min >= 0) dlv = (uint32_t)dv->level_min;
                }
                a.imageView = (dlv || dly || t->layers > 1 || t->levels > 1 || t->is3d) ? vk_tex_slice_view(t, dlv, dly, t->fmt) : t->view;
            }
            a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            a.loadOp = t->has_content ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a.clearValue.depthStencil.depth = 1.0f;
            a.clearValue.depthStencil.stencil = 0;
            VkImageAspectFlags asp = tex_aspect(rt->depth);
            g_ra_depth_asp = asp;
            if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; dsf = t->fmt; }
            if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; ssf = t->fmt; }
            t->has_content = 1;
        }
    }
    if (!rw || !rh) { MISS(MS_BR_NOSIZE); return; }
    g_ra_w = rw; g_ra_h = rh; g_ra_ncolor = nc;
    memcpy(g_ra_cf, fmts, sizeof g_ra_cf);
    g_ra_cmask = 0;
    for (uint32_t i = 0; i < nc && i < MLN_MAX_COLOR_ATTACH; i++)
        if (fmts[i] != VK_FORMAT_UNDEFINED && ca[i].imageView != VK_NULL_HANDLE) g_ra_cmask |= 1u << i;
    g_ra_dsf = (has_d || has_s) ? (dsf != VK_FORMAT_UNDEFINED ? dsf : ssf) : VK_FORMAT_UNDEFINED;
    // b154 probe: colour slots that repeat an earlier slot (same guest texture)
    memset(g_dup_of, 0, sizeof g_dup_of);
    for (uint32_t i = 0; i < nc; i++)
        for (uint32_t j = 0; j < i; j++)
            if (rt->color[i] && rt->color[j] == rt->color[i]) { g_dup_of[i] = (uint8_t)(j + 1); break; }
    for (uint32_t i = 0; i < 8; i++) if (g_dup_of[i]) { g_dup_passes++; break; }
    memset(g_dup_sv, 0, sizeof g_dup_sv);
    for (uint32_t i = 0; i < nc && i < 8; i++) {
        if (!rt->color[i] || ca[i].imageView == VK_NULL_HANDLE) continue;
        for (uint32_t j = 0; j < i; j++)
            if (rt->color[j] && ca[j].imageView == ca[i].imageView) { g_dup_sv[i] = (uint8_t)(j + 1); break; }
    }
    {
        int any = 0;
        for (uint32_t i = 0; i < 8; i++) if (g_dup_sv[i]) any = 1;
        if (any) {
            g_sv_passes++;
            if (g_sv_log < 8) {
                g_sv_log++;
                LOG("[mln] same-view pass #%u %ux%u nc=%u:", g_sv_log, rw, rh, nc);
                for (uint32_t i = 0; i < nc && i < 8; i++) {
                    if (!rt->color[i]) { LOG(" c%u:none", i); continue; }
                    LOG(" c%u:%x/%ux%uL%u/sm%x/%d..%d@%d%s", i, rt->color[i]->format, (unsigned)rt->color[i]->width,
                        (unsigned)rt->color[i]->height, (unsigned)rt->color[i]->layers, rt->color_has_view[i] ? rt->color_view[i].setmask : 0u,
                        (int)rt->color_view[i].layer_min, (int)rt->color_view[i].layer_max, (int)rt->color_view[i].level_min,
                        g_dup_sv[i] ? "(=same view)" : "");
                }
                LOG("\n");
            }
        }
    }
    VkRenderingInfo ri;
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea.offset.x = 0; ri.renderArea.offset.y = 0;
    ri.renderArea.extent.width = rw; ri.renderArea.extent.height = rh;
    ri.layerCount = 1;
    ri.colorAttachmentCount = nc;
    ri.pColorAttachments = nc ? ca : NULL;
    ri.pDepthAttachment = has_d ? &da : NULL;
    ri.pStencilAttachment = has_s ? &sa : NULL;
    ring_push(1, rw, rh, ((uint64_t)nc << 32) | (uint32_t)(nc ? fmts[0] : 0), dsf);
    VDBG("begin_render pass %ux%u nc=%u f0=%d df=%d\n", rw, rh, nc, (int)fmts[0], (int)dsf);
    if (!vk_begin_rendering(vk_cmd(), &ri, fmts, dsf != VK_FORMAT_UNDEFINED ? dsf : ssf, VK_SAMPLE_COUNT_1_BIT)) {
        MISS(MS_BR_BEGIN);
        return;
    }
    passdbg_pass_begin((int)nc, pd_col, pd_has_dep ? &pd_dep : NULL);  // (pass debugger: no-op unless armed)
    g_pd_id = passdbg_cur_id();  // (b94: armed frame only; -1 otherwise)
    VDBG("begin_render ok\n");
}

// b73: the rectangle a clear covers is the current scissor clipped to the pass (legacy exec.c clear(): VkRect2D rect =
// scissor_rect(), same raw framebuffer coordinates vk_draw uses for vkCmdSetScissor).  Before this every ClearColor /
// ClearDepthStencil wiped the WHOLE attachment: the UI clears sub-rectangles of a layer (and a full-target wipe after
// the title art / loading layers were drawn erased the layers underneath and left black boxes).
static VkRect2D vk_scissor_rect(int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    int32_t x = sx, y = sy, w = sw, h = sh;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    if ((uint32_t)x >= g_ra_w || (uint32_t)y >= g_ra_h) { x = y = 0; w = h = 0; }
    if ((uint32_t)(x + w) > g_ra_w) w = (int32_t)g_ra_w - x;
    if ((uint32_t)(y + h) > g_ra_h) h = (int32_t)g_ra_h - y;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    VkRect2D r;
    memset(&r, 0, sizeof r);
    r.offset.x = x; r.offset.y = y;
    r.extent.width = (uint32_t)w; r.extent.height = (uint32_t)h;
    return r;
}

static void vk_clear_color(void *u, uint32_t index, const float color[4], uint32_t mask, int32_t sx, int32_t sy,
                           int32_t sw, int32_t sh) {
    (void)u;
    g_hook_clear++;
    if (!vk_on() || !have_device()) return;
    if (!vk_rendering_active() || index >= g_ra_ncolor) { MISS(MS_CLR_NOREND); return; }
    // b67: a slot without a view is VK_ATTACHMENT_UNUSED in this pass; legacy clears only targets that exist (its
    // st.rt.color[index] check).  Issuing a clear for the unused reference is ignored by spec but the slot is not a
    // real attachment: skip it like legacy does.
    if (!(g_ra_cmask & (1u << index))) return;
    if (mln_noclr()) return;
    if (mask != 0xF) g_partial_clears++;
    VkClearAttachment a;
    memset(&a, 0, sizeof a);
    a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    a.colorAttachment = index;
    if (color) {
        a.clearValue.color.float32[0] = color[0]; a.clearValue.color.float32[1] = color[1];
        a.clearValue.color.float32[2] = color[2]; a.clearValue.color.float32[3] = color[3];
    }
    VkClearRect r;
    memset(&r, 0, sizeof r);
    r.rect = vk_scissor_rect(sx, sy, sw, sh);
    r.layerCount = 1;
    if (!r.rect.extent.width || !r.rect.extent.height) return;
    if (r.rect.offset.x || r.rect.offset.y || r.rect.extent.width != g_ra_w || r.rect.extent.height != g_ra_h) g_clr_sub++;
    ring_push(2, index, (uint32_t)(color ? (uint32_t)(color[0] * 255.0f) : 0), 0, 0);
    vkCmdClearAttachments(vk_cmd(), 1, &a, 1, &r);
}

static void vk_clear_depth_stencil(void *u, uint32_t depth_enable, float depth, uint32_t stencil_value, uint32_t stencil_mask,
                                   int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    (void)u;
    g_hook_clear++;
    if (!vk_on() || !have_device()) return;
    if (!vk_rendering_active()) { MISS(MS_CLR_DS); return; }
    VkImageAspectFlags asp = 0;
    if (depth_enable && (g_ra_depth_asp & VK_IMAGE_ASPECT_DEPTH_BIT)) asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (stencil_mask && (g_ra_depth_asp & VK_IMAGE_ASPECT_STENCIL_BIT)) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!asp) return;
    if (mln_noclr()) return;
    VkClearAttachment a;
    memset(&a, 0, sizeof a);
    a.aspectMask = asp;
    a.clearValue.depthStencil.depth = depth;
    a.clearValue.depthStencil.stencil = stencil_value;
    VkClearRect r;
    memset(&r, 0, sizeof r);
    r.rect = vk_scissor_rect(sx, sy, sw, sh);
    r.layerCount = 1;
    if (!r.rect.extent.width || !r.rect.extent.height) return;
    if (r.rect.offset.x || r.rect.offset.y || r.rect.extent.width != g_ra_w || r.rect.extent.height != g_ra_h) g_clr_sub++;
    ring_push(3, depth_enable, (uint32_t)(depth * 1000.0f), stencil_value, 0);
    vkCmdClearAttachments(vk_cmd(), 1, &a, 1, &r);
}

// b77: nvnCommandBufferClearTexture(cmd, tex, view, region, color, mask): a render-target clear of the texture alone
// (legacy exec.c CMD_CLEAR_TEXTURE): the lowerer closed the current scope first, begin a throwaway rendering on the
// texture as its only colour attachment, clear the region, end it; the next draw reopens the previous scope.
static uint32_t g_clrtex_done, g_clrtex_log;
static void vk_clear_texture(void *u, MlnTexture *t, const MlnTextureView *v, bool has_view, const int32_t region[6],
                             const float color[4], uint32_t mask) {
    (void)u;
    // b152: the view selects the layer / mip level this clear covers (legacy clears through the same view it binds)
    uint32_t clv = 0, cly = 0;
    if (has_view && v) {
        if ((v->setmask & 2) && v->layer_min >= 0) cly = (uint32_t)v->layer_min;
        if ((v->setmask & 1) && v->level_min >= 0) clv = (uint32_t)v->level_min;
    }
    g_hook_clear++;
    if (!vk_on() || !have_device() || !t) { MISS(MS_CLRTEX); return; }
    MlnVkTex *vt = vk_tex_get(t);
    if (!vt || vf_is_depth(vt->fmt)) { MISS(MS_CLRTEX); return; }
    if (g_clrtex_log < 16) {
        g_clrtex_log++;
        LOG("[mln] clear_texture: %ux%u fmt=%#x vk=%d mask=%#x color=%.3f %.3f %.3f %.3f region=%d,%d,%d,%d,%d,%d\n",
            vt->w, vt->h, (unsigned)t->format, (int)vt->fmt, mask, color ? color[0] : 0, color ? color[1] : 0,
            color ? color[2] : 0, color ? color[3] : 0, region ? region[0] : 0, region ? region[1] : 0, region ? region[2] : 0,
            region ? region[3] : 0, region ? region[4] : 0, region ? region[5] : 0);
    }
    VkCommandBuffer cb = vk_cmd();
    if (vk_rendering_active()) { vk_end_rendering(cb); vk_full_barrier(cb); }  // defensive: the scope should be closed
    vk_tex_flush_pending();
    if (clv >= vt->levels) clv = 0;
    if (cly >= vt->layers) cly = 0;
    int32_t cw = vt->w >> clv, ch = vt->h >> clv;
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    VkRenderingAttachmentInfo ca;
    memset(&ca, 0, sizeof ca);
    ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    ca.imageView = (clv || cly || vt->layers > 1 || vt->levels > 1 || vt->is3d) ? vk_tex_slice_view(vt, clv, cly, vt->fmt) : vt->view;
    ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ca.loadOp = vt->has_content ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri;
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea.extent.width = (uint32_t)cw; ri.renderArea.extent.height = (uint32_t)ch;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    VkFormat fmt = vt->fmt;
    if (!vk_begin_rendering(cb, &ri, &fmt, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT)) { MISS(MS_CLRTEX); return; }
    vt->has_content = 1;
    int32_t rx = 0, ry = 0, rw = cw, rh = ch;
    if (region && region[3] > 0 && region[4] > 0) { rx = region[0]; ry = region[1]; rw = region[3]; rh = region[4]; }
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rw > cw - rx) rw = cw - rx;
    if (rh > ch - ry) rh = ch - ry;
    if (rw > 0 && rh > 0) {
        VkClearAttachment a;
        memset(&a, 0, sizeof a);
        a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        a.colorAttachment = 0;
        if (color) { a.clearValue.color.float32[0] = color[0]; a.clearValue.color.float32[1] = color[1]; a.clearValue.color.float32[2] = color[2]; a.clearValue.color.float32[3] = color[3]; }
        VkClearRect r;
        memset(&r, 0, sizeof r);
        r.rect.offset.x = rx; r.rect.offset.y = ry;
        r.rect.extent.width = (uint32_t)rw; r.rect.extent.height = (uint32_t)rh;
        r.layerCount = 1;
        ring_push(2, 0, (uint32_t)(color ? (uint32_t)(color[0] * 255.0f) : 0), 0, 0);
        vkCmdClearAttachments(cb, 1, &a, 1, &r);
    }
    vk_end_rendering(cb);
    vk_full_barrier(cb);
    g_clrtex_done++;
}

// ================================================================ fixed function enum maps (legacy tables)
static VkBlendFactor nvn_blend_factor(uint8_t f) {
    switch (f) {
        case 1: return VK_BLEND_FACTOR_ZERO;
        case 2: return VK_BLEND_FACTOR_ONE;
        case 3: return VK_BLEND_FACTOR_SRC_COLOR;
        case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7: return VK_BLEND_FACTOR_DST_ALPHA;
        case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9: return VK_BLEND_FACTOR_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
        case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
        case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp nvn_blend_op(uint8_t e) {
    switch (e) {
        case 2: return VK_BLEND_OP_SUBTRACT;
        case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 4: return VK_BLEND_OP_MIN;
        case 5: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}
static VkStencilOp nvn_stencil_op(uint8_t o) {
    switch (o) {
        case 2: return VK_STENCIL_OP_ZERO;
        case 3: return VK_STENCIL_OP_REPLACE;
        case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 6: return VK_STENCIL_OP_INVERT;
        case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}
static VkLogicOp nvn_logic_op(uint8_t e) {
    switch (e) {
        case 0: return VK_LOGIC_OP_CLEAR;
        case 1: return VK_LOGIC_OP_AND;
        case 2: return VK_LOGIC_OP_AND_REVERSE;
        case 3: return VK_LOGIC_OP_COPY;
        case 4: return VK_LOGIC_OP_AND_INVERTED;
        case 5: return VK_LOGIC_OP_NO_OP;
        case 6: return VK_LOGIC_OP_XOR;
        case 7: return VK_LOGIC_OP_OR;
        case 8: return VK_LOGIC_OP_NOR;
        case 9: return VK_LOGIC_OP_EQUIVALENT;
        case 10: return VK_LOGIC_OP_INVERT;
        case 11: return VK_LOGIC_OP_OR_REVERSE;
        case 12: return VK_LOGIC_OP_OR_INVERTED;
        case 13: return VK_LOGIC_OP_NAND;
        case 14: return VK_LOGIC_OP_SET;
        default: return VK_LOGIC_OP_COPY;
    }
}
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
        case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
        case 0x27: case 0x2C: case 0x2F: case 0x3E:
            return 2;
        case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
        case 0x28: case 0x2D: case 0x30:
            return 1;
        default: return 0;
    }
}

// ================================================================ pipeline cache
typedef struct MlnVkPipe {
    uint64_t hash;
    uint64_t program;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSetLayout sets[4];
    uint8_t state;  // 1 ok, 2 failed
    // b67: the attachment formats this pipeline was built for (the pass's views, see vk_pipe_get)
    VkFormat cf[MLN_MAX_COLOR_ATTACH];
    VkFormat df;
} MlnVkPipe;

static MlnVkPipe *g_pipes;
static uint32_t g_npipes, g_cpipes, g_pipefail;

static VkPipelineLayout vk_pipe_layout(const MlnShaderPair *pr, VkDescriptorSetLayout out[4]) {
    VkDescriptorSetLayout sets[4];
    memset(sets, 0, sizeof sets);
    const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    int last = -1;
    for (int s = 0; s < 4; s++) {
        VkBindingInfo bi[MLN_SHADER_MAX_BINDS * 2];
        int n = 0;
        for (int i = 0; i < pr->vs_nbinds; i++)
            if ((int)pr->vs_binds[i].set == s && n < MLN_SHADER_MAX_BINDS * 2) {
                bi[n].set = (uint32_t)s; bi[n].binding = pr->vs_binds[i].binding; bi[n].type = (VkDescriptorType)pr->vs_binds[i].type; n++;
            }
        for (int i = 0; i < pr->fs_nbinds; i++)
            if ((int)pr->fs_binds[i].set == s) {
                int dup = 0;
                for (int j = 0; j < n; j++) if (bi[j].binding == pr->fs_binds[i].binding) dup = 1;
                if (!dup && n < MLN_SHADER_MAX_BINDS * 2) {
                    bi[n].set = (uint32_t)s; bi[n].binding = pr->fs_binds[i].binding; bi[n].type = (VkDescriptorType)pr->fs_binds[i].type; n++;
                }
            }
        if (n) { sets[s] = vk_set_layout(bi, n, (uint32_t)s, stages); if (sets[s]) last = s; }
    }
    int nsets = last + 1;
    // b58: gaps must be EMPTY layouts, never VK_NULL_HANDLE.  Pairs with 0 VS binds and 2 FS binds (set 1 only) left
    // pSetLayouts[0] == NULL -> the driver crashed reading address 0 inside vkCreatePipelineLayout.
    for (int s = 0; s < nsets; s++)
        if (!sets[s]) sets[s] = vk_set_layout(NULL, 0, (uint32_t)s, stages);
    VkPipelineLayoutCreateInfo pli;
    memset(&pli, 0, sizeof pli);
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = (uint32_t)nsets;
    pli.pSetLayouts = nsets ? sets : NULL;
    for (int s = 0; s < 4; s++) out[s] = sets[s];
    VDBG("pipe_layout sets %p %p %p %p nsets=%d\n", (void *)sets[0], (void *)sets[1], (void *)sets[2], (void *)sets[3], nsets);
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VDBG("pipe_layout creating\n");
    if (vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
    VDBG("pipe_layout ok %p\n", (void *)pl);
    return pl;
}

static MlnVkPipe *vk_pipe_get(const MlnPipeKey *k, const MlnShaderPair *pr) {
    // b67: when a draw is recorded inside a begun pass the pipeline must match THAT pass's attachments.  The key's
    // color_format comes from the guest texture's format even for a slot whose image could not be made (NO VIEW slot):
    // vk_begin_render then drops the slot (7 attachments), but a pipeline built from the key would be made for 8 -> the
    // driver runs an 8-target pipeline against a 7-target pass (fragment writes to a target that is not there: GPU page
    // fault, the device-lost at the first 1600x900 G-buffer pass of the save load, b66).  Use the formats of the pass
    // the draw is actually in, and keep them in the pipeline cache entry: the same key can occur in a pass with and
    // without that slot's view (two different render passes).
    VkFormat cf[MLN_MAX_COLOR_ATTACH];
    memset(cf, 0, sizeof cf);
    bool in_pass = vk_rendering_active() && g_ra_ncolor;
    for (uint32_t t = 0; t < k->color_count && t < MLN_MAX_COLOR_ATTACH; t++) {
        if (in_pass && t < g_ra_ncolor) cf[t] = g_ra_cf[t];
        else cf[t] = k->color_format[t] ? vk_format(k->color_format[t]) : VK_FORMAT_UNDEFINED;
    }
    VkFormat dformat = k->has_depth ? vk_format(k->depth_format) : VK_FORMAT_UNDEFINED;
    if (in_pass) dformat = g_ra_dsf;  // the depth/stencil format of the pass (UNDEFINED: the pass has none)
    if (in_pass && (k->color_count != g_ra_ncolor || (k->has_depth != 0) != (g_ra_dsf != VK_FORMAT_UNDEFINED))) {
        static int mismatch_logged;
        if (mismatch_logged++ < 8)
            LOG("[mln] pipe/pass mismatch: key colors=%u depth=%d pass colors=%u fmt=%d (pipeline follows the pass)\n",
                (unsigned)k->color_count, k->has_depth, (unsigned)g_ra_ncolor, (int)g_ra_dsf);
    }
    for (uint32_t i = 0; i < g_npipes; i++)
        if (g_pipes[i].hash == k->hash && g_pipes[i].program == k->program && g_pipes[i].df == dformat &&
            !memcmp(g_pipes[i].cf, cf, sizeof cf))
            return &g_pipes[i];
    if (g_npipes == g_cpipes) {
        uint32_t cap = g_cpipes ? g_cpipes * 2 : 64;
        MlnVkPipe *n = (MlnVkPipe *)realloc(g_pipes, (size_t)cap * sizeof(MlnVkPipe));
        if (!n) return NULL;
        g_pipes = n; g_cpipes = cap;
    }
    MlnVkPipe e;
    memset(&e, 0, sizeof e);
    e.hash = k->hash; e.program = k->program;
    memcpy(e.cf, cf, sizeof cf); e.df = dformat;
    VkPipelineLayout layout = vk_pipe_layout(pr, e.sets);
    if (!layout) { g_pipefail++; e.state = 2; g_npipes++; g_pipes[g_npipes - 1] = e; return &g_pipes[g_npipes - 1]; }
    VkPipelineShaderStageCreateInfo stg[2];
    memset(stg, 0, sizeof stg);
    stg[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stg[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stg[0].module = (VkShaderModule)(uintptr_t)pr->vs_mod; stg[0].pName = "main";
    stg[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stg[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stg[1].module = (VkShaderModule)(uintptr_t)pr->fs_mod; stg[1].pName = "main";
    VkVertexInputBindingDescription vbd[MLN_MAX_VERTEX_STREAMS];
    VkVertexInputAttributeDescription vad[MLN_MAX_VERTEX_ATTRIBS];
    uint32_t nvb = 0, nva = 0;
    for (uint32_t s = 0; s < k->stream_count && s < MLN_MAX_VERTEX_STREAMS; s++) {
        vbd[nvb].binding = s; vbd[nvb].stride = k->stream_stride[s];
        vbd[nvb].inputRate = k->stream_divisor[s] ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
        nvb++;
    }
    for (uint32_t i = 0; i < k->attrib_count && i < MLN_MAX_VERTEX_ATTRIBS; i++) {
        if (!k->attrib_format[i] || k->attrib_stream[i] >= MLN_MAX_VERTEX_STREAMS) continue;
        VkFormat vf = vk_mln_vertex_format(k->attrib_format[i]);
        if (vf == VK_FORMAT_UNDEFINED) continue;
        vad[nva].location = i; vad[nva].binding = k->attrib_stream[i]; vad[nva].format = vf;
        vad[nva].offset = k->attrib_offset[i] >= 0 ? (uint32_t)k->attrib_offset[i] : 0u;
        nva++;
    }
    VkPipelineVertexInputStateCreateInfo vi;
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = nvb; vi.pVertexBindingDescriptions = nvb ? vbd : NULL;
    vi.vertexAttributeDescriptionCount = nva; vi.pVertexAttributeDescriptions = nva ? vad : NULL;
    VkPipelineInputAssemblyStateCreateInfo ia;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = (VkPrimitiveTopology)k->topology;
    ia.primitiveRestartEnable = k->prim_restart ? VK_TRUE : VK_FALSE;
    VkPipelineViewportStateCreateInfo vps;
    memset(&vps, 0, sizeof vps);
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.depthClampEnable = k->depth_clamp ? VK_TRUE : VK_FALSE;
    rs.rasterizerDiscardEnable = k->raster_discard ? VK_TRUE : VK_FALSE;
    rs.polygonMode = k->poly_mode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.cullMode = k->cull == 1 ? VK_CULL_MODE_FRONT_BIT : k->cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    {
        // legacy: ccw = poly[1] == 1 (front face counter-clockwise); front_ccw = (ccw != flip_y)
        bool ccw = k->front_face == 1;
        bool flip_y = (mlnShimWindowOrigin() == 0);
        rs.frontFace = (ccw != flip_y) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    }
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ms.alphaToCoverageEnable = k->alpha_to_coverage ? VK_TRUE : VK_FALSE;
    VkPipelineDepthStencilStateCreateInfo dss;
    memset(&dss, 0, sizeof dss);
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = k->depth_test ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = k->depth_write ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = nvn_compare_fn(k->depth_func);
    dss.stencilTestEnable = k->stencil_test ? VK_TRUE : VK_FALSE;
    dss.front.failOp = nvn_stencil_op(k->front_fail); dss.front.passOp = nvn_stencil_op(k->front_zpass);
    dss.front.depthFailOp = nvn_stencil_op(k->front_zfail); dss.front.compareOp = nvn_compare_fn(k->front_func);
    dss.front.compareMask = k->stencil_read_mask; dss.front.writeMask = k->stencil_write_mask; dss.front.reference = k->stencil_ref;
    dss.back.failOp = nvn_stencil_op(k->back_fail); dss.back.passOp = nvn_stencil_op(k->back_zpass);
    dss.back.depthFailOp = nvn_stencil_op(k->back_zfail); dss.back.compareOp = nvn_compare_fn(k->back_func);
    dss.back.compareMask = k->stencil_read_mask; dss.back.writeMask = k->stencil_write_mask; dss.back.reference = k->stencil_ref;
    VkPipelineColorBlendAttachmentState cba[MLN_MAX_COLOR_ATTACH];
    memset(cba, 0, sizeof cba);
    uint32_t nc = k->color_count ? k->color_count : 1;
    if (nc > MLN_MAX_COLOR_ATTACH) nc = MLN_MAX_COLOR_ATTACH;
    for (uint32_t t = 0; t < nc; t++) {
        cba[t].blendEnable = ((k->blend_enable_mask >> t) & 1) ? VK_TRUE : VK_FALSE;
        cba[t].srcColorBlendFactor = nvn_blend_factor(k->blend[t].src_c);
        cba[t].dstColorBlendFactor = nvn_blend_factor(k->blend[t].dst_c);
        cba[t].colorBlendOp = nvn_blend_op(k->blend[t].op_c);
        cba[t].srcAlphaBlendFactor = nvn_blend_factor(k->blend[t].src_a);
        cba[t].dstAlphaBlendFactor = nvn_blend_factor(k->blend[t].dst_a);
        cba[t].alphaBlendOp = nvn_blend_op(k->blend[t].op_a);
        cba[t].colorWriteMask = (VkColorComponentFlags)k->write_mask[t];
    }
    VkPipelineColorBlendStateCreateInfo cb;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    // legacy: logic op (NVN 0..15) only when enabled; NVN default 3 = COPY -> off
    cb.logicOpEnable = (k->logic_op != 0 && k->logic_op != 3) ? VK_TRUE : VK_FALSE;
    cb.logicOp = nvn_logic_op(k->logic_op);
    cb.attachmentCount = nc;
    cb.pAttachments = cba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo rci;
    memset(&rci, 0, sizeof rci);
    rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rci.colorAttachmentCount = k->color_count;
    rci.pColorAttachmentFormats = k->color_count ? cf : NULL;
    rci.depthAttachmentFormat = dformat;
    VkGraphicsPipelineCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    ci.pNext = &rci;
    ci.stageCount = 2; ci.pStages = stg;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vps;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &dss;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &ds;
    ci.layout = layout;
    // b56: the PipelineRenderingCreateInfo may only ride pNext when the pipeline targets dynamic rendering.  Maleoon
    // has no dynamic rendering (classic render passes): legacy drops it (pi.pNext = ri.pNext == NULL) and sets
    // renderPass instead.  Passing both crashed the driver inside vkCreateGraphicsPipelines (read of 0).
    if (g_vk.dyn_render) {
        rci.stencilAttachmentFormat = VK_FORMAT_UNDEFINED;
        ci.pNext = &rci;
        ci.renderPass = VK_NULL_HANDLE;
    } else {
        ci.pNext = NULL;
        VDBG("pipe rp compat ncolor=%u cf0=%d cf1=%d df=%d\n", k->color_count, (int)cf[0], (int)cf[1], (int)dformat);
        ci.renderPass = vk_rp_compat(k->color_count, cf, dformat, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
        VDBG("pipe rp compat ok %p\n", (void *)ci.renderPass);
    }
    ci.subpass = 0;
    e.layout = layout;
    VDBG("pipe create nc=%u cf0=%d df=%d nva=%u nvb=%u layout=%p\n", k->color_count, (int)cf[0], (int)dformat, nva, nvb,
         (void *)layout);
    VkResult vr = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &e.pipe);
    VDBG("pipe created vr=%d pipe=%p\n", (int)vr, (void *)e.pipe);
    if (vr != VK_SUCCESS) {
        g_pipefail++;
        if (g_pipe_fail_logged++ < 8)
            LOG("[mln] pipeline fail vr=%d nc=%u cf0=%d df=%d topo=%u attribs=%u streams=%u prog=%llx\n", (int)vr,
                k->color_count, (int)cf[0], (int)dformat, k->topology, nva, nvb, (unsigned long long)k->program);
        e.state = 2;
    } else e.state = 1;
    g_npipes++;
    g_pipes[g_npipes - 1] = e;
    return &g_pipes[g_npipes - 1];
}

// ================================================================ descriptor binding + draw
// b62: NVN shader stage index is 0 = vertex, 1 = fragment (legacy exec.c indexes st.tex[stage] with the raw argument
// of nvnCommandBufferBindTexture and reads fragment textures at st.tex[1]; the trace's BindUniformBuffer stages are
// 0/1/2/5).  b61 had 1/2 here, so every FS lookup read an empty slot (dummy UBOs, unbound images: descmiss ~1/draw)
// and every VS lookup read the fragment's bindings.
static int st_slot(int is_fs) { return is_fs ? 1 : 0; }

static void desc_write_buf(VkWriteDescriptorSet *w, VkDescriptorSet ds, uint32_t binding, VkDescriptorType ty,
                           VkDescriptorBufferInfo *bi, VkBuffer buf, uint64_t off, uint64_t range) {
    memset(w, 0, sizeof *w);
    w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w->dstSet = ds; w->dstBinding = binding; w->descriptorCount = 1; w->descriptorType = ty;
    bi->buffer = buf; bi->offset = off; bi->range = range;
    w->pBufferInfo = bi;
}

// b63: descriptor sources are resolved with legacy's cbuf_info / texture_info / shader_texture_handle rules:
//   uniform binding b (translator's CB index): 0 = driver constant buffer (the stage's storage-buffer table at
//     0x110 + 0x100 * (fs ? 4 : 0), legacy exec.c:5877), 1 = inline compiler constants (code + const_offset),
//     3..18 = nvnCommandBufferBindUniformBuffer slot b - 3, anything else = zeros;
//   sampled binding 32 + i: the nvn texture unit is (handle_offset - 0x20) / 8 (MlnShaderTexSrc), NOT i; bindless
//     textures read their handle from a constant buffer word (not resolved in MLN yet: counted in g_desc_bindless).
static uint32_t g_desc_bindless;

// b74: shader global memory (LDG/STG) - legacy's Android/OHOS path (exec.c gcopy_prepare): the storage buffers bound to
// the draw's stages (4 KB margin before each, nearby ranges merged) are copied by the CPU into a transient buffer (GFast,
// binding 21) and the GMap table (binding 20) points at them; the translated shader's gfind() turns a heap offset into a
// word index there.  Before this MLN bound a 64 KB zero stand-in and translated with base/size 0: every global load read
// zero - BOTW's UI text is drawn by a vertex shader that reads its glyph vertices from the heap that way (no text).
#define MLN_GMAP_MAX 32  // == GMAP_MAX in maxwell/shader.h (b104: was 64 -> the count slot gmap[32].x read 0: no text)
static VkSpan g_gfast;           // this draw's copy (GFast)
static uint32_t g_gfast_bytes;   // its size
static VkSpan g_gmap_span;       // this draw's table (GMap, uvec4[MLN_GMAP_MAX+1])
static uint32_t g_gmap_n;        // entries in it
static uint32_t g_gmap_tab[(MLN_GMAP_MAX + 1) * 4];
static uint32_t g_gmem_draws, g_gmem_kb;

static void gmem_prepare(const MlnLowerState *st, const MlnShaderPair *sp) {
    g_gfast = (VkSpan){0}; g_gmap_span = (VkSpan){0}; g_gmap_n = 0; g_gfast_bytes = 0;
    if (!((sp->vs_gmemf | sp->fs_gmemf) & 1) || !((sp->vs_gmemf | sp->fs_gmemf) & 4)) return;
    memset(g_gmap_tab, 0, sizeof g_gmap_tab);
    struct { uint64_t lo, hi; } r[32];
    int n = 0;
    for (int s = 0; s < 2; s++) {
        if (s == 0 ? !(sp->vs_gmemf & 1) : !(sp->fs_gmemf & 1)) continue;
        int slot = st_slot(s);
        for (int i = 0; i < 16 && n < 32; i++) {  // heap offsets, 256-aligned, 4 KB margin before (legacy gcopy_ranges)
            const MlnLowerBufBind *sb = &st->ssbo[slot][i];
            uint64_t a = sb->valid ? sb->addr : 0, sz = sb->size;
            if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > HEAP_MAX) continue;
            uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
            lo = lo > 4096 ? (lo - 4096) & ~255ull : 0;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
            r[k].lo = lo; r[k].hi = hi;
        }
    }
    if (!n) return;
    int m = 0;
    for (int i = 0; i < n; i++) {  // merged (a table entry costs more than a small gap)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    if (m > MLN_GMAP_MAX) m = MLN_GMAP_MAX;
    uint64_t total = 0;
    for (int i = 0; i < m; i++) total += (r[i].hi - r[i].lo + 255) & ~255ull;
    if (total > (64ull << 20)) { g_gmem_draws++; return; }  // (too much: those loads read zero, as before)
    g_gfast = vk_transient(total, 256);
    if (!g_gfast.buf || !g_gfast.ptr) { g_gfast = (VkSpan){0}; g_gmem_draws++; return; }
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (HEAP_BASE + r[i].hi > HEAP_BASE + HEAP_MAX) r[i].hi = HEAP_MAX, len = r[i].hi - r[i].lo;
        memcpy((uint8_t *)g_gfast.ptr + off, (const void *)(uintptr_t)(HEAP_BASE + r[i].lo), len);
        g_gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        g_gmap_tab[i * 4 + 1] = (uint32_t)len;
        g_gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    g_gmap_tab[MLN_GMAP_MAX * 4] = (uint32_t)m;
    g_gfast_bytes = (uint32_t)total;
    g_gmap_n = (uint32_t)m;
    g_gmap_span = vk_transient(sizeof g_gmap_tab, 256);
    if (g_gmap_span.buf && g_gmap_span.ptr) memcpy(g_gmap_span.ptr, g_gmap_tab, sizeof g_gmap_tab);
    else g_gmap_span = (VkSpan){0};
    g_gmem_draws++;
    if (g_gmem_draws <= 8 || g_gmem_draws == 64 || g_gmem_draws == 1024)
        LOG("[mln] gmem: draw #%u copies %d range(s) %u KB (GFast), vs=%x fs=%x r0=%llx+%llx sb0=%llx+%llx\n", g_gmem_draws, m, (unsigned)(total >> 10),
            sp->vs_gmemf, sp->fs_gmemf, (unsigned long long)r[0].lo, (unsigned long long)(r[0].hi - r[0].lo),
            (unsigned long long)(st->ssbo[0][0].valid ? st->ssbo[0][0].addr : 0), (unsigned long long)st->ssbo[0][0].size);
    g_gmem_kb += (uint32_t)(total >> 10);
}

static void vk_desc_bind(VkCommandBuffer cb, const MlnVkPipe *p, const MlnShaderPair *sp, const MlnLowerState *st) {
    uint32_t max_ubo = g_vk.props.limits.maxUniformBufferRange ? g_vk.props.limits.maxUniformBufferRange : 65536;
    uint32_t max_ssbo = g_vk.props.limits.maxStorageBufferRange ? g_vk.props.limits.maxStorageBufferRange : 134217728;
    for (int s = 0; s < 4; s++) {
        if (!p->sets[s]) continue;
        MlnShaderBind bl[MLN_SHADER_MAX_BINDS * 2]; int n = 0; uint8_t fs[MLN_SHADER_MAX_BINDS * 2];
        for (int stg = 0; stg < 2; stg++) {
            const MlnShaderBind *sb = stg ? sp->fs_binds : sp->vs_binds;
            int nb = stg ? sp->fs_nbinds : sp->vs_nbinds;
            for (int i = 0; i < nb && n < MLN_SHADER_MAX_BINDS * 2; i++) {
                if ((int)sb[i].set != s) continue;
                int dup = 0;
                for (int j = 0; j < n; j++) if (bl[j].binding == sb[i].binding) dup = 1;
                if (!dup) { bl[n] = sb[i]; fs[n] = (uint8_t)stg; n++; }
            }
        }
        if (!n) continue;
        VDBG("desc set=%d nb=%d layout=%p\n", s, n, (void *)p->sets[s]);
        VkDescriptorSet ds = vk_alloc_set(p->sets[s]);
        if (!ds) { MISS(MS_DESC_ALLOC); continue; }
        VkDescriptorBufferInfo binfo[MLN_SHADER_MAX_BINDS * 2];
        VkDescriptorImageInfo iinfo[MLN_SHADER_MAX_BINDS * 2];
        VkWriteDescriptorSet wr[MLN_SHADER_MAX_BINDS * 2];
        memset(wr, 0, sizeof wr);
        memset(binfo, 0, sizeof binfo);
        memset(iinfo, 0, sizeof iinfo);
        int nw = 0;
        for (int i = 0; i < n; i++) {
            uint32_t b = bl[i].binding;
            VkDescriptorType ty = (VkDescriptorType)bl[i].type;
            int stg = fs[i];
            int slot = st_slot(stg);
            const uint32_t *cbsz = stg ? sp->fs_cbuf_size : sp->vs_cbuf_size;
            if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                VkSpan spn = {0};
                uint32_t range = 0;
                if (b == 18) {  // RScale table (translated shaders): identity scales
                    spn = rscale_identity_span();
                    range = 66 * 16;
                } else if (b == 19) {  // Tint (float4[2]): zeros = untouched
                    spn = zero_span(0);
                    range = 32;
                } else if (b == 23) {  // CBPATCH window table
                    spn = zero_span(0);
                    range = 16 + 64 * 16;
                } else if (b == 20 && g_gmap_span.buf) {  // b74: GMap table of this draw's GFast copy (gmem_prepare)
                    spn = g_gmap_span;
                    range = (uint32_t)sizeof g_gmap_tab;
                } else if (b == 1) {  // inline compiler constants (legacy cbuf_info k == 1)
                    uint32_t sz = stg ? sp->fs_const_size : sp->vs_const_size;
                    uint64_t ca = stg ? sp->fs_const_addr : sp->vs_const_addr;
                    if (sz < cbsz[1]) sz = cbsz[1];
                    if (!sz) sz = 16;
                    if (ca && sz <= (1u << 20)) { spn = span_copy(ca, sz, 256); range = sz; }
                } else if (b == 0) {  // driver constant buffer: the stage's storage-buffer table
                    uint32_t sz = cbsz[0] ? cbsz[0] : 256;
                    if (sz > 0x800) sz = 0x800;
                    if (sz < 16) sz = 16;
                    VkSpan sp = vk_transient(sz, 256);
                    if (sp.buf && sp.ptr) {
                        memset(sp.ptr, 0, sz);
                        uint32_t base = 0x110 + 0x100 * (stg ? 4 : 0);
                        for (int q = 0; q < 16; q++) {
                            uint32_t off = base + 16u * (uint32_t)q;
                            if (off + 12 > sz) break;
                            const MlnLowerBufBind *sb2 = &st->ssbo[slot][q];
                            uint32_t *e = (uint32_t *)((uint8_t *)sp.ptr + off);
                            uint64_t a = sb2->valid ? sb2->addr : 0;
                            e[0] = (uint32_t)a; e[1] = (uint32_t)(a >> 32); e[2] = sb2->valid ? sb2->size : 0;
                        }
                        spn = sp; range = sz;
                    }
                } else if (b >= 3 && b < 3 + MLN_LOWER_UNI_SLOTS) {
                    const MlnLowerBufBind *ub = &st->uni[slot][b - 3];
                    uint32_t sz = cbsz[b] ? cbsz[b] : 256;
                    if (ub->valid && ub->addr) {
                        range = ub->size ? ub->size : 256;
                        if (range > sz) range = sz;
                        if (range > max_ubo) range = max_ubo;
                        if (range < 16) range = 16;
                        spn = span_copy(ub->addr, range, 256);
                    } else {
                        if (sz > (64u << 10)) sz = 64u << 10;
                        if (sz > max_ubo) sz = max_ubo;
                        spn = zero_span(1);
                        range = sz < 16 ? 16 : sz;
                        g_desc_fix++;
                        if (g_desc_fix <= 6) LOG("[mln] desc: unbound UBO set=%d binding=%u (cbuf, stage=%d) -> zeros %u\n", s, b, stg, range);
                    }
                } else {
                    uint32_t sz = (b < 18 && cbsz[b]) ? cbsz[b] : 256;
                    if (sz > (64u << 10)) sz = 64u << 10;
                    spn = zero_span(1);
                    range = sz < 16 ? 16 : sz;
                    g_desc_fix++;
                    if (g_desc_fix <= 6) LOG("[mln] desc: zero UBO set=%d binding=%u stage=%d\n", s, b, stg);
                }
                if (!spn.buf) { spn = zero_span(1); range = range ? range : 64; if (range < 16) range = 16; }
                if (range > max_ubo) range = max_ubo;
                desc_write_buf(&wr[nw], ds, b, ty, &binfo[nw], spn.buf, spn.off, range ? range : 16);
                nw++;
            } else if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
                VkSpan spn = {0};
                uint32_t range = 0;
                if (b == 21 && g_gfast.buf) {  // b74: GFast - this draw's copy of the stages' storage buffers (gmem_prepare)
                    spn = g_gfast;
                    range = g_gfast_bytes;
                } else if (b == 17 || b == 21 || b == 22 || b == 20) {
                    // GMem / GFast / GMiss / GMap: MLN does not route global memory to the guest heap (yet): zero stand-in
                    spn = zero_span(1);
                    range = (b == 22) ? 4096 : (b == 20 ? (uint32_t)((GMAP_MAX + 1) * 16) : (64u << 10));
                    if (b == 17 && g_gmem_pairs++ == 0) LOG("[mln] gmem: shader uses global memory (LDG/STG): zero buffer bound\n");
                } else if (b < MLN_LOWER_SSBO_SLOTS) {
                    const MlnLowerBufBind *sb2 = &st->ssbo[slot][b];
                    if (sb2->valid && sb2->addr) {
                        range = sb2->size ? sb2->size : 256;
                        if (range > max_ssbo) range = max_ssbo;
                        spn = span_copy(sb2->addr, range, 256);
                    }
                }
                if (!spn.buf) {
                    spn = zero_span(1); range = range ? range : 64;
                    if (range > (64u << 10)) range = 64u << 10;
                    g_desc_fix++;
                    if (g_desc_fix <= 6) LOG("[mln] desc: dummy SSBO set=%d binding=%u stage=%d\n", s, b, stg);
                }
                desc_write_buf(&wr[nw], ds, b, ty, &binfo[nw], spn.buf, spn.off, range ? range : 16);
                nw++;
            } else if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                       ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                uint32_t ti = b >= 32 ? b - 32 : b;
                const MlnShaderTexSrc *tx = (b >= 32 && ti < MLN_SHADER_MAX_TEX) ? &(stg ? sp->fs_tex : sp->vs_tex)[ti] : NULL;
                const MlnLowerTexBind *tb = NULL;
                if (tx && tx->bindless) {
                    g_desc_bindless++;
                    if (g_desc_bindless <= 6)
                        LOG("[mln] desc: bindless image set=%d binding=%u stage=%d cbuf=%u off=%#x (not resolved yet)\n", s, b, stg,
                            tx->cbuf, tx->off);
                } else {
                    int tslot = (tx && tx->slot != 0xffff) ? (int)tx->slot : (int)ti;
                    tb = (tslot >= 0 && tslot < MLN_LOWER_TEX_SLOTS) ? &st->tex[slot][tslot] : NULL;
                    if (tb && !tb->valid) tb = &st->tex[slot ^ 1][tslot];
                }
                MlnVkTex *vt = (tb && tb->texture) ? vk_tex_get(tb->texture) : NULL;
                if (!vt) {
                    g_desc_miss++;
                    if (g_desc_miss <= 6) {
                        LOG("[mln] desc: MISSING image set=%d binding=%u stage=%d ti=%u tslot=%d valid=%d handle=%x tex=%p", s, b,
                            stg, ti, tx ? (int)tx->slot : -1, tb ? (int)tb->valid : -1, tb ? tb->handle : 0u,
                            tb ? (void *)tb->texture : NULL);
                        LOG("[mln] desc:   bound texture slots of stage %d:", stg);
                        for (int q = 0; q < MLN_LOWER_TEX_SLOTS; q++)
                            if (st->tex[slot][q].valid) LOG("[mln] desc:     slot %d handle=%x tex=%p", q, st->tex[slot][q].handle,
                                                             (void *)st->tex[slot][q].texture);
                    }
                    iinfo[nw].sampler = vk_smp_for(tb ? tb->sampler : NULL);
                    iinfo[nw].imageView = vk_dummy_view(1);  // TEXTYPE_2D
                    iinfo[nw].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                    memset(&wr[nw], 0, sizeof wr[nw]);
                    wr[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    wr[nw].dstSet = ds; wr[nw].dstBinding = b; wr[nw].descriptorCount = 1;
                    wr[nw].descriptorType = ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    wr[nw].pImageInfo = &iinfo[nw];
                    nw++;
                    continue;
                }
                if (tb && tb->has_view && (tb->view.setmask & 3u)) {  // b150 probe: a sampled view that restricts layers / levels
                    g_prt_txbv++;
                    if (g_prt_txbv <= 16)
                        LOG("[mln] txbindview#%u tex=%x/%ux%uL%u sm=%x lay=%d..%d lvl=%d..%d stg=%d\n", g_prt_txbv, tb->texture->format,
                            (unsigned)tb->texture->width, (unsigned)tb->texture->height, (unsigned)tb->texture->layers, tb->view.setmask,
                            (int)tb->view.layer_min, (int)tb->view.layer_max, (int)tb->view.level_min, (int)tb->view.level_max, stg);
                }
                // b154 probe: sampled views that really restrict something
                if (tx) g_txv_type[tx->type < 8 ? tx->type : 8]++;
                if (tb && tb->has_view) {
                    const MlnTextureView *tv = &tb->view;
                    const MlnTexture *m2 = tb->texture;
                    int lrest = 0, vrest = 0;
                    if (tv->setmask & 2) {
                        int fl = vt->is3d ? (int)vt->d3 : (int)vt->layers;
                        int lo = tv->layer_min < 0 ? 0 : tv->layer_min;
                        int hi = tv->layer_max < 0 ? fl - 1 : tv->layer_max;
                        if (lo > 0 || hi < fl - 1) lrest = 1;
                    }
                    if (tv->setmask & 1) {
                        int lo = tv->level_min < 0 ? 0 : tv->level_min;
                        int hi = tv->level_max < 0 ? (int)vt->levels - 1 : tv->level_max;
                        if (lo > 0 || hi < (int)vt->levels - 1) vrest = 1;
                    }
                    if (lrest) g_txv_lrest++;
                    if (vrest) g_txv_vrest++;
                    if (lrest || vrest || vt->is3d) {
                        g_txv_nz++;
                        if (g_txv_nz <= 16)
                            LOG("[mln] txview-nz#%u fmt=%x %ux%u%s%u L%u is3d=%u sm=%x lay=%d..%d lvl=%d..%d type=%u stg=%d lrest=%d vrest=%d\n",
                                g_txv_nz, m2->format, (unsigned)m2->width, (unsigned)m2->height, vt->is3d ? "x" : "L",
                                vt->is3d ? vt->d3 : vt->layers, vt->levels, vt->is3d, tv->setmask, (int)tv->layer_min,
                                (int)tv->layer_max, (int)tv->level_min, (int)tv->level_max, tx ? (unsigned)tx->type : 99u, stg, lrest, vrest);
                    }
                }
                if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) iinfo[nw].sampler = VK_NULL_HANDLE;
                else iinfo[nw].sampler = vk_smp_for(tb ? tb->sampler : NULL);
                // b98: the view type must match the shader-declared dimensionality (array sampler -> array view)
                if (tx && tx->type == TEXTYPE_3D && !vt->is3d) {  // (should not happen: sampler3D on a non-3D target)
                    iinfo[nw].imageView = vk_tex_arr_view(vt, tb);
                } else if (vt->is3d && !(tx && tx->type == TEXTYPE_3D)) {
                    // b153: a 3D target read through a 2D sampler: a slice of it (legacy: type mismatch would be a dummy)
                    uint32_t sly = 0;
                    if (tb->has_view && (tb->view.setmask & 2) && tb->view.layer_min >= 0) sly = (uint32_t)tb->view.layer_min;
                    iinfo[nw].imageView = vk_tex_slice_view(vt, 0, sly, vt->fmt);
                } else {
                    iinfo[nw].imageView = (tx && (tx->type == TEXTYPE_2D_ARRAY || tx->type == TEXTYPE_CUBE_ARRAY))
                                              ? vk_tex_arr_view(vt, tb)
                                              : vk_tex_swz_view(vt, tb);
                }
                iinfo[nw].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                memset(&wr[nw], 0, sizeof wr[nw]);
                wr[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wr[nw].dstSet = ds; wr[nw].dstBinding = b; wr[nw].descriptorCount = 1;
                wr[nw].descriptorType = ty;
                wr[nw].pImageInfo = &iinfo[nw];
                nw++;
            }
        }
        if (!nw) continue;
        vkUpdateDescriptorSets(g_vk.dev, (uint32_t)nw, wr, 0, NULL);
        uint32_t offs[1] = {0};
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, (uint32_t)s, 1, &ds, 0, offs);
    }
}

// shader pair lookup with a small direct cache (program pointer + flags), so the mutex in mlnShaderPair is taken only
// on a new program / new flags combination
typedef struct MlnShPairCache {
    const MlnProgram *pr;
    const MlnShaderStage *vs, *fs;
    uint64_t flags;
    const MlnShaderPair *sp;
} MlnShPairCache;
static MlnShPairCache g_spc[8];
static uint32_t g_spc_next;

static const MlnShaderPair *shader_pair_for(const MlnProgram *pr, const MlnShaderStage *vs, const MlnShaderStage *fs,
                                            uint64_t flags) {
    for (int i = 0; i < 8; i++)
        if (g_spc[i].pr == pr && g_spc[i].vs == vs && g_spc[i].fs == fs && g_spc[i].flags == flags &&
            g_spc[i].vs->code_addr == vs->code_addr && g_spc[i].fs->code_addr == fs->code_addr)
            return g_spc[i].sp;
    const MlnShaderPair *sp = mlnShaderPair(vs->code_addr, vs->code_size ? (uint32_t)vs->code_size : 0x10000u, vs->const_size,
                                            vs->const_addr, vs->const_size, fs->code_addr,
                                            fs->code_size ? (uint32_t)fs->code_size : 0x10000u, fs->const_size, fs->const_addr,
                                            fs->const_size, flags);
    MlnShPairCache *c = &g_spc[g_spc_next++ & 7];
    c->pr = pr; c->vs = vs; c->fs = fs; c->flags = flags; c->sp = sp;
    return sp;
}

static VkSpan vb_span_for(const MlnPipeKey *k, const MlnLowerDraw *d, const MlnLowerState *st, uint32_t s) {
    const MlnLowerVb *vb = &st->vb[s];
    if (!vb->bound || !vb->addr) return (VkSpan){0};
    uint32_t stride = k ? k->stream_stride[s] : 0;
    uint64_t maxoff = 0;
    if (k) {
        for (uint32_t i = 0; i < k->attrib_count && i < MLN_MAX_VERTEX_ATTRIBS; i++)
            if (k->attrib_stream[i] == s && k->attrib_offset[i] > 0)
                if ((uint64_t)k->attrib_offset[i] + 16 > maxoff) maxoff = (uint64_t)k->attrib_offset[i] + 16;
    }
    uint64_t sz;
    if (d->indexed) {
        sz = vb->size ? vb->size : (maxoff + (uint64_t)(stride ? stride : 16) * 1024);
    } else {
        uint32_t ic = d->instance_count ? d->instance_count : 1;
        uint32_t div = k ? k->stream_divisor[s] : 0;
        uint64_t cnt = div ? (uint64_t)ic : (uint64_t)d->first_vertex + d->vertex_count;
        sz = cnt * (stride ? stride : 16) + maxoff + 16;
    }
    if (sz < 64) sz = 64;
    if (vb->size && sz > (uint64_t)vb->size + 4096) sz = (uint64_t)vb->size + 4096;
    if (sz > (48u << 20)) sz = 48u << 20;
    g_vb_copies++;
    return span_copy(vb->addr, (uint32_t)sz, 256);
}

// b85: LARECOMP_MLN_DUMPFS=<first-8-hex of fs key> dumps the draw state + input bytes of that program's draws (6 times)
// b127: LARECOMP_MLN_DF_FULL=<bytes> raises the per-hex-dump cap from 1024 (default) so the dump also carries the full
//       index buffer, all vertex streams (vb0..3 = their whole bound size) and the full uniform blocks (e.g. 64 KB cap).
static int g_df_on = -1;
static uint64_t g_df_key;
static int g_df_n;
static uint32_t g_df_cap = 1024;
static void df_hex(const char *tag, uint64_t addr, uint32_t n) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
    char b[3 * 64 + 4];
    uint32_t lim = n < g_df_cap ? n : g_df_cap;
    for (uint32_t base = 0; base < lim; base += 64) {
        int o = 0;
        for (uint32_t i = 0; base + i < lim && i < 64; i++) o += snprintf(b + o, sizeof b - (size_t)o, "%02x", p[base + i]);
        LOG("[mln] dfsk %s+%x @%llx: %s\n", tag, base, (unsigned long long)(addr + base), b);
    }
}
static uint32_t g_frames;  // (defined with the present counters below; used by draw_dump_state's *_FROM gate)
static void draw_dump_state(const MlnLowerDraw *d, const MlnLowerState *st, const MlnShaderPair *sp, const MlnPipeKey *k,
                            uint64_t fskey) {
    if (g_df_on < 0) {
        const char *e = getenv("LARECOMP_MLN_DUMPFS");
        g_df_on = (e && *e) ? 1 : 0;
        if (g_df_on) g_df_key = strtoull(e, NULL, 16);
        const char *ce = getenv("LARECOMP_MLN_DF_FULL");  // b127
        if (ce && *ce) g_df_cap = (uint32_t)strtoul(ce, NULL, 0);
        if (g_df_cap < 1024) g_df_cap = 1024;
        if (g_df_cap > (64u << 20)) g_df_cap = 64u << 20;
    }
    {   // b89: LARECOMP_MLN_DUMPFS_FROM=<g_frames>: only dump from that rendered frame on (skip the boot/warm-up hits)
        const char *fe = getenv("LARECOMP_MLN_DUMPFS_FROM");
        if (fe && *fe && (uint32_t)atoi(fe) > 0 && g_frames < (uint32_t)atoi(fe)) return;
    }
    if (!g_df_on || g_df_n >= 6) return;
    if ((uint32_t)(fskey >> 32) != (uint32_t)g_df_key) return;
    g_df_n++;
    LOG("[mln] dfsk #%d n=%u inst=%u it=%u fv=%u fi=%u flags=%llx vs=%llx fs=%llx gmem=%x/%x cbsz0=%u/%u cbsz1=%u/%u vsc=%llx+%u fsc=%llx+%u vb0=%llx/%u/%u s0=%u\n",
        g_df_n, d->indexed ? d->index_count : d->vertex_count, d->instance_count, d->index_type, d->first_vertex,
        d->first_index, sp->flags, (unsigned long long)sp->vs_code, (unsigned long long)sp->fs_code, sp->vs_gmemf,
        sp->fs_gmemf, sp->vs_cbuf_size[0], sp->fs_cbuf_size[0], sp->vs_cbuf_size[1], sp->fs_cbuf_size[1],
        (unsigned long long)sp->vs_const_addr, sp->vs_const_size, (unsigned long long)sp->fs_const_addr, sp->fs_const_size,
        (unsigned long long)st->vb[0].addr, st->vb[0].size, st->vb[0].stride, k ? k->stream_stride[0] : 0);
    if (k) {  // b125: all attribs + all streams (was: first 4 only - attrs 4..8 are the bone idx/uv of skinned meshes)
        char ab[256];
        int aw = 0;
        ab[0] = 0;
        for (uint32_t i = 0; i < k->attrib_count && i < MLN_MAX_VERTEX_ATTRIBS && aw < (int)sizeof ab - 24; i++)
            aw += snprintf(ab + aw, sizeof ab - (size_t)aw, "%s%u:%x@%d/s%u", i ? "," : "", i, k->attrib_format[i],
                           k->attrib_offset[i], k->attrib_stream[i]);
        LOG("[mln] dfsk attrs na=%u ns=%u mode=%u topo=%u %s\n", k->attrib_count, k->stream_count, d->mode, k->topology, ab);
        for (uint32_t s = 0; s < MLN_MAX_VERTEX_STREAMS && (s < k->stream_count || st->vb[s].bound); s++)
            LOG("[mln] dfsk strm%u stride=%u div=%u bound=%u addr=%llx size=%u\n", s, k->stream_stride[s],
                k->stream_divisor[s], st->vb[s].bound, (unsigned long long)st->vb[s].addr, st->vb[s].size);
    }
    for (int s = 0; s < 2; s++) {
        for (int i = 0; i < 4; i++)
            LOG("[mln] dfsk ssbo[%d][%d] valid=%u addr=%llx size=%u\n", s, i, st->ssbo[s][i].valid,
                (unsigned long long)st->ssbo[s][i].addr, st->ssbo[s][i].size);
        for (int i = 0; i < 16; i++)
            if (st->uni[s][i].valid)
                LOG("[mln] dfsk uni[%d][%d] (cb%u) addr=%llx size=%u\n", s, i, i + 3, (unsigned long long)st->uni[s][i].addr,
                    st->uni[s][i].size);
    }
    LOG("[mln] dfsk gfast=%u gmap_n=%u\n", g_gfast_bytes, g_gmap_n);
    if (g_gmap_n) LOG("[mln] dfsk gmap[0] lo=%x len=%x off=%x\n", g_gmap_tab[0], g_gmap_tab[1], g_gmap_tab[2]);
    if (st->ssbo[0][0].valid && st->ssbo[0][0].addr) df_hex("ssbo00", st->ssbo[0][0].addr, st->ssbo[0][0].size < 1024 ? st->ssbo[0][0].size : 1024);
    if (g_gfast.ptr) df_hex("gfast", (uint64_t)(uintptr_t)g_gfast.ptr, 64);
    if (g_gfast.ptr && st->ssbo[0][0].valid && g_gmap_n) {
        uint64_t off = (st->ssbo[0][0].addr - HEAP_BASE) - (uint64_t)g_gmap_tab[0];
        if (off + 64 <= g_gfast_bytes) df_hex("gfast@ssbo0", (uint64_t)(uintptr_t)g_gfast.ptr + off, g_gfast_bytes - (uint32_t)off < 512 ? g_gfast_bytes - (uint32_t)off : 512);
    }
    for (int s = 0; s < MLN_MAX_VERTEX_STREAMS && s < 4; s++) {
        if (!st->vb[s].bound || !st->vb[s].addr) continue;
        char tg[16];
        snprintf(tg, sizeof tg, "vb%d", s);
        // b127: with LARECOMP_MLN_DF_FULL the whole bound stream is dumped (was: 128 B = first 16 vertices of stride 8)
        uint32_t vbwd = g_df_cap > 1024 ? (st->vb[s].size ? st->vb[s].size : 128) : 128;
        df_hex(tg, st->vb[s].addr, vbwd);
    }
    if (st->uni[0][3].valid && st->uni[0][3].addr) {  // b125: cb6 = the skinning bone matrices (48 bytes per bone)
        uint32_t n = st->uni[0][3].size;
        for (uint32_t o = 0; o < n && o < 6144; o += 512) {
            char tg[32];
            snprintf(tg, sizeof tg, "cb6+%x", o);
            df_hex(tg, st->uni[0][3].addr + o, n - o < 512 ? n - o : 512);
        }
    }
    if (d->indexed && d->index_addr) {
        uint32_t isz = d->index_type == 0 ? 1 : d->index_type == 1 ? 2 : 4;
        LOG("[mln] dfsk ib addr=%llx type=%u isz=%u fi=%u ic=%u vo=%d\n", (unsigned long long)d->index_addr, d->index_type, isz,
            d->first_index, d->index_count, d->vertex_offset);
        df_hex("ib", d->index_addr + (uint64_t)d->first_index * isz, d->index_count * isz + 16);
    }
    if (sp->vs_const_addr) {
        for (uint32_t o = 0; o < 0x200; o += 64) {
            char tg[32];
            snprintf(tg, sizeof tg, "vsconst+0x%x", o);
            df_hex(tg, sp->vs_const_addr + o, 64);
        }
    }
    if (st->uni[0][0].valid && st->uni[0][0].addr) df_hex("uni0_0(cb3)", st->uni[0][0].addr, st->uni[0][0].size);
    if (st->uni[1][0].valid && st->uni[1][0].addr) df_hex("uni1_0(cb3)", st->uni[1][0].addr, st->uni[1][0].size);
    if (st->uni[0][10].valid && st->uni[0][10].addr) df_hex("uni0_10(cb13)", st->uni[0][10].addr, 32);
    if (st->uni[1][1].valid && st->uni[1][1].addr) df_hex("uni1_1(cb4)", st->uni[1][1].addr, 16);
    // b127: remaining uniform blocks of both stages (VS cb5; FS cb5 / cb6 / cb7 - cb7 are 1ad85f81's material params)
    if (st->uni[0][2].valid && st->uni[0][2].addr) df_hex("uni0_2(cb5)", st->uni[0][2].addr, st->uni[0][2].size);
    if (st->uni[1][2].valid && st->uni[1][2].addr) df_hex("uni1_2(cb5)", st->uni[1][2].addr, st->uni[1][2].size);
    if (st->uni[1][3].valid && st->uni[1][3].addr) df_hex("uni1_3(cb6)", st->uni[1][3].addr, st->uni[1][3].size);
    if (st->uni[1][4].valid && st->uni[1][4].addr) df_hex("uni1_4(cb7)", st->uni[1][4].addr, st->uni[1][4].size);
    const MlnLowerTexBind *tb = &st->tex[1][0];
    if (tb->valid && tb->texture) {
        const MlnTexture *mt = tb->texture;
        LOG("[mln] dfsk tex0 handle=%x fmt=%x %dx%d L%d has_view=%u\n", tb->handle, mt->format, (int)mt->width, (int)mt->height,
            (int)mt->levels, tb->has_view);
        // b93: the component swizzle this bind resolves to (NVN: the bound view's setmask&8 override, else texture swizzle)
        {
            uint32_t swz_sig = 0;
            mln_swz_map(mt, tb->has_view ? &tb->view : NULL, tb->has_view, &swz_sig);
            LOG("[mln] dfsk tex0 swz sig=%x view{setmask=%x swz=%u,%u,%u,%u} tex{%u,%u,%u,%u}\n", swz_sig,
                tb->has_view ? tb->view.setmask : 0, tb->has_view ? tb->view.swizzle[0] : 0,
                tb->has_view ? tb->view.swizzle[1] : 0, tb->has_view ? tb->view.swizzle[2] : 0,
                tb->has_view ? tb->view.swizzle[3] : 0, mt->swizzle[0], mt->swizzle[1], mt->swizzle[2], mt->swizzle[3]);
        }
    }
    // b126: every FS texture unit binding (t0..t5 of 1ad85f81 are 6 samplers) + the translator's unit table
    for (int tq = 0; tq < 8; tq++) {
        const MlnLowerTexBind *tbb = &st->tex[1][tq];
        if (!tbb->valid || !tbb->texture) continue;
        const MlnTexture *mt2 = tbb->texture;
        LOG("[mln] dfsk fstex[%d] handle=%x fmt=%x %dx%d L%d has_view=%u\n", tq, tbb->handle, mt2->format,
            (int)mt2->width, (int)mt2->height, (int)mt2->levels, tbb->has_view);
    }
    for (uint32_t tq = 0; tq < sp->fs_ntex && tq < 8; tq++)
        LOG("[mln] dfsk fstexsrc[%u] slot=%u bindless=%u type=%u cbuf=%u off=%x\n", tq, (unsigned)sp->fs_tex[tq].slot,
            (unsigned)sp->fs_tex[tq].bindless, (unsigned)sp->fs_tex[tq].type, (unsigned)sp->fs_tex[tq].cbuf, sp->fs_tex[tq].off);
}

static void vk_draw(void *u, const MlnLowerDraw *d, const MlnLowerState *st) {
    (void)u;
    g_hook_draw++;
    int dskip = draw_sel_skip();  // b68: per-frame draw-index bisect (see draw_sel_skip)
    draw_log_hook(d, st);         // b69: LARECOMP_MLN_DRAWLOG diagnostics (see draw_log_hook)
    if (!vk_on() || !have_device() || !d || !d->key || !st || !st->program) { MISS(MS_DRAW_CTX); return; }
    if (!vk_rendering_active()) { MISS(MS_DRAW_NOREND); return; }
    const MlnProgram *pr = st->program;
    const MlnShaderStage *vs = NULL, *fs = NULL;
    for (int i = 0; i < MLN_MAX_SHADER_STAGES; i++) {
        if (!(pr->stage_mask & (1u << i))) continue;
        if (pr->stages[i].stage == 0) vs = &pr->stages[i];
        else if (pr->stages[i].stage == 1) fs = &pr->stages[i];
    }
    if (!vs || !fs || !vs->code_addr || !fs->code_addr) { MISS(MS_DRAW_NOSHD); return; }
    const MlnPipeKey *k = d->key;
    VDBG("draw n=%u inst=%u idx=%d hash=%llx prog=%p attribs=%u\n", d->indexed ? d->index_count : d->vertex_count,
         d->instance_count, d->indexed, (unsigned long long)d->pipe_hash, (void *)pr, k->attrib_count);
    uint64_t flags = 0;
    if (mlnShimWindowOrigin() == 0) flags |= 1;
    if (mlnShimDepthMode() == 0) flags |= 2;
    uint32_t na = k->attrib_count < 16 ? k->attrib_count : 16;
    for (uint32_t i = 0; i < na; i++) flags |= (uint64_t)attr_kind(k->attrib_format[i]) << (8 + 2 * i);
    const MlnShaderPair *sp = shader_pair_for(pr, vs, fs, flags);
    VDBG("draw pair=%p state=%d\n", (void *)sp, sp ? sp->state : -9);
    VDBG("draw key hash=%llx topo=%u rst=%d nc=%u cf0=%u cf1=%u hd=%d df=%u cull=%u ff=%u poly=%u dt=%d dw=%d dfn=%u be=%x wm=%x natt=%u\n",
         (unsigned long long)k->hash, k->topology, k->prim_restart, k->color_count, k->color_format[0], k->color_format[1],
         k->has_depth, k->depth_format, k->cull, k->front_face, k->poly_mode, k->depth_test, k->depth_write, k->depth_func,
         k->blend_enable_mask, k->write_mask[0], k->attrib_count);
    if (!sp || sp->state != 1) {
        g_shader_missing++;
        if (g_shader_missing <= 8)
            LOG("[mln] draw: no shader pair (state=%d vs=%llx fs=%llx flags=%llx)\n", sp ? sp->state : -1,
                (unsigned long long)vs->code_addr, (unsigned long long)fs->code_addr, (unsigned long long)flags);
        MISS(MS_DRAW_NOPAIR);
        return;
    }
    // pass debugger (passdbg.c): record the draw into an armed frame's passdump, skipfs / attctl (hot reload)
    MlnPipeKey pd_kk;
    if (passdbg_watch()) {
        uint64_t pd_vs = passdbg_key(vs->code_addr);
        uint64_t pd_fs = passdbg_key(fs->code_addr);
        if (passdbg_armed()) {
            PassdbgGeom pd_g = {st->vp_x, st->vp_y, st->vp_w, st->vp_h, st->sc_x, st->sc_y, st->sc_w, st->sc_h, g_ra_w,
                                g_ra_h};
            passdbg_draw(pd_vs, pd_fs, k->blend_enable_mask,
                         (uint32_t)k->write_mask[0] | ((uint32_t)k->write_mask[1] << 4) | ((uint32_t)k->write_mask[2] << 8) |
                             ((uint32_t)k->write_mask[3] << 12),
                         d->indexed ? d->index_count : d->vertex_count, &pd_g);
        }
        if (passdbg_skip_fs(pd_fs)) return;  // skipfs: this fragment shader's draws are not drawn
        uint32_t pd_am = passdbg_att_mask(pd_fs);  // attctl: colour attachments not written (own pipeline variant)
        if (pd_am) {
            pd_kk = *k;
            for (uint32_t t = 0; t < MLN_MAX_COLOR_ATTACH; t++)
                if ((pd_am >> t) & 1u) pd_kk.write_mask[t] = 0;
            pd_kk.hash = pd_kk.hash ^ (0x9E3779B97F4A7C15ull * ((uint64_t)pd_am + 0x100));
            k = &pd_kk;
        }
    }
    MlnVkPipe *p = vk_pipe_get(k, sp);
    if (!p || p->state != 1) { MISS(MS_DRAW_NOPIPE); return; }
    // b159: fknew = first time this run sees an fs key -> one log line (scene-agnostic shader discovery)
    //       cb6t   = per-draw content hash of cb6 (skinning bone matrices) for LARECOMP_MLN_CB6TRACE=<fk8 hex>
    {
        static uint32_t g_fk_seen[65536];
        static uint32_t g_fknew_n;
        uint32_t fk8_ = (uint32_t)(passdbg_key(fs->code_addr) >> 32);
        uint32_t vk8_ = (uint32_t)(passdbg_key(vs->code_addr) >> 32);
        uint32_t h_ = (fk8_ * 2654435761u) >> 16;
        int hit_ = 0;
        for (uint32_t j_ = 0; j_ < 8; j_++) {
            uint32_t s_ = g_fk_seen[(h_ + j_) & 65535u];
            if (s_ == fk8_) { hit_ = 1; break; }
            if (!s_) { g_fk_seen[(h_ + j_) & 65535u] = fk8_; break; }
        }
        if (!hit_) {
            g_fknew_n++;
            LOG("[mln] fknew#%u fk=%08x vk=%08x P=%ux%u vp=%d,%d,%d,%d nc=%u cm=%x n=%u\n", g_fknew_n, fk8_, vk8_,
                g_ra_w, g_ra_h, st->vp_x, st->vp_y, st->vp_w, st->vp_h, g_ra_ncolor, g_ra_cmask,
                d->indexed ? d->index_count : d->vertex_count);
        }
        static uint32_t g_cb6_fk; static int g_cb6_init; static uint32_t g_cb6_n;
        if (!g_cb6_init) {
            g_cb6_init = 1;
            const char *e_ = getenv("LARECOMP_MLN_CB6TRACE");
            g_cb6_fk = (e_ && *e_) ? (uint32_t)strtoul(e_, NULL, 16) : 0;
        }
        if (g_cb6_fk && fk8_ == g_cb6_fk && g_cb6_n < 4000) {
            const MlnLowerBufBind *b6_ = &st->uni[0][3];
            uint64_t hsh_ = 1469598103934665603ull; uint32_t len_ = 0;
            extern uint64_t renderer_present_count(void);
            if (b6_->valid && b6_->addr) {
                len_ = b6_->size > 2048 ? 2048 : b6_->size;
                const uint8_t *q_ = (const uint8_t *)(uintptr_t)b6_->addr;
                for (uint32_t z_ = 0; z_ < len_; z_++) { hsh_ ^= q_[z_]; hsh_ *= 0x100000001B3ull; }
            }
            g_cb6_n++;
            LOG("[mln] cb6t n=%u fk=%08x addr=%llx size=%u hash=%016llx seq=%llu frame=%llu n=%u\n", g_cb6_n, fk8_,
                (unsigned long long)(b6_->valid ? b6_->addr : 0), b6_->size, (unsigned long long)hsh_,
                (unsigned long long)vk_pending_seq(), (unsigned long long)renderer_present_count(),
                d->indexed ? d->index_count : d->vertex_count);
        }
    }
    if (g_dup_sv[1] | g_dup_sv[2] | g_dup_sv[3] | g_dup_sv[4] | g_dup_sv[5] | g_dup_sv[6] | g_dup_sv[7]) {
        g_sv_draws++;
        for (uint32_t i = 1; i < 8; i++) {
            if (!g_dup_sv[i]) continue;
            uint32_t j = g_dup_sv[i] - 1;
            uint32_t wi = (uint32_t)k->write_mask[i] & 0xFu, wj = (uint32_t)k->write_mask[j] & 0xFu;
            if (wi && wj) g_sv_both++;
            else if (wi) g_sv_sec++;
            else if (wj) g_sv_pri++;
            else g_sv_none++;
        }
    }
    if (g_dup_of[1] | g_dup_of[2] | g_dup_of[3] | g_dup_of[4] | g_dup_of[5] | g_dup_of[6] | g_dup_of[7]) {
        g_dup_draws++;
        for (uint32_t i = 1; i < 8; i++) {
            if (!g_dup_of[i]) continue;
            uint32_t j = g_dup_of[i] - 1;
            uint32_t wi = (uint32_t)k->write_mask[i] & 0xFu, wj = (uint32_t)k->write_mask[j] & 0xFu;
            if (wi && wj) {
                g_dup_d_both++;
                if (g_dup_d_log < 12) {
                    g_dup_d_log++;
                    LOG("[mln] dup-draw BOTH written slots %u/%u masks %x/%x nc=%u draw=%u\n", j, i, wj, wi, g_ra_ncolor, g_hook_draw);
                }
            } else if (wi) g_dup_d_sec++;
            else if (wj) g_dup_d_pri++;
            else g_dup_d_none++;
        }
    }
    VDBG("draw pipe=%p state=%d\n", (void *)p, p->state);
    VkCommandBuffer cb = vk_cmd();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe);
    gmem_prepare(st, sp);  // b74: GMap/GFast copy for a shader that reads global memory (before the descriptor sets)
    draw_dump_state(d, st, sp, k, passdbg_key(fs->code_addr));  // b85 (only with LARECOMP_MLN_DUMPFS)
    vk_desc_bind(cb, p, sp, st);
    VDBG("draw desc ok\n");
    // legacy viewport convention: y-up NDC, origin top-left -> y + h, negative height; depth clamped to [0,1]
    VkViewport vp;
    float w = st->vp_w, h = st->vp_h;
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    float zn = st->depth_near < 0 ? 0 : (st->depth_near > 1 ? 1 : st->depth_near);
    float zf = st->depth_far < 0 ? 0 : (st->depth_far > 1 ? 1 : st->depth_far);
    vp.x = st->vp_x; vp.y = st->vp_y + h; vp.width = w; vp.height = -h;
    vp.minDepth = zn; vp.maxDepth = zf;
    vkCmdSetViewport(cb, 0, 1, &vp);
    VkRect2D sc;
    int32_t sx = st->sc_x, sy = st->sc_y, sw = st->sc_w, sh = st->sc_h;
    if (sx < 0) { sw += sx; sx = 0; }
    if (sy < 0) { sh += sy; sy = 0; }
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    if ((uint32_t)(sx + sw) > g_ra_w) sw = (int32_t)g_ra_w - sx;
    if ((uint32_t)(sy + sh) > g_ra_h) sh = (int32_t)g_ra_h - sy;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    sc.offset.x = sx; sc.offset.y = sy;
    sc.extent.width = (uint32_t)sw; sc.extent.height = (uint32_t)sh;
    vkCmdSetScissor(cb, 0, 1, &sc);
    const float *bc = st->blend_const;
    vkCmdSetBlendConstants(cb, bc);
    ring_push(5, d->indexed ? d->index_count : d->vertex_count, d->instance_count, d->pipe_hash, (uint64_t)vs->code_addr);
    VDBG("draw state set\n");
    // vertex buffers: snapshot each bound stream into transient memory for this draw
    for (uint32_t s = 0; s < MLN_MAX_VERTEX_STREAMS; s++) {
        if (!st->vb[s].bound || !st->vb[s].addr) continue;
        VkSpan spn = vb_span_for(k, d, st, s);
        if (!spn.buf) continue;
        VkBuffer b = spn.buf;
        VkDeviceSize bo = spn.off;
        vkCmdBindVertexBuffers(cb, s, 1, &b, &bo);
    }
    if (d->indexed) {
        if (!d->index_count) return;
        uint32_t isz = d->index_type == 0 ? 1 : d->index_type == 1 ? 2 : 4;
        if (d->index_type == 3) isz = 4;
        uint64_t need = ((uint64_t)d->first_index + d->index_count) * isz;
        if (need < 64) need = 64;
        if (need > (48u << 20)) need = 48u << 20;
        g_ib_copies++;
        if (d->index_type == 0) {
            // U8 indices: Vulkan has no U8 index type -> expand to U16 in transient memory (BOTW's models use this)
            g_ib_u8++;
            uint32_t n = d->index_count;
            VkSpan dst = vk_transient((uint64_t)n * 2 + 2, 256);
            if (!dst.buf || !dst.ptr) { MISS(MS_DRAW_IB); return; }
            const uint8_t *src = (const uint8_t *)(uintptr_t)(d->index_addr + d->first_index);
            uint16_t *o = (uint16_t *)dst.ptr;
            for (uint32_t i = 0; i < n; i++) o[i] = src[i];
            vkCmdBindIndexBuffer(cb, dst.buf, dst.off, VK_INDEX_TYPE_UINT16);
            if (!mln_nodraw() && !dskip) vkCmdDrawIndexed(cb, n, d->instance_count ? d->instance_count : 1, 0, d->vertex_offset, d->base_instance);
        } else {
            VkSpan ib = span_copy(d->index_addr, (uint32_t)need, 256);
            if (!ib.buf) { MISS(MS_DRAW_IB); return; }
            vkCmdBindIndexBuffer(cb, ib.buf, ib.off, isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
            if (!mln_nodraw() && !dskip) vkCmdDrawIndexed(cb, d->index_count, d->instance_count ? d->instance_count : 1, d->first_index, d->vertex_offset, d->base_instance);
        }
    } else if (d->vertex_count) {
        if (!mln_nodraw() && !dskip) vkCmdDraw(cb, d->vertex_count, d->instance_count ? d->instance_count : 1, d->first_vertex, d->first_instance);
    }
    VDBG("draw issued\n");
}

static void vk_dispatch(void *u, uint64_t program, uint32_t gx, uint32_t gy, uint32_t gz, const MlnLowerState *st) {
    (void)u; (void)program; (void)gx; (void)gy; (void)gz; (void)st;
    g_hook_dispatch++; MISS(MS_DISPATCH);
    ring_push(6, gx, gy, gz, program);
    nvn_probe_cnt("dispatch");
    nvn_probe_ev("mln.dispatch", program, gx, gy, gz);
}

// ================================================================ b94: pass-image dump (passdump frame only)
// Writes the open pass's primary colour target to <passdump dir>/p<pass id>.png (RGBA8) right after the pass ends, so
// the MLN passdump has the same per-pass images an NVN debug frame has (and they are comparable pass by pass).
extern void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
void renderer_flush(void);
static VkBuffer g_pd_buf;
static VmaAllocation g_pd_alloc;
static VkDeviceSize g_pd_buf_size;

static void mln_pass_img_dump(void) {
    int id = g_pd_id;
    g_pd_id = -1;
    VkImage img = g_pd_img;
    VkFormat fmt = g_pd_fmt;
    uint32_t w = g_pd_w, h = g_pd_h;
    g_pd_img = VK_NULL_HANDLE;
    if (id < 0 || !img || !w || !h || !have_device()) return;
    static int off = -1;
    if (off < 0) off = env_flag("LARECOMP_MLN_NOPASSPNG");
    if (off) return;
    int srgb6 = fmt == VK_FORMAT_R8G8B8A8_SRGB || fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_UNORM ||
                fmt == VK_FORMAT_B8G8R8A8_SRGB;
    int b10 = fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    if (!srgb6 && !b10) {
        LOG("[mln] passpng p%03d: vkfmt %d %ux%u not dumped\n", id, (int)fmt, w, h);
        return;
    }
    VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
    if (bytes > (32ull << 20)) return;
    if (!g_pd_buf || g_pd_buf_size < bytes) {
        if (g_pd_buf) { vmaDestroyBuffer(g_vk.vma, g_pd_buf, g_pd_alloc); g_pd_buf = VK_NULL_HANDLE; g_pd_alloc = NULL; }
        VkBufferCreateInfo bci;
        memset(&bci, 0, sizeof bci);
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai;
        memset(&ai, 0, sizeof ai);
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo ainfo;
        if (vmaCreateBuffer(g_vk.vma, &bci, &ai, &g_pd_buf, &g_pd_alloc, &ainfo) != VK_SUCCESS) { g_pd_buf = VK_NULL_HANDLE; g_pd_alloc = NULL; return; }
        g_pd_buf_size = bytes;
    }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy reg;
    memset(&reg, 0, sizeof reg);
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageExtent.width = w; reg.imageExtent.height = h; reg.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, g_pd_buf, 1, &reg);
    renderer_flush();
    void *map = NULL;
    if (vmaMapMemory(g_vk.vma, g_pd_alloc, &map) != VK_SUCCESS || !map) return;
    static uint8_t *rgba;
    static size_t rgba_cap;
    if (rgba_cap < (size_t)bytes) {
        uint8_t *n = (uint8_t *)realloc(rgba, (size_t)bytes);
        if (!n) { vmaUnmapMemory(g_vk.vma, g_pd_alloc); return; }
        rgba = n; rgba_cap = (size_t)bytes;
    }
    const uint32_t *src32 = (const uint32_t *)map;
    size_t npx = (size_t)w * h;
    if (b10) {
        for (size_t i = 0; i < npx; i++) {
            uint32_t v = src32[i];
            rgba[i * 4 + 0] = (uint8_t)(((v & 0x3FFu) * 255u) / 1023u);
            rgba[i * 4 + 1] = (uint8_t)((((v >> 10) & 0x3FFu) * 255u) / 1023u);
            rgba[i * 4 + 2] = (uint8_t)((((v >> 20) & 0x3FFu) * 255u) / 1023u);
            uint32_t a = (v >> 30) & 3u;
            rgba[i * 4 + 3] = (uint8_t)(a * 85u);
        }
    } else {
        const uint8_t *s8 = (const uint8_t *)map;
        int bgr = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
        for (size_t i = 0; i < npx; i++) {
            rgba[i * 4 + 0] = bgr ? s8[i * 4 + 2] : s8[i * 4 + 0];
            rgba[i * 4 + 1] = s8[i * 4 + 1];
            rgba[i * 4 + 2] = bgr ? s8[i * 4 + 0] : s8[i * 4 + 2];
            rgba[i * 4 + 3] = s8[i * 4 + 3];  // (b95: alpha kept - the UI layers carry glyph coverage in alpha, RGB white)
        }
    }
    vmaUnmapMemory(g_vk.vma, g_pd_alloc);
    char dir[1400], path[1500];
    if (passdbg_dump_dir(dir, sizeof dir)) {
        snprintf(path, sizeof path, "%s/p%03d.png", dir, id);
        vk_save_png(path, rgba, w, h);
    }
}

// ================================================================ other hooks
static void vk_end_render(void *u, uint32_t scope_id) {
    (void)u; (void)scope_id;
    g_hook_end++;
    passdbg_pass_end();  // (pass debugger: close the passdump pass; no-op unless armed)
    if (!vk_on() || !have_device()) return;
    ring_push(4, 0, 0, 0, 0);
    VDBG("end_render active=%d\n", (int)vk_rendering_active());
    if (vk_rendering_active()) {
        VkCommandBuffer cb = vk_cmd();
        vk_end_rendering(cb);
        VDBG("end_render end_rendering ok\n");
        vk_full_barrier(cb);  // GENERAL layout everywhere: publish colour/depth writes to sampling / copies
        VDBG("end_render barrier ok\n");
    }
    if (g_pd_id >= 0) mln_pass_img_dump();  // b94: armed-frame pass image -> passdump/f<frame>/p<id>.png
    vk_tex_flush_pending();
}

static void vk_update_uniform(void *u, uint64_t dst_addr, uint32_t size, const void *src) {
    (void)u;
    g_hook_uniform++;
    if (!vk_on() || !dst_addr || !src || !size) return;
    memcpy((void *)(uintptr_t)dst_addr, src, size);  // MLN address identity: the guest address is the host storage
    span_invalidate(dst_addr, size);                 // earlier snapshots of this range stay valid for earlier draws
}

// b115: NVN ReportCounter parity (exec.c CMD_REPORT_COUNTER): out[0] = counter value, out[1] = GPU timestamp
// (ns * 384/625 ticks). The old stub wrote out[0] = 0 for every type: type 1 is SAMPLES_PASSED, the game's occlusion
// test - a zero told it everything it tested was hidden, and what it thinks hidden it stops animating; the timestamp
// word was never written. Frozen: one value per presented frame (the game's dynamic resolution stays put, as NVN).
static void vk_report_counter(void *u, uint32_t type, uint64_t addr) {
    (void)u;
    g_hook_counter++;
    if (!vk_on() || !addr) return;
    uint64_t *out = (uint64_t *)(uintptr_t)addr;
    extern uint64_t renderer_present_count(void);
    static uint64_t frame_seen = ~0ull, frame_ts, samples_n;
    uint64_t frame = renderer_present_count();
    if (frame != frame_seen) {
        frame_seen = frame;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        frame_ts = (uint64_t)((unsigned __int128)ns * 384 / 625);
    }
    uint64_t p0 = out[0], p1 = out[1];  // (probe: what the game left in the slot since our last write)
    out[0] = type == 1 ? (samples_n += 1u << 20) : 0;
    out[1] = frame_ts;
    nvn_probe_cnt("rc");
    nvn_probe_rc("mln", type, addr, p0, p1, out[0], out[1]);
}

static void vk_barrier(void *u, const MlnOpBarrier *b) {
    (void)u; (void)b;
    g_hook_barrier++;
    if (!vk_on() || !have_device()) return;
    vk_full_barrier(vk_cmd());
}

static const MlnLowerHooks g_hooks = {
    .user = NULL,
    .begin_render = vk_begin_render,
    .end_render = vk_end_render,
    .clear_color = vk_clear_color,
    .clear_depth_stencil = vk_clear_depth_stencil,
    .clear_texture = vk_clear_texture,
    .draw = vk_draw,
    .dispatch = vk_dispatch,
    .update_uniform = vk_update_uniform,
    .report_counter = vk_report_counter,
    .barrier = vk_barrier,
};

// Lower a finalized MLN command buffer through the Vulkan hooks.
uint32_t mlnVkLower(MlnCmdBuffer *cb) {
    if (!g_low_init) {
        mlnLowererInit(&g_low, &g_hooks);
        g_low_init = 1;
    }
    VDBG("lower enter cb=%p\n", (void *)cb);
    if (!cb) return 0;
    {   // b59 guard: only walk buffers we created (a corrupt handle crashed apply_op on op->hdr.code)
        extern bool mlnShimCmdRegistered(const MlnCmdBuffer *);
        if (!mlnShimCmdRegistered(cb)) { LOG("[mln] lower: cb %p is not one of ours, skipped\n", (void *)cb); return 0; }
    }
    if (cb->op_count > cb->op_cap || (cb->op_count && !cb->ops)) {
        LOG("[mln] lower: bad cb %p ops=%p n=%u cap=%u\n", (void *)cb, (void *)cb->ops, cb->op_count, cb->op_cap);
        return 0;
    }
    vk_tex_refresh_dyn();  // b96: re-upload CPU-rewritten (linear) textures whose guest bytes changed
    la_submit_begin();     // b120: LARECOMP_MLN_DLOGALL per-submission draw log
    uint32_t r = mlnLowerSubmit(&g_low, cb);
    la_submit_end();
    VDBG("lower done r=%u\n", r);
    return r;
}

// ---- frame submit / present (S11)
static uint32_t g_presents, g_presfail;  // g_frames is declared above (shared with draw_dump_state)
void mlnVkSubmitFrame(void) {
    if (!vk_on() || !have_device()) return;
    VDBG("submit_frame active=%d\n", (int)vk_rendering_active());
    ring_push(4, 0, 0, 0, 0);
    if (vk_rendering_active()) {
        VkCommandBuffer cb = vk_cmd();
        vk_end_rendering(cb);
        vk_full_barrier(cb);
    }
    g_frames++;
    VDBG("submit_frame ok frames=%u\n", g_frames);
}
void mlnVkPresent(uint64_t guest_tex_handle) {
    if (!vk_on() || !have_device() || !guest_tex_handle) return;
    VDBG("present enter tex=0x%llx active=%d\n", (unsigned long long)guest_tex_handle, (int)vk_rendering_active());
    if (vk_rendering_active()) {
        VkCommandBuffer cb = vk_cmd();
        vk_end_rendering(cb);
        vk_full_barrier(cb);
    }
    {   // b49 experiment: count the presented frame (loading overlay lifts, clicks reach the game) without Vulkan present
        static int novk = -1;
        extern void vk_mln_count_frame(void);
        if (novk < 0) { const char *e = getenv("LARECOMP_MLN_NOPRESENT_VK"); novk = e && *e && strcmp(e, "0") != 0; }
        if (novk) { vk_mln_count_frame(); g_presents++; return; }
    }
    MlnTexture *mt = mlnShimTextureOf(guest_tex_handle);
    MlnVkTex *vt = mt ? vk_tex_get(mt) : NULL;
    if (!vt) {
        g_presfail++;
        if ((g_presfail & 63) == 1) LOG("[mln] present: no image for tex=0x%llx (frames=%u pres=%u fail=%u)\n",
                                        (unsigned long long)guest_tex_handle, g_frames, g_presents, g_presfail);
        return;
    }
    // all MLN images live in GENERAL; device.c's vk_mln_present_image barriers GENERAL -> SHADER_READ_ONLY and blits
    if (vk_mln_present_image(vt->img, vt->view, (int)VK_IMAGE_LAYOUT_GENERAL, (int)vt->w, (int)vt->h)) {
        g_presents++;
        ring_push(7, vt->w, vt->h, (uint64_t)g_frames, 0);
        extern uint64_t renderer_present_count(void);
        passdbg_frame_flush(renderer_present_count());      // pass debugger: write the armed frame's passdump
        passdbg_frame_arm_check(renderer_present_count());  // ... and arm the next frame on request
    } else {
        g_presfail++;
    }
    if ((g_presents & 15) == 1)
        LOG("[mln] present#%u %ux%u frames=%u fail=%u texup=%u texskip=%u/%u/%u pipes=%u shaders=%u/%u "
            "hooks{b=%u e=%u d=%u dr=%u c=%u u=%u} miss=%u descmiss=%u bdl=%u dumm=%u tb=%u td=%u low{draw=%u idraw=%u scope=%u clr=%u disp=%u call=%u unsup=%u} clrsub=%u gmd=%u rss=%uMB texnew=%u"
            " ms={brctx=%u brnoimg=%u brnodep=%u brnosz=%u brbeg=%u clrnr=%u clrds=%u clrtex=%u descalloc=%u dctx=%u dnr=%u dnoshr=%u dpair=%u dpipe=%u dib=%u disp=%u} ctok=%u\n",
            g_presents, vt->w, vt->h, g_frames, g_presfail, g_tex_uploads, g_tex_skip_comp, g_tex_skip_fmt, g_tex_skip_size,
            g_npipes, mlnShaderPairCount(), mlnShaderFailCount(), g_hook_begin, g_hook_end, g_hook_draw, g_hook_dispatch,
            g_hook_clear, g_hook_uniform, g_missing, g_desc_miss, g_desc_bindless, g_desc_fix, g_low.stats.texbinds,
            g_low.stats.texdeferred, g_low.stats.draws, g_low.stats.indexed_draws, g_low.stats.scopes, g_low.stats.clears,
            g_low.stats.dispatches, g_low.stats.calls, g_low.stats.unsupported, g_clr_sub, g_gmem_draws, mln_rss_mb(), g_tex_new,
            g_miss_src[MS_BR_CTX], g_miss_src[MS_BR_NOIMG], g_miss_src[MS_BR_NODEPTH], g_miss_src[MS_BR_NOSIZE],
            g_miss_src[MS_BR_BEGIN], g_miss_src[MS_CLR_NOREND], g_miss_src[MS_CLR_DS], g_miss_src[MS_CLRTEX],
            g_miss_src[MS_DESC_ALLOC], g_miss_src[MS_DRAW_CTX], g_miss_src[MS_DRAW_NOREND], g_miss_src[MS_DRAW_NOSHD],
            g_miss_src[MS_DRAW_NOPAIR], g_miss_src[MS_DRAW_NOPIPE], g_miss_src[MS_DRAW_IB], g_miss_src[MS_DISPATCH],
            g_clrtex_done);
    if ((g_presents & 15) == 1)
        LOG("[mln] rtstats calls=%u arrColorSlots=%u layerView=%u(layerNZ=%u) lvlView=%u dupPass=%u depthArr=%u depthLayer=%u depthLvl=%u txbindView=%u arrtex=%u rtslice=%u\n",
            g_prt_calls, g_prt_arr, g_prt_layer, g_prt_layernz, g_prt_lvl, g_prt_dup, g_prt_darr, g_prt_dlayer, g_prt_dlvl, g_prt_txbv, g_arrtex_n, g_rtslice_views);
    if ((g_presents & 15) == 1)
        LOG("[mln] probe2 dupPasses=%u dupDraws=%u (both=%u pri=%u sec=%u none=%u) svPasses=%u svDraws=%u (both=%u pri=%u sec=%u none=%u) txv_nz=%u (lrest=%u vrest=%u) txtype=%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            g_dup_passes, g_dup_draws, g_dup_d_both, g_dup_d_pri, g_dup_d_sec, g_dup_d_none,
            g_sv_passes, g_sv_draws, g_sv_both, g_sv_pri, g_sv_sec, g_sv_none, g_txv_nz, g_txv_lrest, g_txv_vrest,
            g_txv_type[0], g_txv_type[1], g_txv_type[2], g_txv_type[3], g_txv_type[4], g_txv_type[5], g_txv_type[6], g_txv_type[7], g_txv_type[8]);
    nvn_probe_flush("mln", g_frames);  // (LARECOMP_PROBE=1: per-16-present counter line, same tags as the NVN path)
}
int mlnVkReady(void) { return vk_on() && have_device() ? 1 : 0; }
uint32_t mlnVkMissingCount(void) { return g_missing; }

void mlnVkLogSeams(void) {
    if (g_logged) return;
    g_logged = 1;
    LOG("[mln] vk seam: vk.h linked (device=%d dynamic_rendering=%d) mlnVkReady=%d LARECOMP_MLN_VK=%d shader_cache=%u/%u\n",
        have_device() ? 1 : 0, (int)g_vk.dyn_render, mlnVkReady(), vk_on(), mlnShaderPairCount(), mlnShaderFailCount());
}
// P0: called from the device-lost FATAL path (exec.c) to dump the last emitted MLN events.
void mlnVkDumpOnLost(void) {
    uint32_t n = g_ring_n < 256 ? g_ring_n : 256;
    LOG("[mln] emission: total=%u frames=%u presents=%u presfail=%u missing=%u texfail=%u texnew=%u texup=%u texskip{c=%u f=%u s=%u} "
        "pipes=%u pipefail=%u descfix=%u descmiss=%u vb=%u ib=%u(u8=%u) span{new=%u hit=%u} gmem=%u/%u shmiss=%u "
        "hooks{begin=%u end=%u clear=%u draw=%u dispatch=%u uni=%u counter=%u barrier=%u} partialclears=%u clrsub=%u\n",
        g_ring_n, g_frames, g_presents, g_presfail, g_missing, g_texfail, g_tex_new, g_tex_uploads, g_tex_skip_comp,
        g_tex_skip_fmt, g_tex_skip_size, g_npipes, g_pipefail, g_desc_fix, g_desc_miss, g_vb_copies, g_ib_copies, g_ib_u8,
        g_span_new, g_span_hit, g_gmem_pairs, g_gmem_draws, g_shader_missing, g_hook_begin, g_hook_end, g_hook_clear, g_hook_draw,
        g_hook_dispatch, g_hook_uniform, g_hook_counter, g_hook_barrier, g_partial_clears, g_clr_sub);
    for (uint32_t i = g_ring_n - n; i < g_ring_n; i++) {
        uint32_t j = i & 255u;
        const char *nm = g_ring_kind[j] == 1 ? "begin_render" : g_ring_kind[j] == 2 ? "clear_color" : g_ring_kind[j] == 3 ? "clear_ds" :
                         g_ring_kind[j] == 4 ? "end_render" : g_ring_kind[j] == 5 ? "draw" : g_ring_kind[j] == 6 ? "dispatch" :
                         g_ring_kind[j] == 7 ? "present" : "?";
        LOG("[mln] ring#%u %s x=%u y=%u v=0x%llx h=0x%llx\n", i, nm, g_ring_x[j], g_ring_y[j],
            (unsigned long long)g_ring_v[j], (unsigned long long)g_ring_h[j]);
    }
}