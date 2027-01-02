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
#include "mln_direct_shadow.h"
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
#include <pthread.h>
#include <sys/stat.h>

// b202: LARECOMP_MLN_DF_ONLY=1 drops every log line that is not a dfsk / force / wb diagnostic (the dfsk runs
// produce millions of lines otherwise and the pull takes minutes).  Re-defined LOG below applies to this file only.
static int g_log_dfonly = -1;
static int mln_log_drop(const char *s) {
    if (g_log_dfonly < 0) { const char *e = getenv("LARECOMP_MLN_DF_ONLY"); g_log_dfonly = (e && *e && atoi(e)) ? 1 : 0; }
    if (!g_log_dfonly) return 0;
    return !(strstr(s, "dfsk") || strstr(s, "fforce") || strstr(s, "force") || strstr(s, "d256") || strstr(s, "htd") || strstr(s, "wbdata") ||
             strstr(s, "wbdig") ||
             strstr(s, "write-back") || strstr(s, "wbstats") || strstr(s, "present#") || strstr(s, "begin_render"));
}
#undef LOG
#define LOG(...) do { char _lb[2048]; snprintf(_lb, sizeof _lb, __VA_ARGS__); if (!mln_log_drop(_lb)) fputs(_lb, stderr); } while (0)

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
// ---- b278: lightweight CPU frame-profile counters (LARECOMP_MLN_PERF=1; off by default, near-zero cost when off).
// Printed every 16 presents as "[mln] perf#N ..." with per-frame averages in ms.
static int g_pf_on = -1;
static inline int pf_on(void) {
    if (g_pf_on < 0) { const char *e = getenv("LARECOMP_MLN_PERF"); g_pf_on = (e && *e && strcmp(e, "0") != 0) ? 1 : 0; }
    return g_pf_on;
}
// b415: minimal-overhead per-frame CPU accounting (LARECOMP_MLN_CPUTIME=1): a handful of clock_gettime calls per
// frame instead of PERF's per-draw/per-slot timers.  Tells whether a frame interval is CPU-busy or GPU/present-wait.
static int g_ct_on = -1;
static inline int ct_on(void) {
    if (g_ct_on < 0) { const char *e = getenv("LARECOMP_MLN_CPUTIME"); g_ct_on = (e && *e && strcmp(e, "0") != 0) ? 1 : 0; }
    return g_ct_on;
}
static uint64_t ct_lower_ns, ct_sub_ns, ct_pres_ns, ct_frame_last, ct_frame_acc_ns;
static uint64_t ct_p_pre_ns, ct_p_dp_ns, ct_p_rgba_ns, ct_p_post_ns;  // b645: present sub-stage split (CPUTIME only)
static uint32_t ct_n;
static inline uint64_t pf_now(void);
static inline uint64_t pf_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
// b370: shim-wall accounting (PERF only): total wall time spent inside NVN shim entry points (all threads,
// nested calls counted once per thread).  wall - shim = guest recompiled code + non-NVN HLE time.
uint64_t g_shim_ns, g_shim_calls;
__thread int g_shim_td;
int mlnPerfOn(void) { return pf_on(); }
uint64_t mlnPerfNow(void) { return pf_now(); }
static uint64_t pf_lower_ns, pf_dyn_ns, pf_wb_ns, pf_lowersubmit_ns;
static uint64_t pf_dyn_scan_ns, pf_dyn_query_ns, pf_dyn_hash_ns;
static uint64_t pf_draw_ns, pf_preup_ns, pf_pair_ns, pf_pipe_ns, pf_gmem_ns, pf_desc_ns, pf_vb_ns, pf_ib_ns, pf_cmd_ns;
static uint64_t pf_head_ns, pf_mid_ns, pf_mid2_ns, pf_dump_ns;
static uint64_t pf_bind_ns, pf_state_ns;
static uint64_t pf_plan_key_ns, pf_plan_build_ns, pf_plan_data_ns, pf_plan_bindloop_ns, pf_present_total_ns, pf_plan_wait_ns;
static uint64_t pf_data_kind_ns[10], pf_data_kind_n[10], pf_sm_hash_ns, pf_sm_copy_ns, pf_sm_copy_bytes, pf_sm_copy_n;
static uint64_t pf_const_hash_ns, pf_const_copy_ns, pf_const_copy_bytes, pf_big_ns, pf_ssbo_ns, pf_drv_ns;
static uint64_t pf_desc_old_ns;
extern int g_mln_low_prof;
extern uint64_t g_low_walk_ns, g_low_emit_ns, g_low_pipekey_ns, g_low_pipeintern_ns;
extern uint32_t g_low_op_hist[];
static uint64_t pf_gap_ns[3], pf_last_hook_end;
static void pf_note_gap(int which) {
    uint64_t now = pf_now();
    if (pf_last_hook_end && now > pf_last_hook_end) pf_gap_ns[which] += now - pf_last_hook_end;
    pf_last_hook_end = 0;
}
static uint64_t pf_desc_resolve_ns, pf_desc_alloc_ns, pf_desc_upd_ns, pf_desc_bind_ns;
static uint64_t pf_begin_ns, pf_end_ns, pf_presentvulkan_ns, pf_texget_ns, pf_smp_ns, pf_span_ns;
static uint64_t pf_uniform_ns, pf_clear_ns, pf_barrier_ns, pf_sync_ns, pf_submitframe_ns;
static uint64_t pf_brflush_ns, pf_brtexget_ns, pf_brload_ns, pf_brbeginapi_ns, pf_br_active_ns, pf_br_slice_ns;
static uint32_t g_pk_hits, g_pk_misses, g_pk_bad;
static uint64_t g_head_skip_bytes, g_head_copy_bytes;
static uint32_t pf_draws, pf_descsets, pf_descalloc, pf_descupd, pf_descwrites, pf_spannew, pf_spanhit;
static uint32_t pf_descsig_total, pf_descsig_dup, pf_sync_calls, pf_barrier_calls, pf_desc_cache_hit;
static uint32_t pf_dyn_ntex, pf_dyn_q, pf_dyn_h, pf_dyn_calls;
static uint64_t pf_spanbytes;
extern uint64_t vk_rp_prof[8];
static uint64_t pf_rp_last[8];
static uint64_t pf_wall_acc_ns, pf_wall_last_ns, pf_last_presents;
static uint32_t pf_print_n;
static int g_bar_pending, pf_barskip;  // b281: adjacent MLN barriers collapse to one (no GPU work between them)
static int g_guest_bar_pending, g_bar_inpass_skip;  // b299: guest barriers deferred to the next real GPU op

static inline void barrier_flush(void) {
    if (!g_guest_bar_pending) return;
    int pfo = pf_on();
    uint64_t t = pfo ? pf_now() : 0;
    vk_full_barrier(vk_cmd());
    if (pfo) { pf_barrier_ns += pf_now() - t; pf_barrier_calls++; }
    g_guest_bar_pending = 0;
    g_bar_pending = 1;
}

// b298: per-pass draw state cache.  The lowered command stream repeats the same pipeline / viewport / scissor / blend /
// depth-bias / vertex-stream / index-buffer state across consecutive draws; skip the redundant Vulkan set commands.
// Descriptor sets are cached per set index as well.  Reset at every pass boundary (and before each lowered command
// buffer) so layout changes or pass transitions can never reuse stale bindings.
typedef struct MlnDrawStateCache {
    int valid;
    VkPipeline pipe;
    int vp_v, sc_v, bc_v, bias_v, bias_on;
    VkViewport vp;
    VkRect2D sc;
    float bc[4];
    float bias_c, bias_s, bias_l;
    VkBuffer vb[MLN_MAX_VERTEX_STREAMS];
    VkDeviceSize vbo[MLN_MAX_VERTEX_STREAMS];
    VkBuffer ib;
    VkDeviceSize ibo;
    VkIndexType ibt;
    VkPipelineLayout dslayout;
    VkDescriptorSet ds[4];
    int ds_v[4];
} MlnDrawStateCache;
static MlnDrawStateCache g_dsc;
static uint32_t g_dsc_skips[8];  // pipe, state, vb, ib, desc, bias, 0, 0
static inline void draw_state_reset(void) { memset(&g_dsc, 0, sizeof g_dsc); g_dsc.valid = 1; }

// b465: MLN frame command-cache (LARECOMP_MLN_CMDCACHE=1).  The frozen submit list is lowered once into a persistent
// VkCommandBuffer per (frame-signature, plan-variant); later frames refresh the dynamic plan/VB/IB data from the
// recorded recipes and resubmit that CB, skipping the ~3860-draw lowering walk.  Compute dispatches are recorded as
// recipes and re-dispatched live into the submission's live main CB (after the cached graphics CB, before present).
static int g_mln_cc_capture;   // 1 while lowering a frame into a cache entry's CB
static int g_mln_cc_skip_dyn;  // 1 during capture/replay: mlnVkLower skips vk_tex_refresh_dyn (done separately)
static int g_mln_cc_fail;      // capture unsupported path seen
static int g_cc_why;
#define CC_FAIL(r) do { g_mln_cc_fail = 1; if (!g_cc_why) g_cc_why = (r); } while (0)
static void *g_mln_cc_cur;     // current CmdCacheEntry being captured (opaque here)
static VkSpan mln_cc_transient_alloc(uint64_t size, uint64_t align, const void *copy_src, int is_copy);
static void mln_cc_event_plan(void *pl);
static void mln_cc_event_update(uint64_t dst, const void *src, uint32_t size);
static void mln_cc_event_report(uint32_t type, uint64_t addr);
static void mln_cc_event_compute(uint64_t program, uint32_t gx, uint32_t gy, uint32_t gz, const MlnLowerState *st);
static void mln_cc_wb_add(uint32_t idx);
static int mln_cc_enabled(void);
static void mln_cc_log_stats(void);
void mlnCmdCacheInvalidateAll(const char *why);

static inline uint64_t pf_mix64(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h; }
static uint64_t pf_sig_hash_writes(const VkWriteDescriptorSet *wr, uint32_t nw) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < nw; i++) {
        const VkWriteDescriptorSet *w = &wr[i];
        h = pf_mix64(h, w->dstBinding); h = pf_mix64(h, w->descriptorType);
        if (w->pImageInfo) {
            const VkDescriptorImageInfo *ii = w->pImageInfo;
            h = pf_mix64(h, (uint64_t)(uintptr_t)ii->sampler);
            h = pf_mix64(h, (uint64_t)(uintptr_t)ii->imageView);
            h = pf_mix64(h, (uint64_t)ii->imageLayout);
        } else if (w->pBufferInfo) {
            const VkDescriptorBufferInfo *bi = w->pBufferInfo;
            h = pf_mix64(h, (uint64_t)(uintptr_t)bi->buffer);
            h = pf_mix64(h, (uint64_t)bi->offset);
            h = pf_mix64(h, (uint64_t)bi->range);
        }
    }
    return h ? h : 1;
}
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
enum { MS_BR_CTX, MS_BR_NOIMG, MS_BR_NODEPTH, MS_BR_NOSIZE, MS_BR_BEGIN, MS_CLR_NOREND, MS_CLR_DS, MS_CLRTEX, MS_CPYTEX,
       MS_DESC_ALLOC, MS_DRAW_CTX, MS_DRAW_NOREND, MS_DRAW_NOSHD, MS_DRAW_NOPAIR, MS_DRAW_NOPIPE, MS_DRAW_IB,
       MS_DISPATCH, MS_N };
static uint32_t g_miss_src[MS_N];
#define MISS(site) do { g_missing++; g_miss_src[site]++; } while (0)
static uint32_t g_desc_fix, g_desc_miss;
static uint32_t g_ra_w, g_ra_h, g_ra_ncolor;
static uint64_t g_ra_addr0;  // b211: colour attachment 0's guest storage address (htd probe)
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
// b216: LARECOMP_MLN_PDPNG_PASSES=<id,..> dumps every colour attachment of those passes (p<id>_c0..cN.png)
static VkImage g_pd_imgs[8];
static VkFormat g_pd_fmts[8];
static uint32_t g_pd_ws[8], g_pd_hs[8];
static int g_pd_natt, g_pd_suffix = -1;
// b220 (review2-B): the dump copies from the level / layer the pass actually drew through (was always mip 0 layer 0,
// i.e. the wrong pixels for a mip-level or array-slice target); a 3D texture's slice is a z offset, not a layer
static uint32_t g_pd_lv, g_pd_ly, g_pd_lvs[8], g_pd_lys[8];
static uint8_t g_pd_i3_c0, g_pd_i3[8];
// b274: LARECOMP_MLN_PDPNG_FS=<fs key8 hex> selects the pass to dump by CONTENT (a pass that drew a draw whose fs
// key8 == the value) instead of by frame-local pass ordinal: pass numbers shift between frames (the water pass is
// pass 78 in f3318 but 81 in f3352), the fs key does not.
static int g_pdfsel_init, g_pdfsel_on;
static uint32_t g_pdfsel_fs8;
static int g_curpass_pdfsel_hit;
// b275: LARECOMP_MLN_FLUSHFS=<fs key8 hex>: renderer_flush() (submit + wait) at the end of every pass that drew a draw
// whose fs key8 matches - NO barrier, NO copy, NO dump. (b274: dumping the 800x450 mask pass 00869514 [b481157a /
// 0d9a9bac / 0f68c27d / 5b0d2fcc] with a flush after each attachment every frame brings the water back; copy-only
// without the flush does not. This isolates the flush.)
// b297: default fix for #25 water: split the command buffer after the 800x450 six-target lighting pass that draws
// fs 5b0d2fcc (pass 00869514). Proven in b277 (24/24 water restored on slot6) and also covers the same lighting pass
// in other scenes (slot3 pass 65). LARECOMP_MLN_FLUSHFS=<fs8[,fs8...]> overrides the key list for experiments;
// LARECOMP_MLN_FLUSHFS=off disables. MODE=submit|wait switches the action for A/B runs.
static int g_ffs_on, g_ffs_hit, g_ffs_nowait, g_ffs_split;
static uint32_t g_ffs_fs8[16];
static int g_ffs_n;
static void pdfsel_init(void) {
    if (g_pdfsel_init) return;
    g_pdfsel_init = 1;
    const char *e = getenv("LARECOMP_MLN_PDPNG_FS");
    if (e && *e) { g_pdfsel_fs8 = (uint32_t)strtoul(e, NULL, 16); g_pdfsel_on = 1; }
    g_ffs_on = 1; g_ffs_split = 1; g_ffs_n = 1; g_ffs_fs8[0] = 0x5b0d2fcc;  // default: water/lighting cb split
    const char *e2 = getenv("LARECOMP_MLN_FLUSHFS");
    if (e2 && *e2) {
        if (!strcmp(e2, "0") || !strcmp(e2, "off") || !strcmp(e2, "none")) { g_ffs_on = 0; g_ffs_n = 0; }
        else {
            g_ffs_n = 0;
            char tmp[256]; snprintf(tmp, sizeof tmp, "%s", e2);
            for (char *p = tmp; p && *p && g_ffs_n < 16;) {
                char *c = strchr(p, ',');
                if (c) *c = 0;
                if (*p) g_ffs_fs8[g_ffs_n++] = (uint32_t)strtoul(p, NULL, 16);
                p = c ? c + 1 : NULL;
            }
            g_ffs_on = g_ffs_n > 0;
        }
    }
    const char *e3 = getenv("LARECOMP_MLN_FLUSHFS_NOWAIT");  // b276: submit only (no vk_wait_seq)
    if (e3 && *e3 && strcmp(e3, "0") != 0) { g_ffs_nowait = 1; g_ffs_split = 0; }
    const char *e4 = getenv("LARECOMP_MLN_FLUSHFS_MODE");
    if (e4 && *e4) g_ffs_split = (!strcmp(e4, "split") || !strcmp(e4, "cbsplit"));
    if (g_ffs_on) LOG("[mln] b297 flushfs: keys=%d first=%08x split=%d nowait=%d (default water cb split)\n",
                       g_ffs_n, g_ffs_n ? g_ffs_fs8[0] : 0, g_ffs_split, g_ffs_nowait);
}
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
static uint32_t g_vb_copies, g_ib_copies, g_ib_u8, g_span_new, g_span_hit, g_vb_vcache;
static uint32_t g_span_cover; static uint64_t pf_spancover;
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
    w += snprintf(o + w, n - (size_t)w, " vb0=%llx/%u/%u vp=%d,%d,%d,%d sc=%d,%d,%d,%d P=%ux%u cm=%x tg=%llx/%x",
        (unsigned long long)st->vb[0].addr, st->vb[0].size, st->vb[0].stride,
        (int)st->vp_x, (int)st->vp_y, (int)st->vp_w, (int)st->vp_h, st->sc_x, st->sc_y, st->sc_w, st->sc_h,
        g_ra_w, g_ra_h, g_ra_cmask, (unsigned long long)g_ra_addr0, (unsigned)(g_ra_cf[0]));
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
        if (q == 0) {  // b162 probe: which swizzle this bound texture object samples with (b161 own vs shared)
            const uint32_t *ss = tb->has_tex_swz ? tb->tex_swz : mt->swizzle;
            w += snprintf(o + w, n - (size_t)w, " sw%d,%d,%d,%d%s vm=%x sa=%llx", (int)ss[0], (int)ss[1], (int)ss[2], (int)ss[3],
                tb->has_tex_swz ? "" : "(t)", tb->has_view ? tb->view.setmask : 0, (unsigned long long)mt->storage_addr);
            if (tb->has_view && (tb->view.setmask & 8))  // b265: the bound view's own swizzle overrides the above
                w += snprintf(o + w, n - (size_t)w, " vsw%d,%d,%d,%d", (int)tb->view.swizzle[0], (int)tb->view.swizzle[1],
                    (int)tb->view.swizzle[2], (int)tb->view.swizzle[3]);
        }
    }
    // b162 probe: the two draws that sample the 320x180 blur texture (blur-backdrop cover + c9463038 edge mask):
    // dump cb3 (the affine scale/offset uniform block, 0x40 u32) to see alpha/scale/offset actually used
    if ((size_t)w < n) {
        const MlnLowerTexBind *tb0 = &st->tex[1][0];
        const MlnTexture *m0 = (tb0->valid && tb0->texture) ? tb0->texture : NULL;
        if (m0 && m0->format == 0x3d && m0->width == 320 && m0->height == 180) {
            const MlnLowerBufBind *u = &st->uni[1][0];  // b162: fragment-stage cb3 (uni[0][0] was the vertex stage's)
            w += snprintf(o + w, n - (size_t)w, " fcb3=%llx/%u:", (unsigned long long)u->addr, u->size);
            if (u->valid && u->addr) {
                const uint32_t *q = (const uint32_t *)(uintptr_t)u->addr;
                uint32_t nn = u->size / 4;
                if (nn > 40) nn = 40;
                for (uint32_t i = 0; i < nn && (size_t)w < n; i++) w += snprintf(o + w, n - (size_t)w, "%08x", q[i]);
            }
        }
    }
}
// b120: LARECOMP_MLN_DLOGALL=<min>-<max>:<submits>[:<maxdraws>]
//   For submissions whose draw count lies in [min,max] (e.g. 200-230 = the save screen's 211), log every draw (up to
//   <maxdraws>, default 256) for up to <submits> such submissions.  The seq-based paths above never fire on the MLN
//   path (submit_seq only advances in legacy exec.c), so this one filters by draw count instead.
static char g_la_buf[4096 * 1024];
static size_t g_la_len;
static uint32_t g_la_draws;
// b252 probe (LARECOMP_MLN_DUMPB10=1): in a passdbg-armed frame, dump every distinct 0x3d texture the fragment stage
// samples via t0 (the 320x180 frozen snapshot of the save-list blur, the 1920x1080 0x3d composite) to
// passdump/f<N>/p9xx.png, decoded as A2B10G10R10 with its real 2-bit alpha.  Queued at the draw hook, copied at the
// next vk_begin_render (outside any pass).
static void mln_pass_img_dump_one(int id, VkImage img, VkFormat fmt, uint32_t w, uint32_t h, uint32_t lv, uint32_t ly, int is3d);
static void db10_queue(const MlnLowerState *st);
static void db10_flush(void);
static int g_db10n;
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
    if (st && g_db10n < 16) db10_queue(st);
    if (g_la_min == -2) la_init();
    if (g_la_min >= 0 && g_la_left > 0 && d && d->key && st) {
        uint32_t i = g_la_draws;
        if (i < (uint32_t)g_la_maxd) {
            char b[1408];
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
// b520: let the direct-shadow path record its last driver step for rt_fatal_trace ("last vkdbg: ...")
void mlnVkSetLastDbg(const char *s) {
    if (s) { snprintf(t_last_vdbg, sizeof t_last_vdbg, "%s", s); }
}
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
// b279: slots inserted in the current epoch (span_invalidate used to scan all 8192 per UpdateUniform, ~120 times/frame)
static uint32_t g_span_act[SPAN_SLOTS];
static uint32_t g_span_nact;

// b351: 64K-bit Bloom filter of the 4 KB pages covered by active spans.  UpdateUniform is frequent (~430/frame) but
// almost never overlaps a vertex/uniform span; a definite "no shared page" skips the O(active) overlap scan below.
#define SPAN_BLOOM_BITS (1u << 16)
#define SPAN_BLOOM_WORDS (SPAN_BLOOM_BITS / 64)
static uint64_t g_span_bloom[SPAN_BLOOM_WORDS];
static inline uint32_t span_bloom_idx(uint64_t page) {
    uint64_t h = page * 0x9E3779B97F4A7C15ull;
    return (uint32_t)((h ^ (h >> 32)) & (SPAN_BLOOM_BITS - 1));
}
static void span_bloom_add(uint64_t addr, uint32_t size) {
    if (!size) return;
    uint64_t p0 = addr >> 12, p1 = (addr + size - 1) >> 12;
    for (uint64_t p = p0; p <= p1; p++) {
        uint32_t b = span_bloom_idx(p);
        g_span_bloom[b >> 6] |= 1ull << (b & 63);
        if (p == ~0ull) break;
    }
}
static int span_bloom_maybe(uint64_t lo, uint64_t hi) {
    uint64_t p0 = lo >> 12, p1 = (hi - 1) >> 12;
    if (p1 - p0 > 4096) return 1;
    for (uint64_t p = p0; p <= p1; p++) {
        uint32_t b = span_bloom_idx(p);
        if (g_span_bloom[b >> 6] & (1ull << (b & 63))) return 1;
    }
    return 0;
}

static void psc_validate_all(void);  // b364: page-write-tracking validation of persistent spans at submission start
static void span_sync_seq(void) {
    uint64_t s = vk_pending_seq();
    if (s != g_span_seq) {
        g_span_seq = s; g_span_epoch++; g_span_nact = 0;
        memset(g_span_bloom, 0, sizeof g_span_bloom);
        psc_validate_all();
    }
}

extern void vk_pages_mark_write(uint64_t addr, uint64_t size);  // internal heap write-backs: stamp pages for PSC
static void psc_invalidate_range(uint64_t lo, uint32_t size);
static void span_invalidate(uint64_t dst, uint32_t size) {
    if (!dst || !size) return;
    vk_pages_mark_write(dst, size);
    psc_invalidate_range(dst, size);  // b417: same-submission writes must drop persistent PSC entries now
    if (!g_span_nact) return;
    uint64_t lo = dst, hi = dst + size;
    if (!span_bloom_maybe(lo, hi)) return;
    if (g_span_nact >= SPAN_SLOTS) {
        for (uint32_t i = 0; i < SPAN_SLOTS; i++) {
            MlnSpanEnt *e = &g_span[i];
            if (!e->used || e->epoch != g_span_epoch) continue;
            uint64_t elo = e->addr, ehi = e->addr + e->size;
            if (elo < hi && lo < ehi) e->used = 0;
        }
        return;
    }
    for (uint32_t k = 0; k < g_span_nact; k++) {
        MlnSpanEnt *e = &g_span[g_span_act[k]];
        if (!e->used || e->epoch != g_span_epoch) continue;
        uint64_t elo = e->addr, ehi = e->addr + e->size;
        if (elo < hi && lo < ehi) e->used = 0;
    }
}

// b353: tiny direct-mapped (addr -> slot) cache in front of the 8192-slot table.  Repeated binds of the same VB/IB in
// one submission (43k hits vs 2.5k inserts per frame) would otherwise probe the 48-byte-entry table with cache misses.
#define SPAN_FC_N 512
static struct { uint64_t epoch; uint64_t addr; uint32_t idx; } g_span_fc[SPAN_FC_N];
static inline uint32_t span_fc_idx(uint64_t addr) { return (uint32_t)(((addr >> 6) * 2654435761u) ^ (addr >> 20)) & (SPAN_FC_N - 1); }
static int g_span_nocache = -1;  // b131: LARECOMP_MLN_NOSPAN=1 -> never reuse a snapshot (fresh copy every call)

// b364: persistent span cache for vertex/index ranges whose bytes do not change between frames.
// The per-submission transient cache still serves repeat binds within a frame.  New ranges in a submission copy into
// an immutable persistent slice once; the copy is later validated by the OS page write-tracking table (batched once
// per submission), NOT by re-hashing the bytes.  A range whose pages were written (or GPU-written / untrackable) is
// blacklisted and goes through the transient ring afterwards.  Slices live in 16 MB mapped chunks and are never
// overwritten, so frames in flight can keep reading old copies; allocation is capped at 128 MB.
#define PSC_TAB 32768
#define PSC_CHUNK (16u << 20)
#define PSC_MAX_CHUNKS 8
#define PSC_DYN_TAB 8192
typedef struct PscEnt {
    uint64_t addr;
    uint32_t size, chunk, off, seen;
    uint8_t used, dyn, listed;
    VkSpan sp;
} PscEnt;
typedef struct PscChunk {
    VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint32_t used;
} PscChunk;
static PscEnt *g_psc;
static PscChunk g_psc_chunks[PSC_MAX_CHUNKS];
static int g_psc_nchunks;
static VkDevice g_psc_dev;
static uint64_t *g_psc_dyn;
static uint32_t *g_psc_act, *g_psc_sort;
static uint32_t g_psc_nact, g_psc_cact;
static int g_psc_on = -1;
static uint32_t g_psc_hits, g_psc_new, g_psc_dyn_hits, g_psc_fallback;
extern int vk_pages_scan_range(uint64_t addr, uint64_t size, uint32_t *now);
extern int vk_pages_check_gen(uint64_t addr, uint64_t size, uint32_t since);
static inline uint32_t psc_slot(uint64_t addr, uint32_t size) {
    uint64_t x = addr ^ ((uint64_t)size * 0x9e3779b97f4a7c15ull);
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33;
    return (uint32_t)x & (PSC_TAB - 1);
}
static int span_pc_init(void) {
    const char *e = getenv("LARECOMP_MLN_SPANPC");
    // b420: default off again.  b414/b417/b418/b419 fixed same-submission invalidation, active-list explosion and
    // missing non-coherent flush for persistent spans, but clean A/B still shows no gain (31.15 vs 30.75fps, or worse)
    // and intermittent corrupted vertices remain suspect until validated with =1.  Opt in via =1.
    g_psc_on = (e && *e == '1' && !e[1]) && g_span_nocache <= 0;
    if (g_psc_on) {
        if (!g_psc) g_psc = (PscEnt *)calloc(PSC_TAB, sizeof *g_psc);
        if (!g_psc_dyn) g_psc_dyn = (uint64_t *)calloc(PSC_DYN_TAB, sizeof *g_psc_dyn);
        if (!g_psc_act) g_psc_act = (uint32_t *)calloc(PSC_TAB, sizeof *g_psc_act);
        if (!g_psc_sort) g_psc_sort = (uint32_t *)calloc(PSC_TAB, sizeof *g_psc_sort);
        if (!g_psc || !g_psc_dyn || !g_psc_act || !g_psc_sort) g_psc_on = 0;
    }
    if (g_psc_on && g_psc_dev && g_psc_dev != g_vk.dev) {
        memset(g_psc, 0, (size_t)PSC_TAB * sizeof *g_psc);
        memset(g_psc_chunks, 0, sizeof g_psc_chunks);
        memset(g_psc_dyn, 0, (size_t)PSC_DYN_TAB * sizeof *g_psc_dyn);
        g_psc_nchunks = 0; g_psc_nact = 0; g_psc_cact = 0;
    }
    if (g_psc_on) g_psc_dev = g_vk.dev;
    return 0;
}
static int psc_is_dyn(uint64_t addr) {
    if (!g_psc_dyn) return 0;
    uint32_t s = (uint32_t)((addr >> 8) * 2654435761u) & (PSC_DYN_TAB - 1);
    for (int i = 0; i < 16; i++, s = (s + 1) & (PSC_DYN_TAB - 1)) {
        uint64_t v = g_psc_dyn[s];
        if (!v) return 0;
        if (v == addr) return 1;
    }
    return 0;
}
static void psc_mark_dyn(uint64_t addr) {
    if (!g_psc_dyn) return;
    uint32_t s = (uint32_t)((addr >> 8) * 2654435761u) & (PSC_DYN_TAB - 1);
    for (int i = 0; i < 16; i++, s = (s + 1) & (PSC_DYN_TAB - 1)) {
        if (!g_psc_dyn[s] || g_psc_dyn[s] == addr) { g_psc_dyn[s] = addr ? addr : 1; return; }
    }
}
static void psc_invalidate_range(uint64_t lo, uint32_t size) {
    if (!g_psc || g_psc_on <= 0) return;
    uint64_t hi = lo + size;
    for (uint32_t i = 0; i < g_psc_nact; i++) {
        PscEnt *e = &g_psc[g_psc_act[i]];
        if (!e->used) continue;
        uint64_t elo = e->addr, ehi = elo + e->size;
        if (elo < hi && lo < ehi) { psc_mark_dyn(elo); e->used = 0; e->listed = 0; }
    }
}
static int psc_alloc_slice(uint32_t size, uint32_t align, VkSpan *out) {
    if (align < 256) align = 256;
    for (int c = 0; c < g_psc_nchunks; c++) {
        PscChunk *C = &g_psc_chunks[c];
        uint32_t off = (C->used + align - 1) & ~(align - 1);
        if (off + size <= PSC_CHUNK) {
            C->used = off + size;
            *out = (VkSpan){C->buf, off, C->ptr + off};
            return 1;
        }
    }
    if (g_psc_nchunks >= PSC_MAX_CHUNKS) return 0;
    PscChunk *C = &g_psc_chunks[g_psc_nchunks];
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size > PSC_CHUNK ? size : PSC_CHUNK,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &C->buf, &C->mem, &info) != VK_SUCCESS) return 0;
    C->ptr = info.pMappedData;
    if (!C->ptr) { vmaDestroyBuffer(g_vk.vma, C->buf, C->mem); memset(C, 0, sizeof *C); return 0; }
    C->used = 0;
    g_psc_nchunks++;
    uint32_t off = 0;
    uint32_t used = (off + size + align - 1) & ~(align - 1);
    C->used = used < size ? size : used;
    *out = (VkSpan){C->buf, off, C->ptr};
    return 1;
}
static int psc_cmp_addr(const void *a, const void *b) {
    uint64_t x = g_psc[*(const uint32_t *)a].addr, y = g_psc[*(const uint32_t *)b].addr;
    return x < y ? -1 : x > y ? 1 : 0;
}
static void psc_validate_all(void) {
    if (g_psc_on < 0) span_pc_init();
    if (!g_psc_on || !g_psc || !g_psc_nact) return;
    // Compact the active index first: invalidated/blacklisted entries used to stay forever, so nact grew to PSC_TAB
    // and every span_invalidate range scan walked tens of thousands of dead slots.
    uint32_t na = 0;
    for (uint32_t i = 0; i < g_psc_nact; i++) {
        uint32_t idx = g_psc_act[i];
        PscEnt *e = &g_psc[idx];
        if (!e->used || e->dyn) { e->listed = 0; continue; }
        g_psc_act[na++] = idx;
    }
    g_psc_nact = na;
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_psc_nact; i++) {
        uint32_t idx = g_psc_act[i];
        PscEnt *e = &g_psc[idx];
        if (e->used && !e->dyn) g_psc_sort[n++] = idx;
    }
    if (!n) return;
    if (n > 1) qsort(g_psc_sort, n, sizeof g_psc_sort[0], psc_cmp_addr);
    for (uint32_t i = 0; i < n;) {
        uint64_t lo = g_psc[g_psc_sort[i]].addr;
        uint64_t hi = lo + g_psc[g_psc_sort[i]].size;
        uint32_t j = i + 1;
        while (j < n) {
            PscEnt *e = &g_psc[g_psc_sort[j]];
            if (e->addr > ((hi + 16 * 4096 + 4095) & ~4095ull)) break;
            uint64_t eh = e->addr + e->size;
            if (eh > hi) hi = eh;
            j++;
        }
        uint32_t now = 0;
        int rc = vk_pages_scan_range(lo, hi - lo, &now);
        for (uint32_t k = i; k < j; k++) {
            PscEnt *e = &g_psc[g_psc_sort[k]];
            if (!e->used) continue;
            int ch = rc < 0 ? -1 : vk_pages_check_gen(e->addr, e->size, e->seen);
            if (ch != 0) {
                psc_mark_dyn(e->addr);
                e->used = 0; e->dyn = 0; e->listed = 0;
                g_psc_dyn_hits++;
            } else {
                e->seen = now;
            }
        }
        i = j;
    }
}
static void psc_flush_slice(VkSpan sp, uint32_t size) {
    for (int c = 0; c < g_psc_nchunks; c++) {
        PscChunk *C = &g_psc_chunks[c];
        if (C->buf == sp.buf) { vmaFlushAllocation(g_vk.vma, C->mem, sp.off, size); return; }
    }
}
static int span_pc_get(uint64_t addr, uint32_t size, uint32_t align, VkSpan *out) {
    if (g_psc_on < 0) span_pc_init();
    if (!g_psc_on || !g_psc || size > (8u << 20)) return 0;
    if (psc_is_dyn(addr)) { g_psc_dyn_hits++; return 0; }
    uint32_t s = psc_slot(addr, size);
    PscEnt *e = NULL;
    for (int i = 0; i < 64; i++, s = (s + 1) & (PSC_TAB - 1)) {
        PscEnt *c = &g_psc[s];
        if (!c->used) { e = c; break; }
        if (c->addr == addr && c->size == size) { e = c; break; }
    }
    if (!e) { g_psc_fallback++; return 0; }
    if (e->used) {
        if (e->dyn) { g_psc_dyn_hits++; return 0; }
        g_psc_hits++;
        *out = e->sp;
        return 1;
    }
    uint32_t now = 0;
    if (vk_pages_scan_range(addr, size, &now) < 0) { psc_mark_dyn(addr); g_psc_fallback++; return 0; }
    VkSpan sp;
    if (!psc_alloc_slice(size, align, &sp)) { g_psc_fallback++; return 0; }
    memcpy(sp.ptr, (const void *)(uintptr_t)addr, size);
    psc_flush_slice(sp, size);  // b419: mapped memory may be non-coherent; make the fill visible before GPU reads it
    e->addr = addr; e->size = size; e->seen = now; e->sp = sp; e->used = 1; e->dyn = 0;
    if (!e->listed && g_psc_nact < PSC_TAB) {
        e->listed = 1;
        g_psc_act[g_psc_nact++] = (uint32_t)(e - g_psc);
    }
    g_psc_new++;
    *out = sp;
    return 1;
}
// b461: content-hashed persistent VB/IB span cache (experiment, LARECOMP_MLN_SPANHASH=1).  PSC (b364-420) used OS page
// write tracking and had no net gain; this validates by hashing the guest bytes (word-wise fast hash) and only promotes
// a range to an immutable persistent slice once the same (addr,size,hash) was seen in two different submissions.  Slices
// are never overwritten (frames in flight can keep reading them); changed content goes through the transient copy.
static uint64_t plan_fast_hash64(const void *p, uint32_t n);
#define SHC_TAB 16384
typedef struct ShcEnt {
    uint64_t addr, hash, last_pend;
    uint32_t size;
    uint8_t state;  // 0 empty, 1 candidate, 2 persistent slice
    VkSpan sp;
} ShcEnt;
static ShcEnt *g_shc;
static int g_shc_on = -1;
static uint32_t g_shc_hits, g_shc_new, g_shc_promote, g_shc_changed;
static inline uint32_t shc_slot(uint64_t addr, uint32_t size) {
    uint64_t x = addr ^ ((uint64_t)size * 0x9e3779b97f4a7c15ull);
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33;
    return (uint32_t)x & (SHC_TAB - 1);
}
static int span_hash_get(uint64_t addr, uint32_t size, uint32_t align, VkSpan *out) {
    if (g_shc_on < 0) {
        const char *e = getenv("LARECOMP_MLN_SPANHASH");
        g_shc_on = e && *e && atoi(e) != 0;
    }
    if (!g_shc_on) return 0;
    if (!addr || size < 8192 || size > (8u << 20)) return 0;
    if (!g_shc) { g_shc = (ShcEnt *)calloc(SHC_TAB, sizeof *g_shc); if (!g_shc) { g_shc_on = 0; return 0; } }
    uint64_t pend = vk_pending_seq();
    uint64_t h = plan_fast_hash64((const void *)(uintptr_t)addr, size);
    uint32_t s = shc_slot(addr, size);
    ShcEnt *e = NULL;
    for (int i = 0; i < 16; i++, s = (s + 1) & (SHC_TAB - 1)) {
        ShcEnt *c = &g_shc[s];
        if (c->state == 0) { e = c; break; }
        if (c->addr == addr && c->size == size) { e = c; break; }
    }
    if (!e) return 0;
    if (e->state == 2 && e->hash == h) {
        g_shc_hits++;
        *out = e->sp;
        return 1;
    }
    if (e->state != 0 && e->hash == h) {  // candidate from an earlier submission: promote to persistent
        VkSpan sp;
        if (!psc_alloc_slice(size, align, &sp)) return 0;
        memcpy(sp.ptr, (const void *)(uintptr_t)addr, size);
        psc_flush_slice(sp, size);
        e->state = 2; e->sp = sp; e->last_pend = pend;
        g_shc_promote++;
        *out = sp;
        return 1;
    }
    if (e->state != 0) g_shc_changed++;
    e->addr = addr; e->size = size; e->hash = h; e->state = 1; e->last_pend = pend;
    g_shc_new++;
    return 0;
}
static VkSpan span_new_copy(uint64_t addr, uint32_t size, uint32_t align) {
    VkSpan sp;
    if (!g_span_nocache && span_hash_get(addr, size, align, &sp)) return sp;
    if (!g_span_nocache && span_pc_get(addr, size, align, &sp)) return sp;
    return vk_transient_copy((const void *)(uintptr_t)addr, size, align);
}
static VkSpan span_copy(uint64_t addr, uint32_t size, uint32_t align) {
    if (!addr) return (VkSpan){0};
    if (!size) size = 16;
    if (size > (48u << 20)) size = 48u << 20;
    span_sync_seq();
    if (g_span_nocache < 0) { const char *e = getenv("LARECOMP_MLN_NOSPAN"); g_span_nocache = e && *e && atoi(e) != 0; }
    if (g_span_nocache) { g_span_new++; pf_spannew++; pf_spanbytes += size; return vk_transient_copy((const void *)(uintptr_t)addr, size, align); }
    uint32_t fh = span_fc_idx(addr);
    if (g_span_fc[fh].epoch == g_span_epoch && g_span_fc[fh].addr == addr) {
        MlnSpanEnt *fe = &g_span[g_span_fc[fh].idx];
        if (fe->used && fe->epoch == g_span_epoch && fe->addr == addr && fe->size >= size) {
            g_span_hit++; pf_spanhit++;
            if (fe->size != size) { g_span_cover++; pf_spancover += size; }
            return fe->sp;
        }
    }
    uint32_t h = (uint32_t)(((addr >> 4) ^ (addr >> 12)) * 2654435761u) & (SPAN_SLOTS - 1);
    for (uint32_t i = 0; i < 24; i++) {
        MlnSpanEnt *e = &g_span[(h + i) & (SPAN_SLOTS - 1)];
        if (!e->used || e->epoch != g_span_epoch) {
            VkSpan sp = span_new_copy(addr, size, align);
            if (!sp.buf) return sp;
            e->used = 1; e->addr = addr; e->size = size; e->epoch = g_span_epoch; e->sp = sp;
            if (g_span_nact < SPAN_SLOTS) g_span_act[g_span_nact++] = (h + i) & (SPAN_SLOTS - 1);
            span_bloom_add(addr, size);
            g_span_fc[fh].epoch = g_span_epoch; g_span_fc[fh].addr = addr; g_span_fc[fh].idx = (h + i) & (SPAN_SLOTS - 1);
            g_span_new++; pf_spannew++; pf_spanbytes += size;
            return sp;
        }
        if (e->addr == addr) {
            if (e->size >= size) {
                g_span_hit++; pf_spanhit++;
                if (e->size != size) { g_span_cover++; pf_spancover += size; }
                g_span_fc[fh].epoch = g_span_epoch; g_span_fc[fh].addr = addr; g_span_fc[fh].idx = (h + i) & (SPAN_SLOTS - 1);
                return e->sp;
            }
            // b344: same source grown to a larger range: copy it and replace the entry (the larger span serves
            // every later smaller request; earlier draws keep the old VkSpan values they were given)
            VkSpan sp = span_new_copy(addr, size, align);
            if (!sp.buf) return sp;
            e->size = size; e->sp = sp;
            span_bloom_add(addr, size);
            g_span_fc[fh].epoch = g_span_epoch; g_span_fc[fh].addr = addr; g_span_fc[fh].idx = (h + i) & (SPAN_SLOTS - 1);
            g_span_new++; pf_spannew++; pf_spanbytes += size;
            return sp;
        }
    }
    g_span_new++; pf_spannew++; pf_spanbytes += size;
    return span_new_copy(addr, size, align);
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
    // b221 (review2-3): the image's layout is GENERAL (transitioned from UNDEFINED by the upload, a clear, or the
    // attachment init below).  A brand-new image first used as a render attachment (depth ones never upload) needs the
    // UNDEFINED -> GENERAL transition before the pass declares initialLayout GENERAL.
    uint8_t layout_ok;
    uint8_t upload_tried, upload_pending;
    // b222 (review2-2 #1): the upload outcome is its own state - `upload_tried` only says an attempt was made.  The
    // five states (see MLN_UPL_*): never attempted / full / partial (tail levels or layers missing) / temporary failure
    // (retry-limited) / unsupported (never retried).  Only TEMPORARY is ever retried, and never over GPU-written
    // content.  upl_levels/upl_layers = how many levels/layers the last full or partial upload actually copied.
    uint8_t upl_state, upl_retry;
    uint16_t upl_levels, upl_layers;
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
    // b221 (review2-2): guest address span the page write tracking must watch.  upload_bytes is the packed content
    // length (the hash covers exactly those bytes); with a row pitch > row the last row sits at (hb-1)*pitch + row,
    // so checking only upload_bytes misses writes to the tail rows.  Set at upload; 0 = fall back to upload_bytes.
    uint64_t track_bytes;
    uint64_t data_hash;
    uint32_t wgen;
    uint32_t cpuedit_hits;  // b208: LOAD passes where the guest storage of this GPU-owned target was written since the last look
    uint8_t probe_na;       // b208: vk_pages_changed unavailable for this texture (no page write tracking / outside the heap)
    uint32_t check_frame;
    // b199: GPU->CPU texture write-back (legacy exec.c wb_*).  MLN images only live in Vulkan memory; colour targets
    // the game reads back on the CPU (terrain height tiles 256x256 R16 flag 0x40, water colour, exposure 1x1 ...)
    // never reached guest memory.  wb_kind: 0 no, 1 small (<= WB_MAX), 2 big/linear (<= 1 MB); wb_wb/wb_hb/wb_bpb/
    // wb_bh = level-0 block geometry for tegra_swizzle / linear rows; gpu_owned = rendered into by MLN (skip the
    // CPU->GPU dynamic refresh: guest memory is the write-back's output).
    uint8_t gpu_owned;
    uint8_t wb_kind;
    uint8_t wb_bh;
    uint16_t wb_bpb;
    uint32_t wb_wb, wb_hb;
    uint32_t up_stride;     // b199: non-linear guest layer stride (lsize) for the level-0 guest hash / refresh
    uint8_t nalt;
    MlnVkSlice *slice;      // b152: (lv, ly, fmt) slice views for layered / mip-level render targets
    uint32_t nslice, cslice;
    // b289: color-feedback snapshot (see vk_feedback_prepare): sampled copy of an image that is also a color attachment
    // of the open pass (Maleoon returns 0 when a currently-bound color attachment is sampled).  fb_view carries the
    // bound swizzle signature fb_sig.
    VkImage fb_img;
    VmaAllocation fb_alloc;
    VkImageView fb_view;
    VkFormat fb_fmt;
    uint32_t fb_w, fb_h, fb_sig;
} MlnVkTex;

static MlnVkTex *g_tex;
static uint32_t g_ntex, g_ctex, g_texfail;
// b279: pointer -> index map for MlnVkTex (g_tex is append-only).  Before this, vk_tex_get and the per-draw pre-upload
// scan were linear over g_ntex (1200+), costing ~35 ms/frame.
static uint32_t *g_tex_ht;
static uint32_t g_tex_ht_cap;
static uint32_t vk_tex_ptr_hash(const MlnTexture *t) {
    uint64_t x = (uint64_t)(uintptr_t)t;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33;
    return (uint32_t)x;
}
static void vk_tex_ht_insert(uint32_t idx) {
    if (!g_tex_ht || (g_ntex + 1) * 2 >= g_tex_ht_cap) {
        uint32_t ncap = g_tex_ht_cap ? g_tex_ht_cap * 2 : 256;
        uint32_t *nt = (uint32_t *)calloc(ncap, sizeof *nt);
        if (!nt) return;
        free(g_tex_ht);
        g_tex_ht = nt; g_tex_ht_cap = ncap;
        for (uint32_t j = 0; j < idx; j++) {
            uint32_t s = vk_tex_ptr_hash(g_tex[j].src) & (ncap - 1);
            while (nt[s]) s = (s + 1) & (ncap - 1);
            nt[s] = j + 1;
        }
    }
    uint32_t s = vk_tex_ptr_hash(g_tex[idx].src) & (g_tex_ht_cap - 1);
    while (g_tex_ht[s] && g_tex_ht[s] != idx + 1) s = (s + 1) & (g_tex_ht_cap - 1);
    g_tex_ht[s] = idx + 1;
}
static int vk_tex_find(const MlnTexture *t) {
    if (!t || !g_tex_ht || !g_tex_ht_cap) return -1;
    uint32_t s = vk_tex_ptr_hash(t) & (g_tex_ht_cap - 1);
    for (uint32_t i = 0; i < g_tex_ht_cap; i++) {
        uint32_t e = g_tex_ht[s];
        if (!e) return -1;
        if (e <= g_ntex && g_tex[e - 1].src == t) return (int)(e - 1);
        s = (s + 1) & (g_tex_ht_cap - 1);
    }
    return -1;
}

// b350: direct-mapped src -> g_tex index cache.  g_tex only grows (an entry's index never changes), so positive
// hits stay valid; negative results are not cached because a texture is inserted on first use.
#define MLN_TEX_FC_N 512
static struct { const MlnTexture *src; int idx; } g_tex_fc[MLN_TEX_FC_N];
static inline int vk_tex_find_fast(const MlnTexture *t) {
    if (!t) return -1;
    uint32_t h = vk_tex_ptr_hash(t) & (MLN_TEX_FC_N - 1);
    if (g_tex_fc[h].src == t && g_tex_fc[h].idx >= 0) return g_tex_fc[h].idx;
    int idx = vk_tex_find(t);
    if (idx >= 0) { g_tex_fc[h].src = t; g_tex_fc[h].idx = idx; }
    return idx;
}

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
static void mln_wb_classify(MlnVkTex *e, MlnTexture *t);  // b199 (defined before vk_begin_render)

// ---- b76: NVN component swizzle -> VkComponentMapping (same rule as legacy textures.c vk_view) ----
// NVN swizzle: 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1.  Formats whose alpha is not stored
// (RGB8 / BGRX / RGBX etc.) read alpha as one where the swizzle picks it.  All-zero swizzle = never set: identity.
static int mln_fmt_alpha_one(uint32_t f) {
    return f == 0x19 || f == 0x37 || f == 0x6D || f == 0x71 || f == 0x76 || f == 0x98 || f == 0x9A || f == 0x9B;
}
static VkComponentMapping mln_swz_map_fmt(const uint32_t *s, uint32_t fmt, uint32_t *sig) {
    uint8_t c[4];
    VkComponentMapping id = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                             VK_COMPONENT_SWIZZLE_IDENTITY};
    for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? (uint8_t)s[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) {  // never set: identity
        if (mln_fmt_alpha_one(fmt)) { id.a = VK_COMPONENT_SWIZZLE_ONE; *sig = 0x100u; }
        else *sig = 0;
        return id;
    }
    if (mln_fmt_alpha_one(fmt))
        for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
    // sig is only an in-process view-cache key + log tag (vk_tex_swz_view / vk_tex_arr_view / texview swz).
    // The old encoding `1u | c0 | c1<<4 | ...` OR-ed 1 into the low nibble, so c0=2 and c0=3 collided:
    // (2,3,4,5) RGBA and (3,3,4,5) GGBA both gave 0x5433 -> a cached view with the wrong mapping could be reused
    // (review 2026-12-27 §2.3; not hit in the b205 session). Bit 16 marks "mapping present" so all 4 nibbles are free;
    // 0 / 0x100 (identity markers above) stay outside the new range (0x10000..0x15555).
    *sig = 0x10000u | (uint32_t)c[0] | ((uint32_t)c[1] << 4) | ((uint32_t)c[2] << 8) | ((uint32_t)c[3] << 12);
    VkComponentMapping sw = {(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                             (VkComponentSwizzle)(c[3] + 1)};
    return sw;
}
static VkComponentMapping mln_swz_map(const MlnTexture *t, const MlnTextureView *v, uint8_t has_view, uint32_t *sig) {
    const uint32_t *s = (has_view && v && (v->setmask & 8)) ? v->swizzle : t->swizzle;
    return mln_swz_map_fmt(s, t->format, sig);
}
// b161: the component mapping a bound texture object samples with: the bound view's swizzle override (setmask & 8),
// else the bound OBJECT's own swizzle (MlnTexSlot.tex_swz), else the (shared) MlnTexture's swizzle.
static VkComponentMapping mln_bind_swz_map(const MlnLowerTexBind *tb, uint32_t *sig) {
    const MlnTexture *t = tb->texture;
    if (tb->has_view && (tb->view.setmask & 8)) return mln_swz_map(t, &tb->view, 1, sig);
    if (tb->has_tex_swz) return mln_swz_map_fmt(tb->tex_swz, t->format, sig);
    return mln_swz_map(t, NULL, 0, sig);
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

// b222 (review2-2 #1): five upload states (MlnVkTex.upl_state).  `upload_tried` stays "an attempt happened".
#define MLN_UPL_NEVER 0        // never attempted (no storage yet / deferred)
#define MLN_UPL_FULL 1         // every level and layer is in the image
#define MLN_UPL_PARTIAL 2      // some levels or layers copied (legacy partial-layer / level-0-only linear paths)
#define MLN_UPL_TEMPORARY 3    // transient failure (transient/malloc alloc): retried while retries remain
#define MLN_UPL_UNSUPPORTED 4  // format/size/layout not uploadable: never retried
#define MLN_UPL_MAX_RETRY 2    // extra attempts after the first transient failure
static uint64_t g_upl_partial_miss;  // views asking for a level/layer a partial upload does not cover (b222)
static uint32_t g_upl_partial_log;

// b222: does this texture still want an upload attempt?  Never tried -> yes.  Temporary failure -> yes while retries
// remain and the image holds nothing the GPU wrote (a retry must never overwrite rendered content - gpu_owned /
// has_content).  Full / partial / unsupported -> no: the state, not upload_tried, decides usability.
static int mln_tex_needs_upload(const MlnVkTex *e) {
    if (e->upl_state == MLN_UPL_NEVER) return 1;
    if (e->upl_state != MLN_UPL_TEMPORARY) return 0;
    if (e->upl_retry >= MLN_UPL_MAX_RETRY) return 0;
    if (e->gpu_owned || e->has_content) return 0;
    return 1;
}

static void awatch_begin(const MlnTexture *mt, MlnVkTex *vt);
static void awatch_flush(void);
static void awpix_flush(void);
static MlnVkTex *vk_tex_get(MlnTexture *t) {
    if (!t || !have_device() || t->width <= 0 || t->height <= 0) return NULL;
    uint64_t pft0 = 0;
    int pfo = pf_on();
    if (pfo) pft0 = pf_now();
    int fi = vk_tex_find(t);
    if (fi >= 0) {
        MlnVkTex *e = &g_tex[fi];
        if (!e->upload_pending && t->storage_addr && !e->depth && mln_tex_needs_upload(e)) {
            if (vk_rendering_active()) e->upload_pending = 1;  // deferred: copies are not allowed inside a pass
            else vk_tex_upload(e);
        }
        if (pfo) pf_texget_ns += pf_now() - pft0;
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
    if (!e.depth && !e.bc_bpp) mln_wb_classify(&e, t);  // b199: eligible for GPU->CPU write-back?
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
    vk_tex_ht_insert(g_ntex - 1);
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
static struct { VkImage img; VkFormat fmt; uint32_t w, h; int id; } g_db10q[16];
static uint64_t g_db10sa[16];
static uint8_t g_db10done[16];
static int g_db10on = -1;
static int g_db10s_on = -1, g_db10s_done;
static void db10_queue(const MlnLowerState *st) {
    if (g_db10on < 0) { const char *e = getenv("LARECOMP_MLN_DUMPB10"); g_db10on = e && *e && strcmp(e, "0") != 0; }
    if (g_db10s_on < 0) { const char *e = getenv("LARECOMP_MLN_DB10S"); g_db10s_on = e && *e && strcmp(e, "0") != 0; }
    if ((!g_db10on || !passdbg_armed()) && !g_db10s_on) return;
    if (g_db10n >= 16) return;
    const MlnLowerTexBind *tb = &st->tex[1][0];
    if (!tb->valid || !tb->texture) return;
    const MlnTexture *mt = tb->texture;
    if (mt->format != 0x3d || !mt->storage_addr) return;
    {   // b259: LARECOMP_MLN_DB10S: dump the texture sampled by the draw that fills the snapshot (target 3d3248400)
        if (g_db10s_on && !g_db10s_done && g_ra_addr0 == 0x3d3248400ULL && g_db10n < 16) {
            MlnVkTex *vt2 = vk_tex_get((MlnTexture *)mt);
            if (vt2 && vt2->img) {
                g_db10sa[g_db10n] = mt->storage_addr | (1ULL << 62);
                g_db10q[g_db10n].img = vt2->img; g_db10q[g_db10n].fmt = vt2->fmt;
                g_db10q[g_db10n].w = vt2->w; g_db10q[g_db10n].h = vt2->h;
                g_db10q[g_db10n].id = 915;
                g_db10done[g_db10n] = 0;
                LOG("[mln] dumpb10s: snapshot-pass source sa=%llx %ux%u fmt=%x -> p915\n",
                    (unsigned long long)mt->storage_addr, (unsigned)vt2->w, (unsigned)vt2->h, (unsigned)mt->format);
                g_db10n++;
                g_db10s_done = 1;
            }
        }
    }
    for (int i = 0; i < g_db10n; i++) if (g_db10sa[i] == mt->storage_addr) return;
    MlnVkTex *vt = vk_tex_get((MlnTexture *)mt);
    if (!vt || !vt->img) return;
    g_db10sa[g_db10n] = mt->storage_addr;
    g_db10q[g_db10n].img = vt->img; g_db10q[g_db10n].fmt = vt->fmt; g_db10q[g_db10n].w = vt->w; g_db10q[g_db10n].h = vt->h;
    g_db10q[g_db10n].id = 920 + g_db10n;  // b255: unique id per queued sampled texture (was 901/902 -> 320x180 chain textures collided)
    g_db10done[g_db10n] = 0;
    LOG("[mln] dumpb10 queued: sa=%llx %ux%u fmt=%x -> p%03d\n", (unsigned long long)mt->storage_addr, (unsigned)vt->w, (unsigned)vt->h, (unsigned)mt->format, g_db10q[g_db10n].id);
    g_db10n++;
}
static void db10_flush(void) {
    for (int i = 0; i < g_db10n; i++) {
        if (g_db10done[i]) continue;
        g_db10done[i] = 1;
        mln_pass_img_dump_one(g_db10q[i].id, g_db10q[i].img, g_db10q[i].fmt, g_db10q[i].w, g_db10q[i].h, 0, 0, 0);
    }
}
// b255: dump every 0x3d render target written during an armed frame (first pass end after it is bound).  Distinguishes
// "the blur chain's input sample is already dim" from "writing the chain's own 0x3d targets is dim".
static int g_db10t_on = -1, g_db10t_n;
static uint64_t g_db10t_sa[16];
static struct { VkImage img; VkFormat fmt; uint32_t w, h; uint64_t sa; int valid; uint32_t hv, sm, vfmt, wfmt, lv, ly; int idover; } g_db10t_cur;
// b260: LARECOMP_MLN_DB10W=<hexaddr,...>: dump EVERY pass that writes one of these 0x3d targets (time sequence)
static uint64_t g_db10w_t[8]; static int g_db10w_nt, g_db10w_init, g_db10w_dumps;
static int db10w_match(uint64_t sa) {
    if (!g_db10w_init) {
        g_db10w_init = 1;
        const char *e = getenv("LARECOMP_MLN_DB10W");
        if (e && *e) {
            const char *p = e;
            while (*p && g_db10w_nt < 8) {
                char *end = NULL;
                uint64_t v = strtoull(p, &end, 16);
                if (!end || end == p) break;
                g_db10w_t[g_db10w_nt++] = v;
                p = end;
                while (*p == ',' || *p == ' ') p++;
            }
        }
    }
    for (int i = 0; i < g_db10w_nt; i++) if (g_db10w_t[i] == sa) return 1;
    return 0;
}
static void db10t_begin(const MlnTexture *mt, MlnVkTex *vt) {
    if (g_db10t_on < 0) { const char *e = getenv("LARECOMP_MLN_DB10T"); g_db10t_on = e && *e && strcmp(e, "0") != 0; }
    g_db10t_cur.valid = 0; g_db10t_cur.idover = 0;
    if (!g_db10t_on || !vt || !vt->img || !mt) return;
    if (mt->format != 0x3d) return;
    if (db10w_match(mt->storage_addr)) {
        if (g_db10w_dumps >= 60) return;
        g_db10t_cur.img = vt->img; g_db10t_cur.fmt = vt->fmt; g_db10t_cur.w = vt->w; g_db10t_cur.h = vt->h;
        g_db10t_cur.sa = mt->storage_addr; g_db10t_cur.valid = 1;
        g_db10t_cur.idover = 940 + g_db10w_dumps++;
        return;
    }
    for (int i = 0; i < g_db10t_n; i++) if (g_db10t_sa[i] == mt->storage_addr) return;
    if (g_db10t_n >= 16) return;
    g_db10t_sa[g_db10t_n] = mt->storage_addr;
    g_db10t_cur.img = vt->img; g_db10t_cur.fmt = vt->fmt; g_db10t_cur.w = vt->w; g_db10t_cur.h = vt->h;
    g_db10t_cur.sa = mt->storage_addr; g_db10t_cur.valid = 1;
}
static void db10t_flush(void) {
    if (!g_db10t_cur.valid) return;
    g_db10t_cur.valid = 0;
    int id = g_db10t_cur.idover ? g_db10t_cur.idover : 910 + g_db10t_n;
    if (!g_db10t_cur.idover) g_db10t_n++;
    g_db10t_cur.idover = 0;
    LOG("[mln] dumpb10t: sa=%llx %ux%u fmt=%x -> p%03d hv=%u sm=%x vfmt=%x wfmt=%u lv=%u ly=%u\n", (unsigned long long)g_db10t_cur.sa,
        g_db10t_cur.w, g_db10t_cur.h, (unsigned)g_db10t_cur.fmt, id, g_db10t_cur.hv, g_db10t_cur.sm, g_db10t_cur.vfmt,
        g_db10t_cur.wfmt, g_db10t_cur.lv, g_db10t_cur.ly);
    mln_pass_img_dump_one(id, g_db10t_cur.img, g_db10t_cur.fmt, g_db10t_cur.w, g_db10t_cur.h, 0, 0, 0);
}

static VkImageView vk_tex_swz_view(MlnVkTex *vt, const MlnLowerTexBind *tb) {
    if (!tb || !tb->texture) return vt->view;
    if (tex_aspect(tb->texture) != VK_IMAGE_ASPECT_COLOR_BIT) return vt->view;
    uint32_t sig = 0;
    VkComponentMapping m = mln_bind_swz_map(tb, &sig);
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
static uint32_t g_rtslice_views, g_rtslice_fail_log;
// b223 (review3): fallback=0 (render targets / clears) returns VK_NULL_HANDLE when the slice view cannot be created
// instead of silently handing back the parent view (which would draw the base level/layer at the slice's extent);
// fallback=1 (sampling binds) keeps the old parent-view fallback (a null descriptor view is not an option there).
static VkImageView vk_tex_slice_view_ex(MlnVkTex *vt, uint32_t lv, uint32_t ly, VkFormat fmt, int fallback) {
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
    if (vkCreateImageView(g_vk.dev, &vci, NULL, &v) != VK_SUCCESS) {
        if (g_rtslice_fail_log++ < 8)
            LOG("[mln] slice view FAILED fmt=0x%x %ux%u lv=%u ly=%u -> %s\n", t->format, vt->w, vt->h, lv, ly,
                fallback ? "parent view (sampling)" : "pass/clear refused");
        return fallback ? vt->view : VK_NULL_HANDLE;
    }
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
// (b223 review3): sampling binds keep the parent-view fallback; render targets / clears use vk_tex_slice_view_ex(..., 0)
static VkImageView vk_tex_slice_view(MlnVkTex *vt, uint32_t lv, uint32_t ly, VkFormat fmt) {
    return vk_tex_slice_view_ex(vt, lv, ly, fmt, 1);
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
    VkComponentMapping m = mln_bind_swz_map(tb, &sig);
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

static uint64_t mln_fnv(uint64_t h, const void *p, size_t n) {  // b284: 4-way 64-bit word hash (was byte-serial FNV; 8MB hash 6-10ms -> ~1-2ms)
    const uint8_t *s = (const uint8_t *)p;
    const uint64_t P = 0x100000001B3ull;
    uint64_t h1 = h ^ 0x9e3779b97f4a7c15ull, h2 = h ^ 0xc2b2ae3d27d4eb4full, h3 = h ^ 0x165667b19e3779f9ull;
    while (n >= 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, s, 8); memcpy(&w1, s + 8, 8); memcpy(&w2, s + 16, 8); memcpy(&w3, s + 24, 8);
        h = (h ^ w0) * P; h1 = (h1 ^ w1) * P; h2 = (h2 ^ w2) * P; h3 = (h3 ^ w3) * P;
        s += 32; n -= 32;
    }
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, s, 8);
        h = (h ^ w) * P;
        s += 8; n -= 8;
    }
    uint64_t mix = h ^ (h1 * P) ^ (h2 * P) ^ (h3 * P);
    while (n--) { mix ^= *s++; mix *= P; }
    return mix;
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
// b199: content hash of a non-linear (tegra-tiled) guest texture's raw storage: `use_layers` layers of `lsize` bytes
// each (covers every mip level; the guest keeps layer l at storage_addr + l * lsize).
static uint64_t mln_guest_hash_layers(const MlnTexture *t, uint32_t lsize, uint32_t use_layers) {
    const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
    uint64_t h = 1469598103934665603ull;
    for (uint32_t l = 0; l < use_layers; l++) h = mln_fnv(h, src + (uint64_t)l * lsize, lsize);
    return h;
}

// b214: LARECOMP_MLN_TWATCH=<hex>[,<hex>...] - follow named guest textures (upload, refresh decision, RT use, t0 binds).
// 0 = no; 1..8 = index+1 of the watched address.
static int mln_twatch_hit(uint64_t addr, int *which) {
    static int init; static uint64_t a[8]; static int n;
    if (!init) {
        init = 1;
        const char *e = getenv("LARECOMP_MLN_TWATCH");
        while (e && *e && n < 8) {
            while (*e == ' ' || *e == ',') e++;
            if (!*e) break;
            char *end;
            uint64_t v = strtoull(e, &end, 16);
            if (end == e) break;
            a[n++] = v; e = end;
        }
    }
    for (int i = 0; i < n; i++) if (a[i] == addr) { if (which) *which = i; return 1; }
    return 0;
}

// b221 (review2-2): address span of a row-pitched guest image: rows start at y*pitch and each is `row` bytes, so the
// last byte touched is at (hb-1)*pitch + row.  With pitch == row (or a single row) it is just the packed length.
static inline uint64_t mln_linear_track_bytes(uint64_t row, uint64_t pitch, uint32_t hb) {
    if (pitch <= row || hb < 2) return row * hb;
    return (uint64_t)(hb - 1) * pitch + row;
}
// (the length every vk_pages_changed query on this texture watches; hash/data_hash keep using upload_bytes)
static inline uint64_t mln_track_len(const MlnVkTex *e) { return e->track_bytes ? e->track_bytes : e->upload_bytes; }

// b222 (review2-2 #1): record an upload outcome on the texture and return it.  A reload (CPU-edited GPU-owned target
// re-upload) that fails leaves the previous state alone - the image still holds what the GPU wrote.
static int mln_upl_result(MlnVkTex *e, int reload, int state, uint32_t lv, uint32_t ly) {
    if (state == MLN_UPL_NEVER) return state;
    if (reload && state != MLN_UPL_FULL && state != MLN_UPL_PARTIAL) return state;
    e->upl_state = (uint8_t)state;
    e->upl_levels = (uint16_t)(lv > 0xFFFFu ? 0xFFFFu : lv);
    e->upl_layers = (uint16_t)(ly > 0xFFFFu ? 0xFFFFu : ly);
    return state;
}

// b208: reload=1 is the "CPU wrote this GPU-owned target again" re-upload (legacy upload_for_load): the image already
// lives in GENERAL and is in use by earlier recorded draws, so no UNDEFINED->GENERAL layout op (that would discard and
// is a WAR hazard) - an all-commands barrier in program order instead, then the copies (same buffers/paths).
// b222 (review2-2 #1): returns the upload state (MLN_UPL_*), see mln_upl_result.
static int vk_tex_upload_now_ex(MlnVkTex *e, int reload) {
    MlnTexture *t = e->src;
    if (e->depth || !t->storage_addr || !t->storage_size) return mln_upl_result(e, reload, MLN_UPL_NEVER, 0, 0);
    const FormatInfo *fi = nvn_format_info(t->format);
    if (!fi || !fi->bpb) { g_tex_skip_fmt++; return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0); }
    uint32_t w = e->w, h = e->h, bpb = fi->bpb;
    if (t->format == 0x19 || t->format == 0x98) { g_tex_skip_fmt++; return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0); }  // 3-byte texels expanded to 4 in vk_format
    // b72: block-compressed textures (BC1-7 / ASTC) are uploaded compressed, as the legacy textures.c path does on
    // OHOS (the device samples BC natively; before this the image stayed undefined: title background and the menu
    // font textures - BC1/BC4 - sampled garbage). The texel block is fi->bw x fi->bh with fi->bpb bytes; the tegra
    // layout works in blocks (ll.wb/ll.hb) the same way.
    uint32_t bw = fi->bw ? fi->bw : 1, bh = fi->bh ? fi->bh : 1;
    uint32_t wb = (w + bw - 1) / bw, hb = (h + bh - 1) / bh;
    uint32_t layers = e->layers ? e->layers : 1;
    uint32_t levels = e->levels ? e->levels : 1;
    uint32_t d3 = e->d3 ? e->d3 : 1;
    if (layers > 1 && (((t->flags & 0x50) != 0) || t->target == 10)) { g_tex_skip_fmt++; return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0); }  // linear arrays: not handled
    uint64_t row = (uint64_t)wb * bpb;
    uint64_t layer_bytes = row * hb;
    if (layer_bytes * layers * d3 > (256ull << 20)) {
        g_tex_skip_size++;  // b150 probe
        if (g_texskip_log < 32) { g_texskip_log++; LOG("[mln] texskip-big fmt=0x%x %dx%u bpb=%u layers=%u levels=%u flags=%x target=%u bytes=%llu\n", t->format, w, h, bpb, layers, levels, t->flags, t->target, (unsigned long long)(layer_bytes * layers)); }
        return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0);
    }
    VkCommandBuffer cb = vk_cmd();
    // b148: flag 0x40 too - BOTW's terrain height tiles (256x256 R16, rows packed at their width; the stride field does
    // not fit their storage), as the legacy uploader treats them (upstream textures.c: linear = flags & 0x50).
    int linear = ((t->flags & 0x50) != 0) || t->target == 10;
    VDBG("tex upload fmt=0x%x %ux%u bpb=%u layers=%u levels=%u linear=%d stride=%u\n", t->format, w, h, bpb, layers, levels,
         linear, t->stride);
    if (linear && !e->is3d) {  // CPU-written rows (flag 0x10, target 10): level 0 only, as before
        VkSpan st = vk_transient(layer_bytes * layers, 256);
        if (!st.buf || !st.ptr) { g_tex_upload_fail++; return mln_upl_result(e, reload, MLN_UPL_TEMPORARY, 0, 0); }
        uint8_t *dst = (uint8_t *)st.ptr;
        uint32_t pitch = ((t->flags & 0x10) && t->stride) ? t->stride : (uint32_t)row;
        if (pitch < row) pitch = (uint32_t)row;
        uint32_t up_pitch = pitch;
        const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
        // b223 (review3): check the readable guest length BEFORE copying.  Row-pitched span = (hb-1)*pitch + row; when
        // the storage is shorter, copy only the rows wholly inside storage_size into a zeroed staging buffer and track
        // exactly that readable span - never read past the end and shrink the tracking range after the fact.
        uint64_t span = layers == 1 ? mln_linear_track_bytes(row, pitch, hb) : (uint64_t)layer_bytes * layers;
        uint64_t readable = span;
        if (t->storage_size && readable > t->storage_size) readable = t->storage_size;
        uint64_t dst_bytes = (uint64_t)layer_bytes * layers;
        if (pitch == row) {
            uint64_t n = readable < dst_bytes ? readable : dst_bytes;
            if (n < dst_bytes) memset(dst, 0, (size_t)dst_bytes);
            if (n) memcpy(dst, src, (size_t)n);
        } else {
            memset(dst, 0, (size_t)dst_bytes);
            for (uint32_t y = 0; y < hb; y++) {
                uint64_t ro = (uint64_t)y * pitch;
                if (ro >= readable || ro + row > readable) break;
                memcpy(dst + (uint64_t)y * row, src + ro, (size_t)row);
            }
        }
        if (!reload) mln_tex_dump_bin(dst, w, h, t->format, layer_bytes, layers);  // b105: LARECOMP_MLN_TEXDUMP
        e->linear_up = 1;
        e->up_row = (uint32_t)row; e->up_pitch = up_pitch; e->up_hb = hb; e->up_layers = layers;
        e->up_stride = 0;
        e->upload_bytes = dst_bytes * d3;
        e->track_bytes = readable;  // b221 span, b223: already bounded by storage_size before the copy
        e->data_hash = mln_fnv(1469598103934665603ull, dst, (size_t)e->upload_bytes);
        {   // page-tracking baseline for the dynamic refresh (b96)
            uint32_t now = 0;
            e->wgen = vk_pages_changed(t->storage_addr, mln_track_len(e), 0xFFFFFFFFu, &now) >= 0 ? now : 0;
        }
        if (reload) vk_full_barrier(cb); else vk_image_init_layout(cb, e->img, VK_IMAGE_ASPECT_COLOR_BIT);  // b208: UNDEFINED -> GENERAL
        e->layout_ok = 1;  // b221 (review2-3)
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
        { int tw; if (mln_twatch_hit(t->storage_addr, &tw)) LOG("[mln] twatch up%d lin=1 %ux%u fmt=%x flags=%x bytes=%llu hash=%016llx wgen=%u reload=%d\n", tw, w, h, t->format, t->flags, (unsigned long long)e->upload_bytes, (unsigned long long)e->data_hash, e->wgen, reload); }
        // b222: the linear path copies level 0 only; with levels > 1 the tail levels stay undefined -> partial.
        return mln_upl_result(e, reload, levels <= 1 ? MLN_UPL_FULL : MLN_UPL_PARTIAL, 1, layers);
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
        return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0);
    }
    uint32_t use_layers = layers;
    if ((uint64_t)use_layers * lsize > t->storage_size) {
        use_layers = (uint32_t)(t->storage_size / lsize);
        if (!use_layers) {
            g_tex_skip_size++;  // b150 probe
            if (g_texskip_log < 32) { g_texskip_log++; LOG("[mln] texskip-layers0 fmt=0x%x %dx%u layers=%u levels=%u flags=%x target=%u storage=%llu lsize=%llu\n", t->format, w, h, layers, levels, t->flags, t->target, (unsigned long long)t->storage_size, (unsigned long long)lsize); }
            return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0);
        }
        if (g_texskip_log < 32) { g_texskip_log++; LOG("[mln] texskip-partial fmt=0x%x %dx%u layers=%u use_layers=%u levels=%u flags=%x target=%u storage=%llu lsize=%llu\n", t->format, w, h, layers, use_layers, levels, t->flags, t->target, (unsigned long long)t->storage_size, (unsigned long long)lsize); }
    }
    e->linear_up = 0;
    e->up_row = (uint32_t)row; e->up_pitch = 0; e->up_hb = hb;
    // b199: the dynamic refresh hashes raw guest storage (all mips, use_layers layers of lsize) - store the geometry
    // so the refresh hash matches what is recorded here (before this: hash of the deswizzled transient and a
    // layer-0-only guest hash could never compare equal, so a non-linear refresh would either never happen or
    // re-upload every check).
    e->up_layers = use_layers;
    e->up_stride = (uint32_t)lsize;
    e->upload_bytes = (uint64_t)use_layers * lsize;
    e->track_bytes = e->upload_bytes;  // b221 (review2-2): tiled storage is one contiguous span of use_layers * lsize bytes
    if (reload) vk_full_barrier(cb); else vk_image_init_layout(cb, e->img, VK_IMAGE_ASPECT_COLOR_BIT);  // b208: UNDEFINED -> GENERAL
    e->layout_ok = 1;  // b221 (review2-3)
    uint32_t lv_done = 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        LevelLayout ll = tegra_level(&tl, lv);
        uint64_t lbytes = (uint64_t)ll.wb * bpb * ll.hb;  // one slice (one layer)
        // b153: a 3D level is ll.d slices deep, tegra-tiled in depth blocks (block_depth_log2); deswizzled + copied
        // as one depth range (vkCmdCopyBufferToImage imageExtent.depth).  2D: lvd = 1.
        uint32_t lvd = e->is3d ? (ll.d ? ll.d : 1) : 1;
        if (!ll.wb || !ll.hb || !lbytes || ll.offset >= lsize || lbytes * lvd > lsize - ll.offset) {
            // b222: level 0 does not fit the guest storage -> nothing is copyable (unsupported, not a retryable failure);
            // a later level breaking leaves the earlier ones copied -> partial.
            if (lv == 0) return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0);
            break;
        }
        if (e->bc_bpp && lvd > 1) { if (lv == 0) return mln_upl_result(e, reload, MLN_UPL_UNSUPPORTED, 0, 0); break; }  // (BC 3D: not handled)
        uint32_t dw = ll.wb * 4, dh = ll.hb * 4;
        uint64_t plain_layer = e->bc_bpp ? (uint64_t)dw * dh * e->bc_bpp : lbytes;  // one slice
        VkSpan st = vk_transient(plain_layer * lvd * use_layers, 256);
        if (!st.buf || !st.ptr) { g_tex_upload_fail++; return mln_upl_result(e, reload, MLN_UPL_TEMPORARY, 0, 0); }
        uint8_t *blocks = e->bc_bpp ? (uint8_t *)malloc((size_t)lbytes) : NULL;
        if (e->bc_bpp && !blocks) { g_tex_upload_fail++; return mln_upl_result(e, reload, MLN_UPL_TEMPORARY, 0, 0); }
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
            if (!reload) mln_tex_dump_bin(blocks ? blocks : (const uint8_t *)st.ptr, w, h, t->format, layer_bytes, use_layers * lvd);
            e->data_hash = mln_guest_hash_layers(t, (uint32_t)lsize, use_layers);
            {   // page-tracking baseline for the dynamic refresh (b96)
                uint32_t now = 0;
                e->wgen = vk_pages_changed(t->storage_addr, mln_track_len(e), 0xFFFFFFFFu, &now) >= 0 ? now : 0;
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
    { int tw; if (mln_twatch_hit(t->storage_addr, &tw)) LOG("[mln] twatch up%d lin=0 %ux%u fmt=%x flags=%x bytes=%llu hash=%016llx wgen=%u lv=%u reload=%d\n", tw, w, h, t->format, t->flags, (unsigned long long)e->upload_bytes, (unsigned long long)e->data_hash, e->wgen, lv_done, reload); }
    {
        static uint32_t nmip;
        if (nmip++ < 24)
            LOG("[mln] tex upload fmt=#%x %ux%u levels=%u/%u layers=%u/%u bc=%u\n", t->format, w, h, lv_done, levels,
                use_layers, layers, e->bc_bpp);
    }
    // b222: fewer levels or layers than the image has = partial usability (no retry; the copied part is kept).
    return mln_upl_result(e, reload, (lv_done >= levels && use_layers >= layers) ? MLN_UPL_FULL : MLN_UPL_PARTIAL,
                          lv_done, use_layers);
}

static void vk_tex_upload_now(MlnVkTex *e) { (void)vk_tex_upload_now_ex(e, 0); }

// b222 (review2-2 #1): the upload entry.  upload_pending is always cleared here; the attempt happens only when the
// state machine says so (never tried, or a transient failure with retries left over a not-GPU-written image).
static void vk_tex_upload(MlnVkTex *e) {
    e->upload_pending = 0;
    if (!mln_tex_needs_upload(e)) return;
    if (e->upl_state == MLN_UPL_TEMPORARY) e->upl_retry++;
    e->upload_tried = 1;
    (void)vk_tex_upload_now_ex(e, 0);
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
    static int off = -1, dbg = -1, dumptex = -1, dynall = -1;
    if (off < 0) {
        off = env_flag("LARECOMP_MLN_NODYN"); dbg = env_flag("LARECOMP_MLN_DYNDBG"); dumptex = env_flag("LARECOMP_MLN_DUMPTEX");
        { const char *e = getenv("LARECOMP_MLN_DYNALL"); dynall = !(e && *e && strcmp(e, "0") == 0); }
    }
    if (off) return;
    static uint32_t calls;
    static int dumped;
    calls++;
    int pfo = pf_on();
    if (pfo) { pf_dyn_calls++; pf_dyn_ntex += g_ntex; }
    extern uint64_t renderer_present_count(void);
    extern const char *rt_data_root(void);
    for (uint32_t i = 0; i < g_ntex; i++) {
        MlnVkTex *e = &g_tex[i];
        MlnTexture *t = e->src;
        if (t && t->storage_addr) {  // b214 twatch: the refresh decision for a watched texture (logged when it changes)
            int tw;
            if (mln_twatch_hit((uint64_t)t->storage_addr, &tw)) {
                static uint64_t th[8]; static uint32_t twg[8], tbits[8]; static int tinit[8], tcnt[8];
                uint32_t bits = (e->depth ? 1u : 0u) | (e->upload_tried ? 2u : 0u) | (e->has_content ? 4u : 0u) |
                                (e->upload_bytes ? 8u : 0u) | (e->gpu_owned ? 16u : 0u) | (e->is3d ? 32u : 0u) |
                                (e->linear_up ? 64u : 0u) | (e->wgen ? 128u : 0u) | (dynall ? 256u : 0u) | (off ? 512u : 0u) |
                                ((uint32_t)e->upl_state << 10);  // b222: 0 never / 1 full / 2 partial / 3 temporary / 4 unsupported
                uint32_t wg = e->wgen ? e->wgen : 0;
                if (!tinit[tw] || th[tw] != e->data_hash || twg[tw] != wg || tbits[tw] != bits) {
                    tinit[tw] = 1; th[tw] = e->data_hash; twg[tw] = wg; tbits[tw] = bits;
                    LOG("[mln] twatch rf%d calls=%u bits=%x (depth=%u tried=%u hc=%u upb=%llu go=%u 3d=%u lin=%u wgen=%u dyn=%u) flags=%x fmt=%x %ux%u hash=%016llx\n",
                        tw, calls, bits, e->depth, e->upload_tried, e->has_content, (unsigned long long)e->upload_bytes,
                        e->gpu_owned, e->is3d, e->linear_up, e->wgen, dynall, t->flags, t->format, e->w, e->h,
                        (unsigned long long)e->data_hash);
                }
                tcnt[tw]++;
            }
        }
        if (!t || e->depth || !e->upload_tried || !e->has_content || !e->upload_bytes || !t->storage_addr) continue;
        if (e->upl_state != MLN_UPL_FULL && e->upl_state != MLN_UPL_PARTIAL) continue;  // b222: only usable uploads refresh
        // b199: legacy behaviour (textures.c upload_texture_impl): every CPU-writable texture is re-checked, not only
        // the linear flag 0x50 ones - BOTW rewrites non-linear tiled textures on the CPU too (terrain height tiles
        // use the linear 0x40 path already; other dynamic ones did not refresh before).  A texture MLN rendered
        // into (gpu_owned) is the write-back's output: the guest copy must NOT be uploaded over it.
        if (e->gpu_owned || e->is3d) continue;
        if (!e->linear_up && !dynall) continue;
        if (!e->linear_up && !e->wgen && (calls & 31)) continue;  // untracked non-linear: hash every 32nd lowering
        if (e->linear_up && !(t->flags & 0x50) && !dynall) continue;  // (linear 0x40 height tiles: only when dynall)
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
            uint64_t dqt = pfo ? pf_now() : 0;
            ch = vk_pages_changed(t->storage_addr, mln_track_len(e), e->wgen, &now);
            if (pfo) { pf_dyn_query_ns += pf_now() - dqt; pf_dyn_q++; }
            if (ch == 0) { if (dbg && (calls % 120) == 0) LOG("[mln] dyntex %u fmt=%#x %ux%u wgen=%u ch=0\n", i, t->format, e->w, e->h, e->wgen); continue; }
            if (ch > 0) { e->wgen = now; mode = 1; }
            else e->wgen = 0;
        }
        if (mode == 2 && (calls & 7)) continue;
        uint64_t dht = pfo ? pf_now() : 0;
        if (pfo) pf_dyn_h++;
        uint64_t h = 1469598103934665603ull;
        const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
        if (!e->linear_up) {
            uint32_t ls = e->up_stride ? e->up_stride : 1, nl = e->up_layers ? e->up_layers : 1;
            h = mln_guest_hash_layers(t, ls, nl);
        } else if (e->up_pitch == e->up_row) h = mln_fnv(h, src, (size_t)e->upload_bytes);
        else for (uint32_t y = 0; y < e->up_hb; y++) h = mln_fnv(h, src + (uint64_t)y * e->up_pitch, e->up_row);
        if (pfo && (pf_now() - dht) > 2000000ull) {
            static int dynslow_n;
            if (dynslow_n < 12) {
                dynslow_n++;
                LOG("[mln] dynhash slow#%d i=%u fmt=%#x %ux%u lin=%u upb=%llu pitch=%u row=%u hb=%u layers=%u stride=%u ch=%d dt=%.2fms\n",
                    dynslow_n, i, t->format, e->w, e->h, e->linear_up, (unsigned long long)e->upload_bytes, e->up_pitch,
                    e->up_row, e->up_hb, e->up_layers, e->up_stride, ch, (double)(pf_now() - dht) / 1e6);
            }
        }
        if (h == e->data_hash) {
            if (pfo) pf_dyn_hash_ns += pf_now() - dht;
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
        if (pfo) pf_dyn_hash_ns += pf_now() - dht;
        (void)cb;
    }
}

static void vk_tex_flush_pending(void) {
    if (vk_rendering_active()) return;
    VDBG("tex_flush enter ntex=%u\n", g_ntex);
    for (uint32_t i = 0; i < g_ntex; i++) {
        if (!g_tex[i].upload_pending) continue;
        if (mln_tex_needs_upload(&g_tex[i])) vk_tex_upload(&g_tex[i]);  // b222: retries a TEMPORARY failure too
        else g_tex[i].upload_pending = 0;
    }
    VDBG("tex_flush ok\n");
}
static int vk_tex_any_pending(void) {
    for (uint32_t i = 0; i < g_ntex; i++) if (g_tex[i].upload_pending) return 1;
    return 0;
}

// b215: a texture first bound (sampled) inside a render pass was only uploaded after the pass ended: vk_tex_get defers
// the copy while rendering (upload_pending) and vk_tex_flush_pending only runs outside passes -> the draws that first
// used it sampled an all-zero image.  The height-tile fill chain reads its pooled 256x256 R16 sources that way (the
// first tile-fill pass that binds a pool tile samples zeros; tiles 1/2 are filled last, straight from pool tiles).
// Break the pass, upload the textures the draw needs, re-begin the pass with LOAD (what was drawn so far is kept).
static VkRenderingInfo g_rb_ri;
static VkRenderingAttachmentInfo g_rb_ca[MLN_MAX_COLOR_ATTACH], g_rb_da, g_rb_sa;
static VkFormat g_rb_fmts[MLN_MAX_COLOR_ATTACH], g_rb_dsf, g_rb_ssf;
static uint32_t g_rb_nc;
static int g_rb_has_d, g_rb_has_s, g_rb_valid, g_rb_breaks;
static void mln_wb_queue_scope(VkCommandBuffer cb);  // b222 (review2-2 #1): used on a failed pass-break re-begin
static void mln_wb_scope_reset(void);
// b416: defer closing a render pass across an adjacent END_PASS -> BEGIN_PASS pair that targets the identical
// attachments.  The old path ended the dynamic render pass, issued an ALL_COMMANDS memory barrier and re-began with
// LOAD for every NVN scope (~155/frame): on Maleoon that flushes/loads every attachment tile at every scope boundary.
static int g_scope_close_pending;
static MlnRenderTargets g_open_rt;
static int g_scope_merge_on = -1;
static uint32_t g_frame_scopes, g_prev_frame_scopes;
static uint32_t g_scope_merges, g_scope_merge_tries, g_scope_merge_flushes;
static inline int scope_merge_enabled(void) {
    if (g_scope_merge_on < 0) {
        const char *e = getenv("LARECOMP_MLN_MERGE");
        g_scope_merge_on = (e && *e == '1' && !e[1]) ? 1 : 0;
    }
    return g_scope_merge_on;
}
static int rt_same_open(const MlnRenderTargets *a, const MlnRenderTargets *b) {
    if (!a || !b || a->color_count != b->color_count || a->depth != b->depth ||
        a->depth_has_view != b->depth_has_view) return 0;
    if (a->depth_has_view && memcmp(&a->depth_view, &b->depth_view, sizeof a->depth_view) != 0) return 0;
    for (uint32_t i = 0; i < a->color_count && i < MLN_MAX_COLOR_ATTACH; i++) {
        if (a->color[i] != b->color[i] || a->color_has_view[i] != b->color_has_view[i]) return 0;
        if (a->color_has_view[i] && memcmp(&a->color_view[i], &b->color_view[i], sizeof a->color_view[i]) != 0) return 0;
    }
    return 1;
}
static void vk_scope_close_flush(void);
static int vk_tex_any_pending(void);
extern bool g_gpuprof_frame;  // LARECOMP_GPUPROF_AT=<frame>: timestamp every MLN pass begin/close for the report
extern void vk_gp_note(VkCommandBuffer cb, const char *what);
// b289: active color attachment images of the open pass + per-draw copies for color-feedback sampling.
static VkImage g_rb_aimg[MLN_MAX_COLOR_ATTACH];
static const MlnTexture *g_rb_asrc[MLN_MAX_COLOR_ATTACH];  // b350: source texture of each active color attachment
static int g_rb_aidx[MLN_MAX_COLOR_ATTACH];                 //       its g_tex index (-1 when none)
static uint32_t g_rb_acnt;
#define MLN_FB_MAX 4
static uint32_t g_fb_n;
static VkImage g_fb_src[MLN_FB_MAX];
static VkImageView g_fb_view[MLN_FB_MAX];
static int g_rtfb_on = -1;
static uint32_t g_rtfb_logs, g_rtfb_copies;
// b291: per-pass snapshot cache (LARECOMP_MLN_RTFB_REUSE=0 restores the per-draw refresh of b290)
static int g_rtfb_reuse = -1;
static VkImage g_fb_pass_src[MLN_FB_MAX];
static VkImageView g_fb_pass_view[MLN_FB_MAX];
static uint32_t g_fb_pass_n;
static uint64_t g_rtfb_calls, g_rtfb_hits;
static int vk_pass_rebegin(int counted) {
    for (uint32_t i = 0; i < g_rb_nc && i < MLN_MAX_COLOR_ATTACH; i++) g_rb_ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    if (g_rb_has_d) g_rb_da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    if (g_rb_has_s) g_rb_sa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    g_rb_ri.colorAttachmentCount = g_rb_nc;
    g_rb_ri.pColorAttachments = g_rb_nc ? g_rb_ca : NULL;
    g_rb_ri.pDepthAttachment = g_rb_has_d ? &g_rb_da : NULL;
    g_rb_ri.pStencilAttachment = g_rb_has_s ? &g_rb_sa : NULL;
    g_rb_valid = 0;
    if (!vk_begin_rendering(vk_cmd(), &g_rb_ri, g_rb_fmts, g_rb_dsf != VK_FORMAT_UNDEFINED ? g_rb_dsf : g_rb_ssf,
                            VK_SAMPLE_COUNT_1_BIT)) {
        LOG("[mln] %s: re-begin failed %ux%u nc=%u dsf=%x\n", counted ? "pass-break" : "rtfb",
            g_rb_ri.renderArea.extent.width, g_rb_ri.renderArea.extent.height, g_rb_nc, (unsigned)g_rb_dsf);
        return 0;
    }
    g_rb_valid = 1;
    if (counted) {
        g_rb_breaks++;
        if (g_rb_breaks <= 24 || (g_rb_breaks % 256) == 0)
            LOG("[mln] pass-break#%u %ux%u nc=%u dsf=%x\n", g_rb_breaks, g_rb_ri.renderArea.extent.width,
                g_rb_ri.renderArea.extent.height, g_rb_nc, (unsigned)g_rb_dsf);
    }
    return 1;
}
static void vk_pass_break_for_upload(const MlnLowerState *st) {
    if (!g_rb_valid || !vk_rendering_active()) return;
    VkCommandBuffer cb = vk_cmd();
    vk_end_rendering(cb);
    for (int s = 0; s < 2; s++) {
        uint32_t mask_ = st->tex_valid_mask[s];
        while (mask_) {
            int q = __builtin_ctz(mask_);
            mask_ &= mask_ - 1;
            const MlnLowerTexBind *tb = &st->tex[s][q];
            if (tb->valid && tb->texture) vk_tex_get(tb->texture);  // creates + uploads now (not rendering any more)
        }
    }
    vk_tex_flush_pending();
    if (!vk_pass_rebegin(1)) {
        // b222 (review2-2 #1): the pass was closed for the upload break and cannot be reopened.  The half pass that
        // did render must still be closed out: queue the write-back scope it recorded (the copies see its writes after
        // a full barrier) and reset the scope, so the next begin_render starts clean instead of silently dropping the
        // recorded targets.  vk_rendering_active() is false now, so every draw until then hits the MS_DRAW_NOREND guard.
        vk_full_barrier(cb);
        mln_wb_queue_scope(cb);
        mln_wb_scope_reset();
    }
}
// b289: Maleoon returns 0 when a sampled texture is the color attachment of the currently open render pass (the
// game's G-buffer overlay pass 76d62e68 samples the live c1/c3 it is drawing into).  Before such a draw: close the
// pass, copy every conflicting active color image to a private snapshot image, re-begin the pass with LOAD, and let
// descriptor binding point the sampled view at the snapshot.  The snapshot is refreshed for every conflicting draw
// (draws in between may have written the attachment again).  LARECOMP_MLN_RTFB=0 disables it.
static void vk_rtfb_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                            VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkMemoryBarrier2 mb;
    memset(&mb, 0, sizeof mb);
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    mb.srcStageMask = ss; mb.srcAccessMask = sa; mb.dstStageMask = ds; mb.dstAccessMask = da;
    VkDependencyInfo di;
    memset(&di, 0, sizeof di);
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.memoryBarrierCount = 1; di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cb, &di);
}
static int vk_feedback_prepare(const MlnLowerState *st, uint32_t fk8) {
    g_fb_n = 0;
    if (g_rtfb_on < 0) {
        const char *e = getenv("LARECOMP_MLN_RTFB");
        g_rtfb_on = !(e && *e == '0' && !e[1]);
    }
    if (!g_rtfb_on || !g_rb_valid || !g_rb_acnt || !vk_rendering_active()) return 1;
    int cidx[MLN_FB_MAX];
    const MlnLowerTexBind *cbind[MLN_FB_MAX];
    VkImage cimg[MLN_FB_MAX];
    int n = 0;
    for (int s = 0; s < 2 && n < MLN_FB_MAX; s++) {
        uint32_t mask_ = st->tex_valid_mask[s];
        while (mask_ && n < MLN_FB_MAX) {
            int q = __builtin_ctz(mask_);
            mask_ &= mask_ - 1;
            const MlnLowerTexBind *tb = &st->tex[s][q];
            if (!tb->valid || !tb->texture) continue;
            int fi = -1;
            for (uint32_t a = 0; a < g_rb_acnt && a < MLN_MAX_COLOR_ATTACH; a++)
                if (g_rb_asrc[a] == tb->texture) { fi = g_rb_aidx[a]; break; }
            if (fi < 0 || (uint32_t)fi >= g_ntex) continue;
            MlnVkTex *vt = &g_tex[fi];
            if (!vt->img) continue;
            if (vt->layers != 1 || vt->levels != 1 || vt->is3d) continue;  // b289: plain 2D level-0 target only
            if (tb->has_view && (tb->view.setmask & 3u)) continue;
            int dup = 0;
            for (int k = 0; k < n; k++) if (cimg[k] == vt->img) { dup = 1; break; }
            if (dup) continue;
            cidx[n] = fi; cbind[n] = tb; cimg[n] = vt->img; n++;
        }
    }
    if (!n) return 1;
    g_rtfb_calls++;
    if (g_rtfb_reuse < 0) {
        const char *re = getenv("LARECOMP_MLN_RTFB_REUSE");
        g_rtfb_reuse = !(re && (re[0] == '0' || re[0] == 'd' || re[0] == 'D'));
    }
    if (g_rtfb_reuse) {
        int all = 1;
        for (int k = 0; k < n; k++) {
            int found = 0;
            for (uint32_t j = 0; j < g_fb_pass_n; j++)
                if (g_fb_pass_src[j] == cimg[k]) { found = 1; break; }
            if (!found) { all = 0; break; }
        }
        if (all) {
            uint32_t m = 0;
            for (int k = 0; k < n && m < MLN_FB_MAX; k++)
                for (uint32_t j = 0; j < g_fb_pass_n; j++)
                    if (g_fb_pass_src[j] == cimg[k]) {
                        g_fb_src[m] = cimg[k]; g_fb_view[m] = g_fb_pass_view[j]; m++; break;
                    }
            g_fb_n = m; g_rtfb_hits++;
            return 1;
        }
    }
    VkCommandBuffer cb = vk_cmd();
    vk_end_rendering(cb);
    g_rb_valid = 0;
    // b289: render-pass colour writes -> copy read (narrow barrier instead of ALL_COMMANDS; 15x/frame otherwise)
    vk_rtfb_barrier(cb, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    uint32_t nf = 0;
    for (int k = 0; k < n; k++) {
        MlnVkTex *vt = &g_tex[cidx[k]];
        int fresh = 0;
        if (vt->fb_img && (vt->fb_w != vt->w || vt->fb_h != vt->h || vt->fb_fmt != vt->fmt)) {
            if (vt->fb_view) { vk_view_gen++; mlnCmdCacheInvalidateAll("fb view destroyed"); vkDestroyImageView(g_vk.dev, vt->fb_view, NULL); }
            vt->fb_view = VK_NULL_HANDLE; vt->fb_sig = 0;
            vmaDestroyImage(g_vk.vma, vt->fb_img, vt->fb_alloc);
            vt->fb_img = VK_NULL_HANDLE; vt->fb_alloc = NULL;
        }
        if (!vt->fb_img) {
            VkImageCreateInfo ci;
            memset(&ci, 0, sizeof ci);
            ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = vt->fmt;
            ci.extent.width = vt->w; ci.extent.height = vt->h; ci.extent.depth = 1;
            ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.tiling = VK_IMAGE_TILING_OPTIMAL;
            ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VmaAllocationCreateInfo aci;
            memset(&aci, 0, sizeof aci);
            aci.usage = VMA_MEMORY_USAGE_AUTO;
            if (vmaCreateImage(g_vk.vma, &ci, &aci, &vt->fb_img, &vt->fb_alloc, NULL) != VK_SUCCESS) {
                vt->fb_img = VK_NULL_HANDLE; vt->fb_alloc = NULL;
                LOG("[mln] rtfb: snapshot image create failed %ux%u fmt=%x\n", vt->w, vt->h, (unsigned)vt->fmt);
                continue;
            }
            vt->fb_w = vt->w; vt->fb_h = vt->h; vt->fb_fmt = vt->fmt;
            vt->fb_view = VK_NULL_HANDLE; vt->fb_sig = 0;
            fresh = 1;
            vk_image_init_layout(cb, vt->fb_img, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        uint32_t sig = 0;
        VkComponentMapping sm = mln_bind_swz_map(cbind[k], &sig);
        if (!vt->fb_view || vt->fb_sig != sig) {
            if (vt->fb_view) { vk_view_gen++; mlnCmdCacheInvalidateAll("fb view destroyed"); vkDestroyImageView(g_vk.dev, vt->fb_view, NULL); }
            VkImageViewCreateInfo vci;
            memset(&vci, 0, sizeof vci);
            vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vci.image = vt->fb_img;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = vt->fmt;
            vci.components = sm;
            vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            vci.subresourceRange.levelCount = 1;
            vci.subresourceRange.layerCount = 1;
            vt->fb_view = VK_NULL_HANDLE;
            if (vkCreateImageView(g_vk.dev, &vci, NULL, &vt->fb_view) != VK_SUCCESS) {
                vt->fb_view = VK_NULL_HANDLE;
                vt->fb_sig = 0;
                LOG("[mln] rtfb: snapshot view create failed %ux%u fmt=%x\n", vt->w, vt->h, (unsigned)vt->fmt);
                continue;
            }
            vt->fb_sig = sig;
        }
        VkImageCopy rc;
        memset(&rc, 0, sizeof rc);
        rc.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        rc.srcSubresource.layerCount = 1;
        rc.dstSubresource = rc.srcSubresource;
        rc.extent.width = vt->w; rc.extent.height = vt->h; rc.extent.depth = 1;
        vkCmdCopyImage(cb, vt->img, VK_IMAGE_LAYOUT_GENERAL, vt->fb_img, VK_IMAGE_LAYOUT_GENERAL, 1, &rc);
        g_fb_src[nf] = cimg[k]; g_fb_view[nf] = vt->fb_view; nf++;
        (void)fresh;
    }
    g_fb_n = nf;
    if (!g_fb_n) {  // no snapshot could actually be created: just re-begin the pass
        if (!vk_pass_rebegin(0)) return 0;
        return vk_rendering_active() ? 1 : 0;
    }
    vk_rtfb_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    g_rtfb_copies += g_fb_n;
    if (g_rtfb_reuse) {
        for (uint32_t m = 0; m < g_fb_n; m++) {
            int found = 0;
            for (uint32_t j = 0; j < g_fb_pass_n; j++)
                if (g_fb_pass_src[j] == g_fb_src[m]) { g_fb_pass_view[j] = g_fb_view[m]; found = 1; break; }
            if (!found && g_fb_pass_n < MLN_FB_MAX) {
                g_fb_pass_src[g_fb_pass_n] = g_fb_src[m]; g_fb_pass_view[g_fb_pass_n] = g_fb_view[m];
                g_fb_pass_n++;
            }
        }
    }
    if (g_rtfb_logs < 8) {
        g_rtfb_logs++;
        LOG("[mln] rtfb#%u fk=%08x n=%u", g_rtfb_logs, fk8, g_fb_n);
        for (uint32_t k = 0; k < g_fb_n; k++) {
            MlnVkTex *vt = &g_tex[cidx[k]];
            LOG(" img%u=%llx %ux%u fmt=%x", k, (unsigned long long)(uintptr_t)vt->img, vt->w, vt->h, (unsigned)vt->fmt);
        }
        LOG("\n");
    }
    if (!vk_pass_rebegin(0)) { g_fb_n = 0; return 0; }
    if (!vk_rendering_active()) { g_fb_n = 0; return 0; }
    return 1;
}

// b208: legacy parity probe+fix - exec.c:4356 calls vk_tex_upload_for_load() on every colour target of a pass whose loadOp
// is LOAD; upload_texture_impl(t, b, for_rt_load=true) hashes the guest bytes and, when the CPU has written the storage of
// a write-back target since the GPU's copy (OS page write tracking vk_pages_changed + hash), re-uploads that copy into
// the image in program order before the pass draws (upstream textures.c #296: height / water clipmap tiles the CPU edits
// and the GPU draws into).  MLN never did: gpu_owned targets are skipped by vk_tex_refresh_dyn and a LOAD pass keeps the
// old image.  Here every gpu_owned LOAD colour target is probed (LOG "[mln] cpuedit#...", page tracking; the write-back
// drain refreshes the baseline after its own memcpy); LARECOMP_MLN_LOADUPLOAD=1 also re-uploads the edited target.
// b209: the hash convention data_hash uses everywhere (upload_now, the write-back drain, this probe): linear targets ->
// the guest rows packed (pitch stripped), else the raw guest storage of up_layers layers of up_stride bytes.
static uint64_t mln_tex_guest_hash(MlnVkTex *vt) {
    MlnTexture *t = vt->src;
    const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
    if (!vt->linear_up) {
        uint32_t ls = vt->up_stride ? vt->up_stride : 1, nl = vt->up_layers ? vt->up_layers : 1;
        return mln_guest_hash_layers(t, ls, nl);
    }
    uint64_t h = 1469598103934665603ull;
    if (vt->up_pitch == vt->up_row) return mln_fnv(h, src, (size_t)vt->upload_bytes);
    for (uint32_t y = 0; y < vt->up_hb; y++) h = mln_fnv(h, src + (uint64_t)y * vt->up_pitch, vt->up_row);
    return h;
}

static uint64_t g_load_checks, g_load_hits, g_load_noise, g_load_na, g_load_reup;
static int g_loadupload = -1, g_loadprobe = -1;

static void mln_load_check(MlnVkTex *e, uint32_t slot) {
    MlnTexture *t = e->src;
    if (!t || !e->has_content || !e->upload_bytes || !t->storage_addr || e->depth || e->is3d || e->probe_na) return;
    if (t->storage_addr < HEAP_BASE) return;
    if (g_loadupload < 0) {
        const char *q = getenv("LARECOMP_MLN_LOADUPLOAD");
        g_loadupload = !!(q && *q && atoi(q) != 0);
        const char *lp = getenv("LARECOMP_MLN_LOADPROBE");
        g_loadprobe = g_loadupload || (lp && *lp && atoi(lp) != 0);  // b280: pure diagnostic probe is opt-in
    }
    if (!g_loadprobe) return;
    uint32_t now = 0;
    if (!e->wgen) {  // (no baseline yet: never uploaded / tracking was not there then) take one, nothing to compare against
        if (vk_pages_changed(t->storage_addr, mln_track_len(e), 0xFFFFFFFFu, &now) < 0) { e->probe_na = 1; g_load_na++; return; }
        e->wgen = now;
        return;
    }
    int ch = vk_pages_changed(t->storage_addr, mln_track_len(e), e->wgen, &now);
    if (ch < 0) { e->probe_na = 1; g_load_na++; return; }
    g_load_checks++;
    e->wgen = now;
    if ((g_load_checks & 0xFFF) == 0)  // (heartbeat: the probe is running; checks tracked targets at LOAD passes)
        LOG("[mln] loadprobe checks=%llu noise=%llu hits=%llu na=%llu reup=%llu upload=%d\n", (unsigned long long)g_load_checks,
            (unsigned long long)g_load_noise, (unsigned long long)g_load_hits, (unsigned long long)g_load_na,
            (unsigned long long)g_load_reup, g_loadupload);
    if (ch == 0) return;
    // b209: page write tracking alone is noisy (4 KB pages shared with the heap's neighbours / UBO copies / our own
    // memcpys): a hit counts only when the bytes differ from the last known image content (data_hash: upload, and since
    // b209 every write-back drain).
    uint64_t h = mln_tex_guest_hash(e);
    if (h == e->data_hash) { g_load_noise++; return; }
    e->cpuedit_hits++;
    g_load_hits++;
    if (e->cpuedit_hits == 1 || (e->cpuedit_hits & 63) == 0)
        LOG("[mln] cpuedit#%llu c%u %ux%u f%#x flags=%#x at %#llx bytes=%llu wb=%u hits=%u hash=%016llx/%016llx reup=%llu\n",
            (unsigned long long)g_load_hits, slot, e->w, e->h, t->format, t->flags, (unsigned long long)t->storage_addr,
            (unsigned long long)e->upload_bytes, (unsigned)e->wb_kind, e->cpuedit_hits, (unsigned long long)h,
            (unsigned long long)e->data_hash, (unsigned long long)g_load_reup);
    if (!g_loadupload) return;
    uint64_t u0 = g_tex_uploads;
    vk_tex_upload_now_ex(e, 1);
    if (g_tex_uploads == u0) return;
    e->upload_tried = 1; e->upload_pending = 0; e->probe_na = 0;
    g_load_reup++;
    if (g_load_reup <= 32)
        LOG("[mln] load-reupload#%llu %ux%u f%#x at %#llx (%llu bytes) hits=%u\n", (unsigned long long)g_load_reup, e->w, e->h,
            t->format, (unsigned long long)t->storage_addr, (unsigned long long)e->upload_bytes, e->cpuedit_hits);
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
// b292: sampler lookup hash (was a linear memcmp over every sampler on every texture binding of every draw; ~2.4ms/frame)
#define SMP_HT_SZ 4096
static int32_t g_smp_ht[SMP_HT_SZ];  // stored index + 1
static uint32_t smp_key_hash(const MlnSampler *k) {
    const uint8_t *b = (const uint8_t *)k;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof(*k); i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}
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

static VkSampler vk_smp_for_inner(const MlnSampler *src) {
    if (!src) return vk_sampler_default();
    MlnSampler key = *src;
    key.finalized = true;
    uint32_t hsi = smp_key_hash(&key) & (SMP_HT_SZ - 1);
    while (g_smp_ht[hsi]) {
        uint32_t ei = (uint32_t)g_smp_ht[hsi] - 1;
        if (ei < g_nsmp && memcmp(&g_smps[ei].k, &key, sizeof key) == 0) return g_smps[ei].s;
        hsi = (hsi + 1) & (SMP_HT_SZ - 1);
    }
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
    g_smps[g_nsmp].k = key; g_smps[g_nsmp].s = s;
    if (g_nsmp < SMP_HT_SZ - 1) g_smp_ht[hsi] = (int32_t)g_nsmp + 1;
    g_nsmp++;
    return s;
}
static VkSampler vk_smp_for(const MlnSampler *src) {
    int pfo = pf_on();
    uint64_t t0 = pfo ? pf_now() : 0;
    VkSampler s = vk_smp_for_inner(src);
    if (pfo) pf_smp_ns += pf_now() - t0;
    return s;
}

// ================================================================ b199: GPU->CPU texture write-back (legacy exec.c wb_*)
// NVN lets the CPU read GPU-rendered targets through their guest-memory storage; MLN's VkImages live only in Vulkan
// memory.  Legacy copied every eligible colour target out at pass end into a host-visible ring (128 x 4 KB small +
// 32 x 1 MB big/linear slots) and swizzled it into guest memory once the GPU submission finished (wb_queue/wb_apply).
// MLN had none: the b198 A/B (NVN with LARECOMP_NO_WRITEBACK=1) reproduced MLN's missing dense grass, wrong water
// colour, exposure and Link's foot height - the game reads these targets back on the CPU (terrain height tiles
// 256x256 R16, flag 0x40, drawn on the GPU and queried by the CPU: upstream textures.c "Link's feet under the ground").
// Env: LARECOMP_NO_WRITEBACK (set at all, even "0") off | LARECOMP_MLN_WB unset/""/"0" on, any other non-empty value off
// (see mln_wb_on below); LARECOMP_MLN_WBLOG=1 targets; LARECOMP_MLN_WB_MAX=<bytes>;
// LARECOMP_MLN_WB_LINEAR=0; LARECOMP_MLN_WB_DROP=1.
#define MLN_WB_SMALL 128
#define MLN_WB_BIG 32
#define MLN_WB_SLOTS (MLN_WB_SMALL + MLN_WB_BIG)
#define MLN_WB_LINEAR_MAX (1024u * 1024u)
typedef struct MlnWbEntry {
    uint64_t seq, addr, pitch, off, order;
    uint32_t wb, hb, bpb, bh, size, tex;
    uint8_t busy;
} MlnWbEntry;
static MlnWbEntry g_wb_ent[MLN_WB_SLOTS];
static int g_wb_next_small, g_wb_next_big;
static uint64_t g_wb_order, g_wb_stat, g_wb_dropped, g_wb_bytes, g_wb_applied;
static uint32_t g_bias_draws;
static VkBuffer g_wb_buf;
static VmaAllocation g_wb_mem;
static uint8_t *g_wb_ptr;
static uint32_t g_wb_scope_idx[MLN_MAX_COLOR_ATTACH];
static uint32_t g_wb_nscope;
static uint32_t g_wb_scope_c0, g_wb_scope_d0;  // b201: clear/draw counters at begin_render (pass activity for a fresh write-back)
static uint64_t g_wb_scope_vs, g_wb_scope_fs;   // b201: first draw's shader keys in this pass
static float g_wb_scope_vp[4];                   // b202: first draw's viewport in this pass (the write's real footprint)
static int32_t g_wb_scope_sc[4];                 // b202: first draw's scissor in this pass
static pthread_mutex_t g_wb_lock = PTHREAD_MUTEX_INITIALIZER;  // (queue on the submit thread vs drain on the game/render thread)
static void mln_wb_drain_locked(uint64_t done);

static int mln_wb_on(void) {
    // Env semantics (verified 2026-12-27 against this code; kept as-is on purpose so old scripts don't flip):
    //   LARECOMP_NO_WRITEBACK set at all, even "0"      -> write-back OFF
    //   else LARECOMP_MLN_WB unset / "" / "0"           -> ON
    //   else LARECOMP_MLN_WB any other non-empty value  -> OFF  (so MLN_WB=0 keeps it ON; use MLN_WB=1 or NO_WRITEBACK=1 to disable)
    // Evaluated once and cached. No script/doc has used LARECOMP_MLN_WB so far; b198 went through LARECOMP_NO_WRITEBACK=1.
    static int on = -1;
    if (on < 0) {
        const char *a = getenv("LARECOMP_NO_WRITEBACK"), *b = getenv("LARECOMP_MLN_WB");
        on = (a == NULL) && !(b && *b && strcmp(b, "0") != 0);
    }
    return on;
}
static uint64_t mln_wb_max(void) {
    static uint64_t m;
    if (!m) { const char *e = getenv("LARECOMP_MLN_WB_MAX"); if (!e) e = getenv("LARECOMP_WRITEBACK_MAX");
              m = (e && *e) ? strtoull(e, NULL, 0) : 4096; if (!m) m = 4096; }
    return m;
}
static uint64_t mln_wb_bigsz(void) { uint64_t m = mln_wb_max(); return m > MLN_WB_LINEAR_MAX ? m : MLN_WB_LINEAR_MAX; }

// Classify a texture once at creation (legacy wb_eligible): colour, single level, single layer, not 3D, non-BC,
// uncompressed 1x1-block format, in the heap; linear targets (flags 0x10/0x40, target 10) up to 1 MB in a big slot,
// block-linear targets up to WB_MAX in a small slot.
static void mln_wb_classify(MlnVkTex *e, MlnTexture *t) {
    e->wb_kind = 0;
    if (!t || !mln_wb_on()) return;
    if (e->depth || e->stencil || e->levels > 1 || e->layers > 1 || e->is3d || e->d3 > 1 || e->bc_bpp) return;
    if (e->w != (uint32_t)t->width || e->h != (uint32_t)t->height) return;
    if (t->storage_addr < HEAP_BASE) return;
    const FormatInfo *fi = nvn_format_info(t->format);
    if (!fi || !fi->bpb || fi->bw != 1 || fi->bh != 1 || fi->bpb == 3 || fi->bpb > 16) return;
    TexLayout tl;
    memset(&tl, 0, sizeof tl);
    tl.width = e->w; tl.height = e->h; tl.depth = 1; tl.layers = 1; tl.levels = 1; tl.fmt = fi;
    tegra_layout_init(&tl);
    if (t->block_height_log2) tl.block_height_log2 = t->block_height_log2;
    LevelLayout ll = tegra_level(&tl, 0);
    if (!ll.wb || !ll.hb) return;
    uint64_t need = (uint64_t)e->w * e->h * fi->bpb, padded = (uint64_t)ll.wb * ll.hb * fi->bpb;
    uint64_t sz = need > padded ? need : padded;
    static int lin = -1;
    if (lin < 0) { const char *q = getenv("LARECOMP_MLN_WB_LINEAR"); lin = !(q && *q && strcmp(q, "0") == 0); }
    int linear = ((t->flags & 0x50) != 0) || t->target == 10;
    if (linear) {
        if (!lin || sz > MLN_WB_LINEAR_MAX) return;
        e->wb_kind = 2;
    } else {
        if (sz > mln_wb_max()) return;
        e->wb_kind = 1;
    }
    e->wb_wb = ll.wb; e->wb_hb = ll.hb; e->wb_bpb = (uint16_t)fi->bpb; e->wb_bh = (uint8_t)ll.block_height_log2;
    static int log_on = -1;
    if (log_on < 0) log_on = env_flag("LARECOMP_MLN_WBLOG");
    static uint64_t cseen[128];
    static int cnseen;
    uint64_t ck = ((uint64_t)e->w << 40) ^ ((uint64_t)e->h << 24) ^ t->format ^ ((uint64_t)e->wb_kind << 60);
    int fresh = 1;
    for (int i = 0; i < cnseen; i++) if (cseen[i] == ck) { fresh = 0; break; }
    if (log_on && fresh && cnseen < 128) {
        cseen[cnseen++] = ck;
        LOG("[mln] wb-eligible %ux%u f%#x flags=%#x target=%u kind=%u wb=%u hb=%u bpb=%u at %#llx\n", e->w, e->h,
            t->format, t->flags, t->target, e->wb_kind, ll.wb, ll.hb, fi->bpb, (unsigned long long)t->storage_addr);
    }
}

static void mln_wb_scope_add_idx(uint32_t idx) {  // (indices: g_tex may realloc during a pass)
    if (!g_tex || idx >= g_ntex || !g_tex[idx].wb_kind) return;
    for (uint32_t i = 0; i < g_wb_nscope; i++) if (g_wb_scope_idx[i] == idx) return;
    if (g_wb_nscope < MLN_MAX_COLOR_ATTACH) g_wb_scope_idx[g_wb_nscope++] = idx;
}
static void mln_wb_scope_reset(void) { g_wb_nscope = 0; }

extern uint64_t g_phc_epoch;
static void mln_wb_drain_locked(uint64_t done) {
    if (!g_wb_ptr) return;
    int ready[MLN_WB_SLOTS], nready = 0;
    for (int i = 0; i < MLN_WB_SLOTS; i++) {
        MlnWbEntry *e = &g_wb_ent[i];
        if (!e->busy || e->seq > done) continue;
        int k = nready++;
        for (; k > 0 && g_wb_ent[ready[k - 1]].order > e->order; k--) ready[k] = ready[k - 1];
        ready[k] = i;
    }
    if (!nready) return;
    for (int r = 0; r < nready; r++) {
        MlnWbEntry *e = &g_wb_ent[ready[r]];
        vmaInvalidateAllocation(g_vk.vma, g_wb_mem, (VkDeviceSize)e->off, e->size);
        uint8_t *dst = (uint8_t *)(uintptr_t)e->addr;
        if (e->pitch) {
            for (uint32_t y = 0; y < e->hb; y++)
                memcpy(dst + (uint64_t)y * e->pitch, g_wb_ptr + (size_t)e->off + (size_t)y * e->wb * e->bpb,
                       (size_t)e->wb * e->bpb);
        } else {
            tegra_swizzle(g_wb_ptr + (size_t)e->off, dst, e->wb, e->hb, 1, e->bpb, e->bh, 0);
        }
        uint64_t span = e->pitch ? (uint64_t)(e->hb ? e->hb - 1 : 0) * e->pitch + (uint64_t)e->wb * e->bpb
                                 : (uint64_t)e->wb * e->hb * e->bpb;
        uint32_t s32 = span > 0x7fffffffu ? 0x7fffffffu : (uint32_t)span;
        span_invalidate(e->addr, s32);  // guest snapshots: the CPU now sees the GPU's texels
        // b210 (LARECOMP_MLN_WBDIG=1): digest of the landed bytes, to compare write-back CONTENT with NVN legacy's
        // write-backs of the same guest target (same FNV-1a 64, same byte order: row-pitched targets -> the hb rows of
        // wb*bpb bytes as memcpy'd above; else the contiguous wb*hb*bpb block now in guest memory).  Logs the first 3
        // drains per address, every 256th, and whenever the all-zero state changes.
        {
            static int dig_on = -1;
            if (dig_on < 0) dig_on = env_flag("LARECOMP_MLN_WBDIG");
            if (dig_on && (size_t)e->wb * e->hb * e->bpb >= 1024) {
                static uint64_t dg_key[128];
                static uint32_t dg_cnt[128];
                static uint8_t dg_zero[128];
                static int dg_nk;
                int di = -1;
                for (int i = 0; i < dg_nk; i++) if (dg_key[i] == e->addr) { di = i; break; }
                if (di < 0 && dg_nk < 128) { di = dg_nk++; dg_key[di] = e->addr; dg_cnt[di] = 0; dg_zero[di] = 2; }
                if (di >= 0) {
                    size_t nz = 0, nb = 0;
                    uint64_t h = 1469598103934665603ull;
                    uint32_t fmt = 0;
                    if (e->tex < g_ntex && g_tex[e->tex].src) fmt = (uint32_t)g_tex[e->tex].src->format;
                    if (e->pitch) {
                        for (uint32_t y = 0; y < e->hb; y++) {
                            const uint8_t *row = dst + (uint64_t)y * e->pitch;
                            size_t rn = (size_t)e->wb * e->bpb;
                            for (size_t q = 0; q < rn; q++) { uint8_t c = row[q]; nz += c != 0; h = (h ^ c) * 1099511628211ull; }
                            nb += rn;
                        }
                    } else {
                        nb = (size_t)e->wb * e->hb * e->bpb;
                        for (size_t q = 0; q < nb; q++) { uint8_t c = dst[q]; nz += c != 0; h = (h ^ c) * 1099511628211ull; }
                    }
                    uint8_t zero = nz == 0;
                    dg_cnt[di]++;
                    if (dg_cnt[di] <= 3 || (dg_cnt[di] & 255u) == 0 || zero != dg_zero[di]) {
                        dg_zero[di] = zero;
                        LOG("[mln] wbdig#%u %ux%u bpb=%u f%#x at %#llx nz=%zu/%zu fnv=%016llx seq=%llu\n", dg_cnt[di], e->wb,
                            e->hb, (unsigned)e->bpb, fmt, (unsigned long long)e->addr, nz, nb, (unsigned long long)h,
                            (unsigned long long)e->seq);
                    }
                }
            }
        }
        // b201 (LARECOMP_MLN_WBSTAT=1): what the GPU actually wrote into the tile -- zero/garbage or real data
        {
            static int stat_on = -1;
            if (stat_on < 0) stat_on = env_flag("LARECOMP_MLN_WBSTAT");
            if (stat_on) {
                static uint64_t keys[256];
                static uint8_t cnt[256];
                static int nk;
                uint64_t k = (uint64_t)e->addr ^ ((uint64_t)e->wb << 40) ^ ((uint64_t)e->hb << 24) ^ ((uint64_t)e->bpb << 60);
                int i, seen = -1;
                for (i = 0; i < nk; i++) if (keys[i] == k) { seen = i; break; }
                if (seen >= 0 && cnt[seen] >= 3) seen = -2;
                if (seen == -1 && nk < 256) { keys[nk] = k; cnt[nk] = 0; seen = nk++; }
                if (seen >= 0) {
                    cnt[seen]++;
                    const uint32_t *w32 = (const uint32_t *)(g_wb_ptr + (size_t)e->off);
                    size_t nb = (size_t)e->wb * e->hb * e->bpb, nz = 0;
                    const uint8_t *bs = g_wb_ptr + (size_t)e->off;
                    for (size_t q = 0; q < nb; q++) nz += bs[q] != 0;
                    LOG("[mln] wbdata %ux%u f%#x at %#llx nz=%zu/%zu first8=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x seq=%llu\n",
                        e->wb, e->hb, (unsigned)e->bpb, (unsigned long long)e->addr, nz, nb, w32[0], w32[1], w32[2],
                        w32[3], w32[4], w32[5], w32[6], w32[7], (unsigned long long)e->seq);
                }
            }
        }
        // b208/b209: the write-back memcpy above just wrote this target's guest pages and the image holds exactly those bytes:
// take them as the CPU-write baseline for the LOAD probe (mln_load_check) - the landed content's hash + these pages'
// write generation (otherwise our own copy looks like a CPU edit of the target).
        if (e->tex < g_ntex) {
            MlnVkTex *vt = &g_tex[e->tex];
            MlnTexture *t = vt->src;
            if (t && !vt->depth && !vt->is3d && vt->upload_tried && vt->upload_bytes && vt->up_row && t->storage_addr) {
                vt->data_hash = mln_tex_guest_hash(vt);
                uint32_t now = 0;
                if (vk_pages_changed(t->storage_addr, mln_track_len(vt), 0xFFFFFFFFu, &now) >= 0) vt->wgen = now;
            }
        }
        // b201 (LARECOMP_MLN_DYNOWN=1): the GPU wrote this target's texels into guest memory; let the CPU-write
        // detector see that copy as the baseline again, so a later CPU rewrite of the same tile is uploaded instead
        // of being skipped forever by gpu_owned (guarded: the hash is taken from the bytes just landed).
        {
            static int dynown = -1;
            if (dynown < 0) dynown = env_flag("LARECOMP_MLN_DYNOWN");
            if (dynown && e->tex < g_ntex) {
                MlnVkTex *vt = &g_tex[e->tex];
                MlnTexture *t = vt->src;
                if (t && !vt->depth && !vt->is3d && vt->upload_tried && vt->upload_bytes && t->storage_addr) {
                    const uint8_t *src = (const uint8_t *)(uintptr_t)t->storage_addr;
                    uint64_t h = 1469598103934665603ull;
                    if (!vt->linear_up) {
                        uint32_t ls = vt->up_stride ? vt->up_stride : 1, nl = vt->up_layers ? vt->up_layers : 1;
                        h = mln_guest_hash_layers(t, ls, nl);
                    } else if (vt->up_pitch == vt->up_row) {
                        h = mln_fnv(h, src, (size_t)vt->upload_bytes);
                    } else {
                        for (uint32_t y = 0; y < vt->up_hb; y++) h = mln_fnv(h, src + (uint64_t)y * vt->up_pitch, vt->up_row);
                    }
                    vt->data_hash = h;
                    uint32_t now = 0;
                    vt->wgen = vk_pages_changed(t->storage_addr, mln_track_len(vt), 0xFFFFFFFFu, &now) >= 0 ? now : 0;
                    vt->gpu_owned = 0;
                    static int nlog;
                    if (nlog++ < 16)
                        LOG("[mln] wb-dynown %ux%u f%#x at %#llx tex=%u linear=%u hash=%016llx\n", e->wb, e->hb,
                            t->format, (unsigned long long)e->addr, (unsigned)e->tex, (unsigned)vt->linear_up,
                            (unsigned long long)h);
                }
            }
        }
        g_wb_bytes += span;
        g_wb_applied++;
        e->busy = 0;
    }
    if (nready) g_phc_epoch++;
}
static void mln_wb_drain(uint64_t done) {
    pthread_mutex_lock(&g_wb_lock);
    mln_wb_drain_locked(done);
    pthread_mutex_unlock(&g_wb_lock);
}

static int mln_wb_ensure(void) {
    if (g_wb_buf) return 1;
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = (VkDeviceSize)mln_wb_max() * MLN_WB_SMALL + (VkDeviceSize)mln_wb_bigsz() * MLN_WB_BIG;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo ai;
    memset(&ai, 0, sizeof ai);
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info;
    memset(&info, 0, sizeof info);
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_wb_buf, &g_wb_mem, &info) != VK_SUCCESS) {
        LOG("[mln] wb: vmaCreateBuffer failed (%llu bytes)\n", (unsigned long long)bi.size);
        g_wb_buf = VK_NULL_HANDLE; g_wb_mem = VK_NULL_HANDLE;
        return 0;
    }
    g_wb_ptr = (uint8_t *)info.pMappedData;
    LOG("[mln] wb: pool %u x %llu + %u x %llu bytes (%llu KB)\n", (unsigned)MLN_WB_SMALL,
        (unsigned long long)mln_wb_max(), (unsigned)MLN_WB_BIG, (unsigned long long)mln_wb_bigsz(),
        (unsigned long long)(bi.size >> 10));
    return g_wb_ptr != NULL;
}

static void mln_wb_queue_one(MlnVkTex *e, VkCommandBuffer cb) {
    if (!e || !e->wb_kind || !e->wb_wb || !e->wb_hb) return;
    if (g_mln_cc_capture && g_mln_cc_cur) {  // b465: cached CB leaves the copy to replay's live main CB
        mln_cc_wb_add((uint32_t)(e - g_tex));
        return;
    }
    MlnTexture *t = e->src;
    if (!t || !t->storage_addr) return;
    pthread_mutex_lock(&g_wb_lock);
    if (!mln_wb_ensure()) { pthread_mutex_unlock(&g_wb_lock); return; }
    uint64_t wbmax = mln_wb_max(), bigsz = mln_wb_bigsz();
    uint64_t need = (uint64_t)e->w * e->h * e->wb_bpb, padded = (uint64_t)e->wb_wb * e->wb_hb * e->wb_bpb;
    int small = (need > padded ? need : padded) <= wbmax;
    int *next = small ? &g_wb_next_small : &g_wb_next_big;
    int base = small ? 0 : MLN_WB_SMALL, count = small ? MLN_WB_SMALL : MLN_WB_BIG;
    MlnWbEntry *ent = &g_wb_ent[base + *next];
    if (ent->busy) {
        mln_wb_drain_locked(vk_completed_seq());
        ent = &g_wb_ent[base + *next];
    }
    if (ent->busy) {
        static int drop = -1;
        if (drop < 0) drop = env_flag("LARECOMP_MLN_WB_DROP");
        g_wb_dropped++;
        static int nlog;
        if (nlog++ < 40 || !(g_wb_dropped & 255))
            LOG("[mln] wb slots full (%llu so far): %s the GPU (submission %llu)\n", (unsigned long long)g_wb_dropped,
                drop ? "dropped, not waiting for" : "waiting for", (unsigned long long)ent->seq);
        if (!drop) {
            extern void renderer_submit(void);
            uint64_t seq = ent->seq;
            if (seq >= vk_pending_seq()) renderer_submit();  // (its copy is in the work being recorded: send it)
            vk_wait_seq(seq);
            mln_wb_drain_locked(vk_completed_seq());
            ent = &g_wb_ent[base + *next];
        }
        if (ent->busy) { pthread_mutex_unlock(&g_wb_lock); return; }
    }
    int slot = *next;
    *next = (*next + 1) % count;
    uint64_t off = small ? (uint64_t)slot * wbmax : (uint64_t)wbmax * MLN_WB_SMALL + (uint64_t)slot * bigsz;
    extern uint64_t nvn_linear_rt_pitch(uint64_t row_bytes);
    uint64_t pitch = (t->flags & 0x10) ? t->stride : (t->flags & 0x40) ? nvn_linear_rt_pitch((uint64_t)e->wb_wb * e->wb_bpb) : 0;
    memset(ent, 0, sizeof *ent);
    ent->seq = vk_pending_seq();
    ent->addr = t->storage_addr;
    ent->pitch = pitch;
    ent->off = off;
    ent->wb = e->wb_wb; ent->hb = e->wb_hb; ent->bpb = e->wb_bpb; ent->bh = e->wb_bh;
    ent->size = small ? (uint32_t)wbmax : (uint32_t)bigsz;
    ent->tex = (uint32_t)(e - g_tex);
    ent->order = ++g_wb_order;
    ent->busy = 1;
    g_wb_stat++;
    {   // LARECOMP_MLN_WBLOG=1 (or =<width>): distinct targets written back
        static int lw = -2;
        if (lw == -2) { const char *q = getenv("LARECOMP_MLN_WBLOG"); lw = (q && *q) ? atoi(q) : -1; }
        static uint64_t seen[256];
        static int nseen;
        uint64_t key = ent->addr ^ ((uint64_t)e->w << 48) ^ ((uint64_t)e->h << 36) ^ ((uint64_t)t->format << 58);
        int fresh = 1;
        for (int i = 0; i < nseen && i < 256; i++) if (seen[i] == key) { fresh = 0; break; }
        if (lw >= 1 && fresh && (lw <= 1 || (int)e->w == lw) && nseen < 256) {
            seen[nseen++] = key;
            // b201: the pass that just wrote it -- how many clears/draws, first draw's shaders (was it actually rendered?)
            LOG("[mln] write-back %ux%u f%#x flags=%#x at %#llx kind=%u pitch=%llu (submission %llu) pass clr=%u draw=%u fk=%08x/%08x vp=%.3g,%.3g,%.3g,%.3g sc=%d,%d,%d,%d\n",
                e->w, e->h, t->format, t->flags, (unsigned long long)ent->addr, e->wb_kind, (unsigned long long)pitch,
                (unsigned long long)ent->seq, g_hook_clear - g_wb_scope_c0, g_hook_draw - g_wb_scope_d0,
                (uint32_t)(g_wb_scope_fs >> 32), (uint32_t)(g_wb_scope_vs >> 32),
                (double)g_wb_scope_vp[0], (double)g_wb_scope_vp[1], (double)g_wb_scope_vp[2], (double)g_wb_scope_vp[3],
                g_wb_scope_sc[0], g_wb_scope_sc[1], g_wb_scope_sc[2], g_wb_scope_sc[3]);
        }
    }
    VkBufferImageCopy c;
    memset(&c, 0, sizeof c);
    c.bufferOffset = (VkDeviceSize)off;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.mipLevel = 0;
    c.imageSubresource.baseArrayLayer = 0;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = e->w; c.imageExtent.height = e->h; c.imageExtent.depth = 1;
    vk_full_barrier(cb);
    vkCmdCopyImageToBuffer(cb, e->img, VK_IMAGE_LAYOUT_GENERAL, g_wb_buf, 1, &c);
    VkMemoryBarrier2 mb;
    memset(&mb, 0, sizeof mb);
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di;
    memset(&di, 0, sizeof di);
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cb, &di);
    pthread_mutex_unlock(&g_wb_lock);
}

// Queue the copies for the colour targets of the pass that just ended (called right after vk_end_rendering +
// vk_full_barrier, so the target's writes are visible to the transfer).
static void mln_wb_queue_scope(VkCommandBuffer cb) {
    for (uint32_t i = 0; i < g_wb_nscope; i++) {
        uint32_t idx = g_wb_scope_idx[i];
        if (idx < g_ntex) mln_wb_queue_one(&g_tex[idx], cb);
    }
    g_wb_nscope = 0;
}
static int wb_scope_has_eligible(void) {
    for (uint32_t i = 0; i < g_wb_nscope; i++) {
        uint32_t idx = g_wb_scope_idx[i];
        if (idx < g_ntex && g_tex[idx].wb_kind && g_tex[idx].wb_wb && g_tex[idx].wb_hb) return 1;
    }
    return 0;
}

// ================================================================ render scopes (GENERAL layout everywhere)
static void vk_begin_render_inner(void *u, const MlnRenderTargets *rt, uint32_t scope_id) {
    (void)u; (void)scope_id;
    int pfo = pf_on();
    g_frame_scopes++;
    if (g_scope_close_pending) {
        if (vk_rendering_active() && rt && scope_merge_enabled() && rt_same_open(&g_open_rt, rt)) {
            // b416: adjacent scope with the same attachment set - keep the dynamic render pass open.
            g_scope_close_pending = 0;
            g_hook_begin++;
            g_scope_merges++;
            draw_state_reset();
            g_fb_pass_n = 0; g_fb_n = 0; mln_wb_scope_reset();
            pdfsel_init(); g_curpass_pdfsel_hit = 0; g_ffs_hit = 0;
            g_wb_scope_c0 = g_hook_clear; g_wb_scope_d0 = g_hook_draw; g_wb_scope_vs = 0; g_wb_scope_fs = 0;
            memset(g_wb_scope_vp, 0, sizeof g_wb_scope_vp); memset(g_wb_scope_sc, 0, sizeof g_wb_scope_sc);
            return;
        }
        vk_scope_close_flush();
    }
    g_fb_pass_n = 0;  // b291: new render scope, snapshot cache starts empty
    g_hook_begin++;
    if (!vk_on() || !have_device() || !rt) { MISS(MS_BR_CTX); return; }
    draw_state_reset();
    if (vk_rendering_active()) {
        uint64_t _ta = pfo ? pf_now() : 0;
        VkCommandBuffer cb0 = vk_cmd();
        vk_end_rendering(cb0);
        g_rb_valid = 0;
        vk_full_barrier(cb0);
        g_guest_bar_pending = 0;  // covered by the pass-end full barrier (before it, an in-pass barrier is expensive)
        mln_wb_queue_scope(cb0);  // b199: pass closed without end_render hook -> still write its targets back
        if (pfo) pf_br_active_ns += pf_now() - _ta;
    } else {
        barrier_flush();
        g_bar_pending = 0;
    }
    mln_wb_scope_reset();
    pdfsel_init();           // b274: pass-content selection for the pass dump
    g_curpass_pdfsel_hit = 0;
    g_ffs_hit = 0;           // b275: FLUSHFS per-pass match
    g_wb_scope_c0 = g_hook_clear; g_wb_scope_d0 = g_hook_draw; g_wb_scope_vs = 0; g_wb_scope_fs = 0;  // b201
    memset(g_wb_scope_vp, 0, sizeof g_wb_scope_vp); memset(g_wb_scope_sc, 0, sizeof g_wb_scope_sc);   // b202
    VDBG("begin_render rt color_count=%u depth=%p\n", rt->color_count, (void *)rt->depth);
    if (pfo) { uint64_t _t = pf_now(); vk_tex_flush_pending(); pf_brflush_ns += pf_now() - _t; }
    else vk_tex_flush_pending();
    VkRenderingAttachmentInfo ca[MLN_MAX_COLOR_ATTACH];
    VkFormat fmts[MLN_MAX_COLOR_ATTACH];
    memset(ca, 0, sizeof ca);
    memset(fmts, 0, sizeof fmts);
    uint32_t nc = rt->color_count < MLN_MAX_COLOR_ATTACH ? rt->color_count : MLN_MAX_COLOR_ATTACH;
    while (nc > 0 && !rt->color[nc - 1]) nc--;
    prt_probe(rt, nc);  // b150 probe
    // b220 (review2-B): the pass renders at the common extent of the views it is given (legacy exec.c pass_w/pass_h =
    // min over the attachments' level extents), not at the base extent of the first attachment's image.
    uint32_t minw = UINT32_MAX, minh = UINT32_MAX;
    // b223 (review3 #1): store index+1 (0 = none) instead of MlnVkTex*: the depth lookup (or a later colour slot)
    // can realloc g_tex inside vk_tex_get, and a pointer saved earlier would then mark layout_ok on the stale table.
    uint32_t att_tex[MLN_MAX_COLOR_ATTACH], dtex = 0;
    memset(att_tex, 0, sizeof att_tex);
    PassdbgAtt pd_col[MLN_MAX_COLOR_ATTACH], pd_dep;  // (pass debugger: the attachments as passdbg lists them)
    memset(pd_col, 0, sizeof pd_col);
    memset(&pd_dep, 0, sizeof pd_dep);
    int pd_has_dep = 0;
    g_ra_addr0 = 0;
    uint32_t att_top = 0;  // b223 (review3 #3): colour slots whose top level/layer is the attachment (gpu_owned after begin)
    if (passdbg_armed()) {
        // b223 (review3): a new armed pass starts from an empty record - no stale slot of an earlier multi-attachment
        // pass (a null colour slot keeps the dump entry NULL) and no stale C0 for a depth-only pass.
        g_pd_natt = 0;
        g_pd_img = VK_NULL_HANDLE; g_pd_fmt = VK_FORMAT_UNDEFINED; g_pd_w = g_pd_h = 0; g_pd_lv = g_pd_ly = 0;
        g_pd_i3_c0 = 0;
        memset(g_pd_imgs, 0, sizeof g_pd_imgs); memset(g_pd_fmts, 0, sizeof g_pd_fmts);
        memset(g_pd_ws, 0, sizeof g_pd_ws); memset(g_pd_hs, 0, sizeof g_pd_hs);
        memset(g_pd_lvs, 0, sizeof g_pd_lvs); memset(g_pd_lys, 0, sizeof g_pd_lys);
        memset(g_pd_i3, 0, sizeof g_pd_i3);
    }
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
        MlnVkTex *t = NULL;
        if (pfo) { uint64_t _t = pf_now(); t = vk_tex_get(mt); pf_brtexget_ns += pf_now() - _t; }
        else t = vk_tex_get(mt);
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
        att_tex[i] = (uint32_t)(t - g_tex) + 1;  // b223: index+1, resolved again below (g_tex may move)
        if (i == 0) g_ra_addr0 = (uint64_t)mt->storage_addr;
        if (i == 0) db10t_begin(mt, t);  // b255/b257: no armed frame needed (dumps to passdump_fixed)
        if (i == 0) awatch_begin(mt, t);  // b262: LARECOMP_MLN_AWATCH alpha histogram after every pass on this target
        { int tw; if (i == 0 && mt->storage_addr && mln_twatch_hit((uint64_t)mt->storage_addr, &tw)) {
            static uint32_t twrt[8];
            if (twrt[tw]++ < 6)
                LOG("[mln] twatch rt%d #%u %ux%u fmt=%x flags=%x target=%u lv=%u lay=%u hc=%u go=%u wgen=%u hash=%016llx\n",
                    tw, twrt[tw], (unsigned)mt->width, (unsigned)mt->height, mt->format, mt->flags, (unsigned)mt->target,
                    (unsigned)mt->levels, (unsigned)mt->layers, t->has_content, t->gpu_owned, t->wgen,
                    (unsigned long long)t->data_hash);
        } }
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
            // b223 (review3): strict - a failed slice view leaves this slot unused (fmts UNDEFINED) instead of silently
            // rendering the parent view (level 0 / layer 0) into this view's extent.
            uint64_t _tsv = pfo ? pf_now() : 0;
            att_view = vk_tex_slice_view_ex(t, vlv, vly, wfmt, 0);
            if (pfo) pf_br_slice_ns += pf_now() - _tsv;
            fmts[i] = att_view ? wfmt : VK_FORMAT_UNDEFINED;
        }
        // b220 (review2-B): the extent of the view drawn through = level elv of the image: max(1, base >> lv).  The
        // slice view clamps an out-of-range level to 0 and an out-of-range layer to 0 (a 3D slice is clamped to its
        // depth by vk_tex_slice_view itself); the passdump listing and the dump copy use the same numbers.
        uint32_t elv = vlv < t->levels ? vlv : 0;
        uint32_t ely = vly;
        if (!t->is3d && ely >= t->layers) ely = 0;
        uint32_t ew = mln_level_extent(t->w, elv), eh = mln_level_extent(t->h, elv);
        // b222 (review2-2 #1): a PARTIAL upload (fewer levels or layers than the image has) must cover the view's level
        // and layer - report the gap instead of silently drawing through undefined texels.
        if (t->upl_state == MLN_UPL_PARTIAL && (elv >= t->upl_levels || (!t->is3d && ely >= t->upl_layers))) {
            g_upl_partial_miss++;
            if (g_upl_partial_log < 16) {
                g_upl_partial_log++;
                LOG("[mln] upl-partial miss: lv=%u/%u ly=%u/%u %ux%u fmt=%#x flags=%#x miss=%llu\n", elv,
                    (unsigned)t->upl_levels, ely, (unsigned)t->upl_layers, t->w, t->h, mt->format, mt->flags,
                    (unsigned long long)g_upl_partial_miss);
            }
        }
        if (att_view && fmts[i] != VK_FORMAT_UNDEFINED) {
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
        }
        // b199: top-level colour target -> GPU owns it; write back at pass end if eligible
        if (!vlv && !vly) {
            att_top |= 1u << i;  // b223 (review3 #3): gpu_owned is set only after vk_begin_rendering succeeded
            mln_wb_scope_add_idx((uint32_t)(t - g_tex));
        }
        if (i == 0 && g_rtv_probe < 600 && t->w >= 1900 && rt->color_has_view[0] && rt->color_view[0].setmask) {
            g_rtv_probe++;
            const MlnTextureView *cv = &rt->color_view[0];
            LOG("[mln] rtprobe %ux%u hv0=%u sm0=%x vfmt0=%x texfmt0=%x att=%d\n", t->w, t->h, rt->color_has_view[0],
                cv->setmask, cv->format, mt->format, (int)fmts[i]);
        }
        if (i == 0 && g_db10t_cur.valid) {
            g_db10t_cur.hv = rt->color_has_view[0];
            g_db10t_cur.sm = rt->color_has_view[0] ? rt->color_view[0].setmask : 0;
            g_db10t_cur.vfmt = rt->color_has_view[0] ? rt->color_view[0].format : 0;
            g_db10t_cur.wfmt = (uint32_t)fmts[0];
            g_db10t_cur.lv = elv; g_db10t_cur.ly = ely;
        }
        if (i == 0 && passdbg_armed()) {
            g_pd_img = t->img; g_pd_fmt = fmts[i]; g_pd_w = ew; g_pd_h = eh;
            g_pd_lv = elv; g_pd_ly = ely; g_pd_i3_c0 = t->is3d ? 1 : 0;
        }
        if (passdbg_armed() && i < 8) {
            g_pd_imgs[i] = t->img; g_pd_fmts[i] = fmts[i]; g_pd_ws[i] = ew; g_pd_hs[i] = eh;
            g_pd_lvs[i] = elv; g_pd_lys[i] = ely; g_pd_i3[i] = t->is3d ? 1 : 0;
            if ((int)i + 1 > g_pd_natt) g_pd_natt = (int)i + 1;
        }
        if (passdbg_armed()) {
            pd_col[i].tex = mt;
            pd_col[i].w = ew;
            pd_col[i].h = eh;
            pd_col[i].fmt = att_fmt;
            pd_col[i].vk = (uint32_t)fmts[i];
        }
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = att_view;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        if (t->has_content) {
            if (pfo) { uint64_t _t = pf_now(); mln_load_check(t, i); pf_brload_ns += pf_now() - _t; }
            else mln_load_check(t, i);
        }
        ca[i].loadOp = t->has_content ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        // b223 (review3 #3): has_content is set after the pass really began (see below) - a failed begin writes nothing.
    }
    VkRenderingAttachmentInfo da, sa;
    memset(&da, 0, sizeof da);
    memset(&sa, 0, sizeof sa);
    VkFormat dsf = VK_FORMAT_UNDEFINED, ssf = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    g_ra_depth_asp = 0;
    if (rt->depth) {
        MlnVkTex *t = NULL;
        if (pfo) { uint64_t _t = pf_now(); t = vk_tex_get(rt->depth); pf_brtexget_ns += pf_now() - _t; }
        else t = vk_tex_get(rt->depth);
        if (!t) { MISS(MS_BR_NODEPTH); }
        else {
            dtex = (uint32_t)(t - g_tex) + 1;  // b223: index+1, resolved after every vk_tex_get of this begin
            // (b223 review3 #3: gpu_owned / has_content are set after vk_begin_rendering succeeded, below)
            // b152: a depth view that selects a layer (shadow-map cascades in a 3-array) / level draws into that slice
            uint32_t dlv = 0, dly = 0;
            if (rt->depth_has_view) {
                const MlnTextureView *dv = &rt->depth_view;
                if ((dv->setmask & 2) && dv->layer_min >= 0) dly = (uint32_t)dv->layer_min;
                if ((dv->setmask & 1) && dv->level_min >= 0) dlv = (uint32_t)dv->level_min;
            }
            // b220 (review2-B): effective extent of the depth view's level (same rule as the colour slots above)
            uint32_t dew = mln_level_extent(t->w, dlv < t->levels ? dlv : 0);
            uint32_t deh = mln_level_extent(t->h, dlv < t->levels ? dlv : 0);
            VkRenderingAttachmentInfo a;
            memset(&a, 0, sizeof a);
            a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            // b223 (review3): strict slice view - on failure the depth attachment is dropped (no parent-view fallback)
            a.imageView = (dlv || dly || t->layers > 1 || t->levels > 1 || t->is3d)
                              ? vk_tex_slice_view_ex(t, dlv, dly, t->fmt, 0)
                              : t->view;
            if (!a.imageView) MISS(MS_BR_NODEPTH);
            if (a.imageView) {
                if (dew < minw) minw = dew;
                if (deh < minh) minh = deh;
            }
            if (passdbg_armed()) {
                pd_dep.tex = rt->depth;
                pd_dep.w = dew;
                pd_dep.h = deh;
                pd_dep.fmt = rt->depth->format;
                pd_dep.vk = (uint32_t)t->fmt;
                pd_has_dep = 1;
            }
            a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            a.loadOp = t->has_content ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a.clearValue.depthStencil.depth = 1.0f;
            a.clearValue.depthStencil.stencil = 0;
            VkImageAspectFlags asp = tex_aspect(rt->depth);
            g_ra_depth_asp = asp;
            if (a.imageView && asp) {
            if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; dsf = t->fmt; }
            if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; ssf = t->fmt; }
            }
        }
    }
    uint32_t rw = minw == UINT32_MAX ? 0 : minw, rh = minh == UINT32_MAX ? 0 : minh;  // (b220: common extent)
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
    // b215: remember the pass so a pending texture upload can break it and re-begin with LOAD (vk_pass_break_for_upload)
    memcpy(&g_rb_ri, &ri, sizeof ri);
    g_rb_ri.pColorAttachments = NULL; g_rb_ri.pDepthAttachment = NULL; g_rb_ri.pStencilAttachment = NULL;
    memcpy(g_rb_ca, ca, sizeof ca);
    g_rb_da = da; g_rb_sa = sa;
    memcpy(g_rb_fmts, fmts, sizeof fmts);
    g_rb_nc = nc; g_rb_dsf = dsf; g_rb_ssf = ssf; g_rb_has_d = has_d ? 1 : 0; g_rb_has_s = has_s ? 1 : 0; g_rb_valid = 0;
    // b221 (review2-3): a brand-new image first used as a render attachment must be transitioned UNDEFINED -> GENERAL
    // before the pass (the classic path declares initialLayout GENERAL; depth images never upload, so nothing did it).
    {
        VkCommandBuffer cb0 = vk_cmd();
        // b223 (review3 #1): no vk_tex_get runs below - g_tex is final here, so resolve the saved indices now.
        for (uint32_t i = 0; i < nc && i < MLN_MAX_COLOR_ATTACH; i++) {
            MlnVkTex *t = (att_tex[i] && att_tex[i] <= g_ntex) ? &g_tex[att_tex[i] - 1] : NULL;
            if (t && !t->layout_ok && ca[i].imageView) {
                vk_image_init_layout(cb0, t->img, VK_IMAGE_ASPECT_COLOR_BIT);
                t->layout_ok = 1;
            }
        }
        MlnVkTex *dt = (dtex && dtex <= g_ntex) ? &g_tex[dtex - 1] : NULL;
        if (dt && !dt->layout_ok && (has_d || has_s) && g_ra_depth_asp) {
            vk_image_init_layout(cb0, dt->img, g_ra_depth_asp);
            dt->layout_ok = 1;
        }
    }
    if (g_gpuprof_frame) {
        char lb[96];
        snprintf(lb, sizeof lb, "mln pass #%u c%u %ux%u d%u", (unsigned)g_hook_begin, (unsigned)rt->color_count,
                 rt->color[0] ? (unsigned)rt->color[0]->width : 0u, rt->color[0] ? (unsigned)rt->color[0]->height : 0u,
                 rt->depth ? 1u : 0u);
        vk_gp_note(vk_cmd(), lb);
    }
    {
        int _brok = 0;
        if (pfo) { uint64_t _t = pf_now(); _brok = vk_begin_rendering(vk_cmd(), &ri, fmts, dsf != VK_FORMAT_UNDEFINED ? dsf : ssf, VK_SAMPLE_COUNT_1_BIT); pf_brbeginapi_ns += pf_now() - _t; }
        else _brok = vk_begin_rendering(vk_cmd(), &ri, fmts, dsf != VK_FORMAT_UNDEFINED ? dsf : ssf, VK_SAMPLE_COUNT_1_BIT);
        if (!_brok) {
            MISS(MS_BR_BEGIN);
            return;
        }
    }
    g_rb_valid = 1;
    g_open_rt = *rt;  // b416: identity for merging the next adjacent scope into this pass
    // b289: remember the open pass' color attachment images for color-feedback detection (vk_feedback_prepare)
    g_rb_acnt = nc <= MLN_MAX_COLOR_ATTACH ? nc : MLN_MAX_COLOR_ATTACH;
    for (uint32_t i = 0; i < g_rb_acnt; i++) {
        int ti = (att_tex[i] && att_tex[i] <= g_ntex) ? (int)att_tex[i] - 1 : -1;
        MlnVkTex *t = ti >= 0 ? &g_tex[ti] : NULL;
        g_rb_aimg[i] = (t && ca[i].imageView) ? t->img : VK_NULL_HANDLE;
        g_rb_asrc[i] = (t && ca[i].imageView && t->src) ? t->src : NULL;
        g_rb_aidx[i] = (t && ca[i].imageView) ? ti : -1;
    }
    // b223 (review3 #3): the pass really began - only now record the attachments as written (has_content) / GPU-owned.
    // A failed begin above leaves both flags alone: nothing was written, so a retry still clears an invalid image and a
    // previously valid one still loads.  Layout tracking (layout_ok) is independent: the init transition did happen.
    for (uint32_t i = 0; i < nc && i < MLN_MAX_COLOR_ATTACH; i++) {
        MlnVkTex *t = (att_tex[i] && att_tex[i] <= g_ntex) ? &g_tex[att_tex[i] - 1] : NULL;
        if (!t || !ca[i].imageView || fmts[i] == VK_FORMAT_UNDEFINED) continue;
        t->has_content = 1;
        if (att_top & (1u << i)) t->gpu_owned = 1;
    }
    {
        MlnVkTex *dt = (dtex && dtex <= g_ntex) ? &g_tex[dtex - 1] : NULL;
        if (dt && (has_d || has_s) && g_ra_depth_asp && (da.imageView || sa.imageView)) {
            dt->has_content = 1;
            dt->gpu_owned = 1;
        }
    }
    passdbg_pass_begin((int)nc, pd_col, pd_has_dep ? &pd_dep : NULL);  // (pass debugger: records only when armed; live pass id always)
    g_pd_id = passdbg_cur_id();  // (b94: armed frame only; -1 otherwise)
    VDBG("begin_render ok\n");
}
static void vk_begin_render(void *u, const MlnRenderTargets *rt, uint32_t scope_id) {
    int pfo = pf_on();
    uint64_t t0 = pfo ? pf_now() : 0;
    vk_begin_render_inner(u, rt, scope_id);
    if (pfo) pf_begin_ns += pf_now() - t0;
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
    int pfo = pf_on();
    uint64_t pft = pfo ? pf_now() : 0;
    (void)u;
    g_hook_clear++;
    if (!vk_on() || !have_device()) return;
    if (g_scope_close_pending) vk_scope_close_flush();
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
    barrier_flush();
    g_bar_pending = 0;
    vkCmdClearAttachments(vk_cmd(), 1, &a, 1, &r);
    if (pfo) pf_clear_ns += pf_now() - pft;
}

static void vk_clear_depth_stencil(void *u, uint32_t depth_enable, float depth, uint32_t stencil_value, uint32_t stencil_mask,
                                   int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    int pfo = pf_on();
    uint64_t pft = pfo ? pf_now() : 0;
    (void)u;
    g_hook_clear++;
    if (!vk_on() || !have_device()) return;
    if (g_scope_close_pending) vk_scope_close_flush();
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
    barrier_flush();
    g_bar_pending = 0;
    vkCmdClearAttachments(vk_cmd(), 1, &a, 1, &r);
    if (pfo) pf_clear_ns += pf_now() - pft;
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
    if (vk_rendering_active()) {  // defensive: the scope should be closed
        vk_end_rendering(cb);
        g_rb_valid = 0;
        vk_full_barrier(cb);
        mln_wb_queue_scope(cb);
    }
    mln_wb_scope_reset();
    barrier_flush();
    g_bar_pending = 0;
    vk_tex_flush_pending();
    if (clv >= vt->levels) clv = 0;
    if (cly >= vt->layers) cly = 0;
    int32_t cw = vt->w >> clv, ch = vt->h >> clv;
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    VkRenderingAttachmentInfo ca;
    memset(&ca, 0, sizeof ca);
    ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    ca.imageView = (clv || cly || vt->layers > 1 || vt->levels > 1 || vt->is3d)
                       ? vk_tex_slice_view_ex(vt, clv, cly, vt->fmt, 0)  // b223 (review3): strict - no parent fallback
                       : vt->view;
    if (!ca.imageView) { MISS(MS_CLRTEX); return; }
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
    if (!vt->layout_ok) { vk_image_init_layout(cb, vt->img, VK_IMAGE_ASPECT_COLOR_BIT); vt->layout_ok = 1; }  // b221 (review2-3)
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
    vt->gpu_owned = 1;
    if (!clv && !cly) mln_wb_queue_one(vt, cb);  // b199: clear_texture's storage is read back by the CPU too
    g_clrtex_done++;
}

// b290: nvnCommandBufferCopyBufferToTexture (movie frame upload; legacy exec_copy.c do_copy_buffer_to_texture).
// A guest buffer holds tightly packed linear rows (or copy_row_stride/image_stride when the game set them) and the
// destination texture is the movie's R8 / RG8 (Y / UV plane) image.  Stage the pixels into a transient Vulkan
// buffer and Blit/CopyBufferToImage into the MLN texture image (GENERAL layout), then mark it GPU-owned so the generic
// CPU->GPU upload / dynamic refresh never overwrites the movie frame with stale guest storage.
static uint32_t g_coptex_done, g_coptex_log;
static void vk_copy_buffer_to_texture(void *u, uint64_t src, MlnTexture *t, const MlnTextureView *v, bool has_view,
                                      const int32_t region[6], uint64_t row_stride, uint64_t image_stride) {
    (void)u;
    if (g_mln_cc_capture) CC_FAIL(1);  // movie/texture upload from a guest buffer: not cacheable in this pass
    if (g_scope_close_pending) vk_scope_close_flush();
    if (!vk_on() || !have_device() || !t || !src) { MISS(MS_CPYTEX); return; }
    const FormatInfo *fi = nvn_format_info(t->format);
    MlnVkTex *vt = vk_tex_get(t);
    if (!vt || !fi || !fi->bpb || vf_is_depth(vt->fmt)) { MISS(MS_CPYTEX); return; }
    int32_t rg[6] = {0, 0, 0, 0, 0, 1};
    if (region) memcpy(rg, region, sizeof rg);
    if (rg[3] <= 0) rg[3] = (int32_t)vt->w;
    if (rg[4] <= 0) rg[4] = (int32_t)vt->h;
    if (rg[5] <= 0) rg[5] = 1;
    uint32_t level = 0, layer = 0;
    if (has_view && v) {
        if ((v->setmask & 1) && v->level_min >= 0) level = (uint32_t)v->level_min;
        if ((v->setmask & 2) && v->layer_min >= 0) layer = (uint32_t)v->layer_min;
    }
    if (level >= vt->levels) level = 0;
    if (layer >= vt->layers) layer = 0;
    uint32_t lw = mln_level_extent(vt->w, level), lh = mln_level_extent(vt->h, level);
    if (rg[0] < 0) rg[0] = 0;
    if (rg[1] < 0) rg[1] = 0;
    if (rg[0] + rg[3] > (int32_t)lw) rg[3] = (int32_t)lw - rg[0];
    if (rg[1] + rg[4] > (int32_t)lh) rg[4] = (int32_t)lh - rg[1];
    if (rg[3] <= 0 || rg[4] <= 0) return;
    uint32_t wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw, hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh;
    uint64_t row = row_stride ? row_stride : (uint64_t)wb * fi->bpb;
    uint64_t img = image_stride ? image_stride : row * hb;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    bool array = vt->layers > 1 && !vt->is3d;
    if (array) {
        if (layer + nz > vt->layers) nz = vt->layers > layer ? vt->layers - layer : 1;
        if (rg[2] + (int32_t)nz > (int32_t)vt->layers) { rg[2] = 0; }
        if (layer + (uint32_t)rg[2] + nz > vt->layers) nz = 1;
    } else {
        if (rg[2] + (int32_t)nz > (int32_t)vt->d3) nz = vt->d3 > (uint32_t)rg[2] ? vt->d3 - (uint32_t)rg[2] : 1;
    }
    VkCommandBuffer cb = vk_cmd();
    if (g_coptex_log < 24) {
        g_coptex_log++;
        LOG("[mln] copy_buf2tex: src=%#llx dst=%ux%u fmt=%#x vk=%d lv=%u ly=%u rg=%d,%d,%d %dx%dx%d row=%llu img=%llu layers=%u\n",
            (unsigned long long)src, vt->w, vt->h, (unsigned)t->format, (int)vt->fmt, level, layer,
            rg[0], rg[1], rg[2], rg[3], rg[4], rg[5], (unsigned long long)row, (unsigned long long)img, vt->layers);
    }
    if (vk_rendering_active()) {  // defensive: copy_buffer_to_texture closes scopes in the lowerer
        vk_end_rendering(cb);
        g_rb_valid = 0;
        vk_full_barrier(cb);
    }
    if (!vt->upload_tried) vt->upload_tried = 0;  // (keep upload_tried untouched; gpu_owned/has_content stop the upload)
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    if (!s.buf || !s.ptr) { MISS(MS_CPYTEX); return; }
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, (size_t)out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    if (!vt->layout_ok) { vk_image_init_layout(cb, vt->img, VK_IMAGE_ASPECT_COLOR_BIT); vt->layout_ok = 1; }
    VkBufferImageCopy c;
    memset(&c, 0, sizeof c);
    c.bufferOffset = s.off;
    c.bufferRowLength = wb * fi->bw;
    c.bufferImageHeight = hb * fi->bh;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.mipLevel = level;
    c.imageSubresource.baseArrayLayer = array ? (layer + (uint32_t)rg[2]) : layer;
    c.imageSubresource.layerCount = array ? nz : 1;
    c.imageOffset.x = (uint32_t)rg[0]; c.imageOffset.y = (uint32_t)rg[1];
    c.imageOffset.z = array ? 0u : (uint32_t)rg[2];
    c.imageExtent.width = (uint32_t)rg[3]; c.imageExtent.height = (uint32_t)rg[4]; c.imageExtent.depth = array ? 1u : nz;
    vkCmdCopyBufferToImage(cb, s.buf, vt->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
    vt->has_content = 1;
    vt->gpu_owned = 1;
    vt->upload_pending = 0;
    g_coptex_done++;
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
static uint32_t *g_pipe_ht, g_pipe_ht_cap;  // b284: hash index (was linear scan of g_pipes; ~4.5ms/frame)
static uint32_t pipe_ht_slot(uint64_t h, uint32_t cap) {
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    return (uint32_t)h & (cap - 1);
}
static void pipe_ht_rebuild(uint32_t cap) {
    free(g_pipe_ht);
    g_pipe_ht = NULL; g_pipe_ht_cap = 0;
    g_pipe_ht = (uint32_t *)calloc(cap, sizeof(uint32_t));
    if (!g_pipe_ht) return;
    g_pipe_ht_cap = cap;
    for (uint32_t i = 0; i < g_npipes; i++) {
        uint64_t kh = g_pipes[i].hash ^ ((uint64_t)(uintptr_t)g_pipes[i].program * 0x9E3779B97F4A7C15ull);
        uint32_t s = pipe_ht_slot(kh, cap);
        while (g_pipe_ht[s]) s = (s + 1) & (cap - 1);
        g_pipe_ht[s] = i + 1;
    }
}
static void pipe_ht_put(uint32_t idx) {
    if (!g_pipe_ht_cap) return;
    if ((g_npipes + 1) * 2 > g_pipe_ht_cap) { pipe_ht_rebuild(g_pipe_ht_cap * 2); return; }
    uint64_t kh = g_pipes[idx].hash ^ ((uint64_t)(uintptr_t)g_pipes[idx].program * 0x9E3779B97F4A7C15ull);
    uint32_t s = pipe_ht_slot(kh, g_pipe_ht_cap);
    while (g_pipe_ht[s]) s = (s + 1) & (g_pipe_ht_cap - 1);
    g_pipe_ht[s] = idx + 1;
}

// b297: push descriptor layouts for MLN graphics pipes.  VK_KHR_push_descriptor removes per-draw descriptor pool
// allocation and vkUpdateDescriptorSets; the driver records the binding directly in the command buffer.
static int mln_push_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_PUSH"); v = e && *e && atoi(e) != 0; }
    return v && g_vk.push_desc;
}
static VkDescriptorSetLayout mln_set_layout_push(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages) {
    if (!mln_push_on()) return vk_set_layout(b, n, set, stages);
    VkDescriptorSetLayoutBinding lb[96];
    uint32_t k = 0;
    for (int i = 0; i < n && k < 96; i++)
        if (b[i].set == set) {
            VkShaderStageFlags sf = b[i].type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT ? VK_SHADER_STAGE_FRAGMENT_BIT : stages;
            lb[k++] = (VkDescriptorSetLayoutBinding){b[i].binding, b[i].type, 1, sf, NULL};
        }
    for (uint32_t i = 1; i < k; i++) {
        VkDescriptorSetLayoutBinding t = lb[i];
        uint32_t j = i;
        while (j > 0 && lb[j - 1].binding > t.binding) { lb[j] = lb[j - 1]; j--; }
        lb[j] = t;
    }
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                          .bindingCount = k, .pBindings = lb};
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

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
        if (n) { sets[s] = mln_set_layout_push(bi, n, (uint32_t)s, stages); if (sets[s]) last = s; }
    }
    int nsets = last + 1;
    // b58: gaps must be EMPTY layouts, never VK_NULL_HANDLE.  Pairs with 0 VS binds and 2 FS binds (set 1 only) left
    // pSetLayouts[0] == NULL -> the driver crashed reading address 0 inside vkCreatePipelineLayout.
    for (int s = 0; s < nsets; s++)
        if (!sets[s]) sets[s] = mln_set_layout_push(NULL, 0, (uint32_t)s, stages);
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

static MlnVkPipe *vk_pipe_get_inner(const MlnPipeKey *k, const MlnShaderPair *pr) {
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
        else if (!in_pass) cf[t] = k->color_format[t] ? vk_format(k->color_format[t]) : VK_FORMAT_UNDEFINED;
    }
    VkFormat dformat = in_pass ? g_ra_dsf : (k->has_depth ? vk_format(k->depth_format) : VK_FORMAT_UNDEFINED);
    if (in_pass && (k->color_count != g_ra_ncolor || (k->has_depth != 0) != (g_ra_dsf != VK_FORMAT_UNDEFINED))) {
        static int mismatch_logged;
        if (mismatch_logged++ < 8)
            LOG("[mln] pipe/pass mismatch: key colors=%u depth=%d pass colors=%u fmt=%d (pipeline follows the pass)\n",
                (unsigned)k->color_count, k->has_depth, (unsigned)g_ra_ncolor, (int)g_ra_dsf);
    }
    if (!g_pipe_ht_cap) pipe_ht_rebuild(64);
    if (g_pipe_ht_cap) {
        uint64_t kh = k->hash ^ ((uint64_t)(uintptr_t)k->program * 0x9E3779B97F4A7C15ull);
        uint32_t mask = g_pipe_ht_cap - 1, hs = pipe_ht_slot(kh, g_pipe_ht_cap);
        for (;;) {
            uint32_t ent = g_pipe_ht[hs];
            if (!ent) break;
            uint32_t idx = ent - 1;
            if (g_pipes[idx].hash == k->hash && g_pipes[idx].program == k->program && g_pipes[idx].df == dformat &&
                !memcmp(g_pipes[idx].cf, cf, sizeof cf))
                return &g_pipes[idx];
            hs = (hs + 1) & mask;
        }
    } else {
        for (uint32_t i = 0; i < g_npipes; i++)
            if (g_pipes[i].hash == k->hash && g_pipes[i].program == k->program && g_pipes[i].df == dformat &&
                !memcmp(g_pipes[i].cf, cf, sizeof cf))
                return &g_pipes[i];
    }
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
    if (!layout) { g_pipefail++; e.state = 2; g_npipes++; g_pipes[g_npipes - 1] = e; pipe_ht_put(g_npipes - 1); return &g_pipes[g_npipes - 1]; }
    VkPipelineShaderStageCreateInfo stg[2];
    memset(stg, 0, sizeof stg);
    stg[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stg[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stg[0].module = (VkShaderModule)(uintptr_t)pr->vs_mod; stg[0].pName = "main";
    stg[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stg[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stg[1].module = (VkShaderModule)(uintptr_t)pr->fs_mod; stg[1].pName = "main";
    VkVertexInputBindingDescription vbd[MLN_MAX_VERTEX_STREAMS];
    VkVertexInputAttributeDescription vad[MLN_MAX_VERTEX_ATTRIBS];
    uint32_t nvb = 0, nva = 0;
    // b358: only declare bindings for streams actually referenced by an attribute (matches vb_span_for skipping)
    uint32_t stream_used = 0;
    for (uint32_t i = 0; i < k->attrib_count && i < MLN_MAX_VERTEX_ATTRIBS; i++) {
        uint32_t s = k->attrib_stream[i];
        if (s < MLN_MAX_VERTEX_STREAMS && k->attrib_format[i] && vk_mln_vertex_format(k->attrib_format[i]) != VK_FORMAT_UNDEFINED)
            stream_used |= 1u << s;
    }
    for (uint32_t s = 0; s < k->stream_count && s < MLN_MAX_VERTEX_STREAMS; s++) {
        if (!(stream_used & (1u << s))) continue;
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
    // b199: depth bias is dynamic where EDS2 is available (vkCmdSetDepthBias / vkCmdSetDepthBiasEnable in vk_draw);
    // without EDS2 the pipeline keeps depthBiasEnable on and vkCmdSetDepthBias(0,0,0) is a no-op unless set.
    rs.depthBiasEnable = g_vk.eds2 ? VK_FALSE : VK_TRUE;
    {
        static int nocull = -1, flipw = -1;
        if (nocull < 0) { nocull = env_flag("LARECOMP_MLN_NOCULL"); flipw = env_flag("LARECOMP_MLN_FLIPW"); }
        rs.cullMode = nocull ? VK_CULL_MODE_NONE
                      : k->cull == 1 ? VK_CULL_MODE_FRONT_BIT : k->cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        // legacy: ccw = poly[1] == 1 (front face counter-clockwise); front_ccw = (ccw != flip_y)
        bool ccw = k->front_face == 1;
        bool flip_y = (mlnShimWindowOrigin() == 0);
        rs.frontFace = ((ccw != flip_y) != (flipw != 0)) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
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
        // b249: fix — on A2B10G10R10 targets whose blend is disabled, run blend ON with ONE/ZERO (identical math).
        // The no-blend write path of this format drops alpha (blur snapshot copy 0x3d->0x3d comes out alpha 0 while
        // the same copy to 0x38 keeps it); with blend ON the alpha survives, so the frozen-snapshot backdrop
        // (d4fa32da sampling the 320x180 0x3d snapshot, SRC_ALPHA blend) is no longer fully transparent.
        // Verified on device: LARECOMP_MLN_B10BLEND=1 brings back the blurred save-list background. Default ON;
        // LARECOMP_MLN_B10BLEND=0 disables (old behaviour). (b248 probe default-off, now enabled.)
        if (!cba[t].blendEnable && cf[t] == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
            static int b10b = -1;
            if (b10b < 0) { const char *e = getenv("LARECOMP_MLN_B10BLEND"); b10b = (e && *e && !atoi(e)) ? 0 : 1; }
            if (b10b) {
                static int b10b_log;
                if (b10b_log++ < 6) LOG("[mln] b10blend: forced ONE/ZERO blend on 0x3d target t=%u\n", t);
                cba[t].blendEnable = VK_TRUE;
                cba[t].srcColorBlendFactor = VK_BLEND_FACTOR_ONE; cba[t].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
                cba[t].colorBlendOp = VK_BLEND_OP_ADD;
                cba[t].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; cba[t].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                cba[t].alphaBlendOp = VK_BLEND_OP_ADD;
            }
        }
    }
    VkPipelineColorBlendStateCreateInfo cb;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    // legacy: logic op (NVN 0..15) only when enabled; NVN default 3 = COPY -> off
    cb.logicOpEnable = (k->logic_op != 0 && k->logic_op != 3) ? VK_TRUE : VK_FALSE;
    cb.logicOp = nvn_logic_op(k->logic_op);
    cb.attachmentCount = nc;
    cb.pAttachments = cba;
    VkDynamicState dyn[4];
    uint32_t ndyn = 0;
    dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT;
    dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR;
    dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS;  // b199: NVN polygon offset -> vkCmdSetDepthBias in vk_draw
    if (g_vk.eds2) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE;
    VkPipelineDynamicStateCreateInfo ds;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = ndyn; ds.pDynamicStates = dyn;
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
    pipe_ht_put(g_npipes - 1);
    return &g_pipes[g_npipes - 1];
}
static MlnVkPipe *vk_pipe_get(const MlnPipeKey *k, const MlnShaderPair *pr) {
    int pfo = pf_on();
    uint64_t t0 = pfo ? pf_now() : 0;
    MlnVkPipe *p = vk_pipe_get_inner(k, pr);
    if (pfo) pf_pipe_ns += pf_now() - t0;
    return p;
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

// b292: same-submission descriptor set dedupe.  Descriptor pools are reset on submit (vk_pending_seq advances at
// submit), so entries are valid only within one recording epoch; a hit skips both vkAllocateDescriptorSets and
// vkUpdateDescriptorSets and binds the identical set recorded earlier in this submission.
#define DESC_CACHE_SZ 8192
typedef struct { uint64_t h; VkDescriptorSet ds; } MlnDescCacheEnt;
static MlnDescCacheEnt g_dc[DESC_CACHE_SZ];
static uint64_t g_dc_seq;
static uint32_t g_dc_hits, g_dc_miss;
static uint32_t g_dp_hits, g_dp_allocs;
static uint64_t g_drain_waits, g_drain_skips;
static uint64_t dc_mix(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h; }
static void desc_writes_hash2(const VkWriteDescriptorSet *wr, int nw, VkDescriptorSetLayout layout,
                              uint64_t *out1, uint64_t *out2) {
    uint64_t h1 = 1469598103934665603ull, h2 = 0xcbf29ce484222325ull;
    #define DWH(v) do { uint64_t _v = (uint64_t)(v); h1 = dc_mix(h1, _v); h2 = dc_mix(h2, _v * 0xbf58476d1ce4e5b9ull + 0x94d049bb133111ebull); } while (0)
    DWH((uint64_t)(uintptr_t)layout);
    DWH((uint64_t)nw);
    for (int i = 0; i < nw; i++) {
        DWH(((uint64_t)wr[i].dstBinding << 32) ^ (uint64_t)(uint32_t)wr[i].descriptorType);
        DWH(wr[i].descriptorCount);
        if (wr[i].pBufferInfo) {
            DWH((uint64_t)(uintptr_t)wr[i].pBufferInfo->buffer);
            DWH(wr[i].pBufferInfo->offset);
            DWH(wr[i].pBufferInfo->range);
        } else if (wr[i].pImageInfo) {
            DWH((uint64_t)(uintptr_t)wr[i].pImageInfo->sampler);
            DWH((uint64_t)(uintptr_t)wr[i].pImageInfo->imageView);
            DWH(wr[i].pImageInfo->imageLayout);
        }
    }
    #undef DWH
    *out1 = h1 ? h1 : 1;
    *out2 = h2 ? h2 : 1;
}
static void desc_cache_sync(void) {
    uint64_t sq = vk_pending_seq();
    if (sq != g_dc_seq) { memset(g_dc, 0, sizeof g_dc); g_dc_seq = sq; g_dc_hits = g_dc_miss = 0; }
}
static VkDescriptorSet desc_cache_find(uint64_t h) {
    uint32_t si = (uint32_t)(h ^ (h >> 32)) & (DESC_CACHE_SZ - 1);
    for (int k = 0; k < 32; k++) {
        if (!g_dc[si].h) return VK_NULL_HANDLE;
        if (g_dc[si].h == h) return g_dc[si].ds;
        si = (si + 1) & (DESC_CACHE_SZ - 1);
    }
    return VK_NULL_HANDLE;
}
static void desc_cache_add(uint64_t h, VkDescriptorSet ds) {
    uint32_t si = (uint32_t)(h ^ (h >> 32)) & (DESC_CACHE_SZ - 1);
    for (int k = 0; k < 32; k++) {
        if (!g_dc[si].h) { g_dc[si].h = h; g_dc[si].ds = ds; return; }
        si = (si + 1) & (DESC_CACHE_SZ - 1);
    }
}

// b301: per-submission-slot persistent descriptor sets.  Two pools alternate with the pending submission sequence; a
// stable frame produces the same list of binds, so set #i of the pool is the same draw's set next time that slot comes
// round.  The pool is only touched when the earlier submission using it has completed (otherwise fall back to the
// per-submission pool).  When the descriptor content hash matches, neither vkAllocateDescriptorSets nor
// vkUpdateDescriptorSets is called; when only some spans changed, the existing set is updated (alloc still saved).
#define MLN_DS_POOLS 4
#define MLN_DS_POOL_MAX 4096
#define MLN_DP_BUCKETS 512
typedef struct { VkDescriptorSetLayout layout; uint32_t head, tail, cursor; } MlnDpBucket;
typedef struct { VkDescriptorPool pool; VkDescriptorSet sets[MLN_DS_POOL_MAX]; uint64_t h1[MLN_DS_POOL_MAX], h2[MLN_DS_POOL_MAX];
                 VkDescriptorSetLayout layout[MLN_DS_POOL_MAX]; uint32_t next[MLN_DS_POOL_MAX];
                 MlnDpBucket buckets[MLN_DP_BUCKETS]; uint32_t count; uint64_t last_seq; int init; } MlnDpoolState;
static MlnDpoolState g_dpool[MLN_DS_POOLS];
static uint32_t g_dp_call; static uint32_t g_dp_idx, g_dp_skip, g_dp_upd, g_dp_alloc, g_dp_unavail;
static MlnDpoolState *dpool_get(int slot, uint64_t seq) {
    static int disabled;
    if (disabled) return NULL;
    static int off = -1;
    if (off < 0) { const char *e = getenv("LARECOMP_MLN_DSPOOL"); off = e && *e && atoi(e) == 0; }
    if (off) return NULL;
    MlnDpoolState *p = &g_dpool[slot % MLN_DS_POOLS];
    if (!p->init) {
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2048},
                                        {VK_DESCRIPTOR_TYPE_SAMPLER, 1024}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32768},
                                        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 2048}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048}};
        VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = MLN_DS_POOL_MAX,
                                         .poolSizeCount = 8, .pPoolSizes = sizes};
        VkResult dr = vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &p->pool);
        if (dr != VK_SUCCESS) { LOG("[mln] dpool create failed r=%d (seq=%llu)\n", (int)dr, (unsigned long long)seq); disabled = 1; return NULL; }
        p->init = 1; p->count = 0; p->last_seq = 0;
    }
    if (p->last_seq && p->last_seq != seq && p->last_seq > vk_completed_seq()) { g_dp_unavail++; return NULL; }
    if (p->last_seq != seq) {
        p->last_seq = seq;
        for (int i = 0; i < MLN_DP_BUCKETS; i++) p->buckets[i].cursor = p->buckets[i].head;
    }
    return p;
}

static void vk_desc_bind_inner(VkCommandBuffer cb, const MlnVkPipe *p, const MlnShaderPair *sp, const MlnLowerState *st) {
    int pfo = pf_on();
    uint32_t max_ubo = g_vk.props.limits.maxUniformBufferRange ? g_vk.props.limits.maxUniformBufferRange : 65536;
    uint32_t max_ssbo = g_vk.props.limits.maxStorageBufferRange ? g_vk.props.limits.maxStorageBufferRange : 134217728;
    uint64_t dpseq = vk_pending_seq();
    for (int s = 0; s < 4; s++) {
        if (!p->sets[s]) continue;
        if (!sp->desc_cnt[s]) continue;
        int n = sp->desc_cnt[s];
        const MlnShaderBind *bl = &sp->desc_b[sp->desc_off[s]];
        const uint8_t *fs = &sp->desc_stg[sp->desc_off[s]];
        VDBG("desc set=%d nb=%d layout=%p\n", s, n, (void *)p->sets[s]);
        VkDescriptorSet ds = VK_NULL_HANDLE;
        VkDescriptorBufferInfo binfo[MLN_SHADER_MAX_BINDS * 2];
        VkDescriptorImageInfo iinfo[MLN_SHADER_MAX_BINDS * 2];
        VkWriteDescriptorSet wr[MLN_SHADER_MAX_BINDS * 2];
        int nw = 0;
        // b383: Maleoon's driver only honours the effective offset of a DYNAMIC uniform buffer when bufferInfo.offset
        // is 0 (legacy exec.c does the same: val.b.offset -> dynamic offset, descriptor offset = 0).  b377 wrote the
        // span offset into bufferInfo.offset and passed 0 as the dynamic offset, so every UBO read from offset 0.
        struct { uint32_t bind, off; } dyns[MLN_SHADER_MAX_BINDS];
        int ndyns = 0;
        for (int i = 0; i < n; i++) {
            uint32_t rb = bl[i].binding;  // b286: actual binding (FS translated bindings are +128; see translate.c)
            uint32_t b = rb & 127u;       // semantic NVN binding (cbuf index / texture 32+i)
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
                desc_write_buf(&wr[nw], ds, rb, ty, &binfo[nw], spn.buf, spn.off, range ? range : 16);
                if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC && ndyns < MLN_SHADER_MAX_BINDS) {
                    dyns[ndyns].bind = rb; dyns[ndyns].off = (uint32_t)binfo[nw].offset; ndyns++;
                    binfo[nw].offset = 0;
                }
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
                desc_write_buf(&wr[nw], ds, rb, ty, &binfo[nw], spn.buf, spn.off, range ? range : 16);
                if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC && ndyns < MLN_SHADER_MAX_BINDS) {
                    dyns[ndyns].bind = rb; dyns[ndyns].off = (uint32_t)binfo[nw].offset; ndyns++;
                    binfo[nw].offset = 0;
                }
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
                    wr[nw].dstSet = ds; wr[nw].dstBinding = rb; wr[nw].descriptorCount = 1;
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
                // b289: color-feedback snapshot substitute (vk_feedback_prepare copied the live attachment this pass)
                for (uint32_t f = 0; f < g_fb_n; f++)
                    if (g_fb_src[f] == vt->img) { iinfo[nw].imageView = g_fb_view[f]; break; }
                iinfo[nw].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                memset(&wr[nw], 0, sizeof wr[nw]);
                wr[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wr[nw].dstSet = ds; wr[nw].dstBinding = rb; wr[nw].descriptorCount = 1;
                wr[nw].descriptorType = ty;
                wr[nw].pImageInfo = &iinfo[nw];
                nw++;
            }
        }
        if (!nw) continue;
        if (pfo) {
            static uint64_t sigtab[8192]; static uint64_t sigseq;
            uint64_t sq = vk_pending_seq();
            if (sq != sigseq) { memset(sigtab, 0, sizeof sigtab); sigseq = sq; }
            uint64_t h = pf_sig_hash_writes(wr, nw);
            uint32_t si = (uint32_t)(h ^ (h >> 32)) & 8191;
            int found = 0;
            for (int k = 0; k < 16; k++) {
                if (!sigtab[si]) { sigtab[si] = h; break; }
                if (sigtab[si] == h) { found = 1; break; }
                si = (si + 1) & 8191;
            }
            pf_descsig_total++; if (found) pf_descsig_dup++;
        }
        // b297: push descriptors record directly into the command buffer; no pool allocation / vkUpdateDescriptorSets.
        // (measured slower than pool sets on Maleoon 935: driver validates/copies each push -> opt-in only)
        if (mln_push_on()) {
            for (int wi = 0; wi < nw; wi++) wr[wi].dstSet = VK_NULL_HANDLE;
            uint64_t pfp0 = pfo ? pf_now() : 0;
            vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, (uint32_t)s, (uint32_t)nw, wr);
            if (pfo) pf_desc_bind_ns += pf_now() - pfp0;
            continue;
        }
        // b292: same-submission descriptor set dedupe: identical descriptor contents reuse the set already allocated
        // and updated in this submission (pool lifetime = this submission, so no in-flight hazard across frames).
        desc_cache_sync();
        uint64_t dch = 0, dch2 = 0;
        desc_writes_hash2(wr, nw, p->sets[s], &dch, &dch2);
        VkDescriptorSet cds = desc_cache_find(dch);
        uint32_t ix = g_dp_idx++;
        int pool_skip = 0;
        if (cds) {
            ds = cds;
            g_dc_hits++;
        } else {
            static int dp_on = -1;
            if (dp_on < 0) { const char *e = getenv("LARECOMP_MLN_DP"); dp_on = e && *e && atoi(e) != 0; }
            int from_dp = 0, dp_alloc = 0;
            if (dp_on && vk_ds_persist_available()) {
                // b295: cross-submission descriptor cache (same persistent pools the legacy path uses).  Per-submission
                // transient arenas give a stable frame the same spans every arena cycle, so the descriptor content
                // hashes equal and the set from the previous cycle can be bound as-is.
                VkDescriptorSet pds = vk_ds_persist_lookup(p->sets[s], dch, dch2);
                if (pds) { ds = pds; from_dp = 1; g_dp_hits++; }
                else if (vk_ds_persist_admit(p->sets[s], dch, dch2)) {
                    pds = vk_ds_persist_alloc(p->sets[s]);
                    if (pds) { ds = pds; dp_alloc = 1; g_dp_allocs++; }
                }
            }
            if (!ds) {
                MlnDpoolState *pl = dpool_get((int)g_dp_call, dpseq);
                if (pl) {
                    // per-layout bucket: same draw position within the same shader layout reuses the same set each
                    // time this pool comes round, independent of how many dedupe hits other layouts had
                    uint32_t h = (uint32_t)(((uintptr_t)p->sets[s] >> 4) * 2654435761u) & (MLN_DP_BUCKETS - 1);
                    MlnDpBucket *bk = NULL;
                    for (int probe = 0; probe < MLN_DP_BUCKETS; probe++, h = (h + 1) & (MLN_DP_BUCKETS - 1)) {
                        if (!pl->buckets[h].layout || pl->buckets[h].layout == p->sets[s]) { bk = &pl->buckets[h]; break; }
                    }
                    uint32_t e = UINT32_MAX;
                    if (bk) {
                        if (!bk->layout) bk->layout = p->sets[s];
                        if (bk->cursor != UINT32_MAX) { e = bk->cursor; bk->cursor = pl->next[e]; }
                        else if (pl->count < MLN_DS_POOL_MAX) {
                            VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                              .descriptorPool = pl->pool, .descriptorSetCount = 1,
                                                              .pSetLayouts = &p->sets[s]};
                            VkDescriptorSet ns = VK_NULL_HANDLE;
                            if (vkAllocateDescriptorSets(g_vk.dev, &ai, &ns) == VK_SUCCESS && ns) {
                                e = pl->count++;
                                pl->sets[e] = ns; pl->layout[e] = p->sets[s];
                                pl->h1[e] = pl->h2[e] = 0; pl->next[e] = UINT32_MAX;
                                if (bk->tail == UINT32_MAX) bk->head = e; else pl->next[bk->tail] = e;
                                bk->tail = e; g_dp_alloc++;
                            }
                        }
                    }
                    if (e != UINT32_MAX && pl->sets[e]) {
                        ds = pl->sets[e];
                        if (pl->h1[e] == dch && pl->h2[e] == dch2) { g_dp_skip++; pool_skip = 1; }
                        else { pl->h1[e] = dch; pl->h2[e] = dch2; g_dp_upd++; }
                    }
                }
                if (!ds) {
                    uint64_t pfa0 = pfo ? pf_now() : 0;
                    ds = vk_alloc_set(p->sets[s]);
                    if (pfo) { pf_desc_alloc_ns += pf_now() - pfa0; pf_descalloc++; pf_descsets++; }
                }
            }
            if (!ds) { MISS(MS_DESC_ALLOC); continue; }
            if (!from_dp) {
                if (!pool_skip) {
                    for (int wi = 0; wi < nw; wi++) wr[wi].dstSet = ds;
                    uint64_t pfu0 = pfo ? pf_now() : 0;
                    vkUpdateDescriptorSets(g_vk.dev, nw, wr, 0, NULL);
                    if (pfo) { pf_desc_upd_ns += pf_now() - pfu0; pf_descupd++; pf_descwrites += nw; }
                    if (dp_alloc) vk_ds_persist_store(p->sets[s], dch, dch2, ds);
                    g_dc_miss++;
                }
            }
            desc_cache_add(dch, ds);
        }
        uint32_t offs[1] = {0};
        if (!ndyns && g_dsc.valid && g_dsc.dslayout == p->layout && g_dsc.ds_v[s] && g_dsc.ds[s] == ds) {
            g_dsc_skips[4]++;
        } else {
            uint64_t pfb0 = pfo ? pf_now() : 0;
            // dynamic offsets are ordered by binding number (Vulkan spec); insertion-sort the collected entries.
            uint32_t dynb[MLN_SHADER_MAX_BINDS], zoffs[MLN_SHADER_MAX_BINDS];
            uint32_t dyncnt = 0;
            for (int di = 0; di < ndyns; di++) {
                uint32_t bb = dyns[di].bind, oo = dyns[di].off, q = dyncnt++;
                while (q > 0 && dynb[q - 1] > bb) { dynb[q] = dynb[q - 1]; zoffs[q] = zoffs[q - 1]; q--; }
                dynb[q] = bb; zoffs[q] = oo;
            }
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, (uint32_t)s, 1, &ds, dyncnt,
                                    dyncnt ? zoffs : offs);
            if (pfo) pf_desc_bind_ns += pf_now() - pfb0;
        }
        if (g_dsc.valid) {
            if (g_dsc.dslayout != p->layout) { memset(g_dsc.ds_v, 0, sizeof g_dsc.ds_v); g_dsc.dslayout = p->layout; }
            g_dsc.ds[s] = ds; g_dsc.ds_v[s] = 1;
        }
    }
}
// ================================================================ b308: draw execution-plan cache
// The descriptor recipe of a draw (which cbuffer/texture goes into which binding, which image view and sampler it
// resolves to) is fixed for a given (pipeline, shader pair, bound textures) structure.  The old path rebuilds and
// reallocates it for every draw, every frame.  Here the recipe is compiled once into a plan; the plan owns stable
// host-visible uniform/constant/storage slices and a VkDescriptorSet per in-flight frame slot, so a replay only
// copies the changed bytes into the same slice and re-issues the bind when needed.  No vkAllocateDescriptorSets /
// vkUpdateDescriptorSets / descriptor hashing on a hit once the stable slot has been filled.
#define MLN_PLAN_BUCKETS 16384
#define MLN_PLAN_MAX 8192
#define MLN_PLAN_OCC_BUCKETS 8192
#define MLN_PLAN_VARIANTS 3
#define MLN_PLAN_MAX_DESC 192
#define MLN_PLAN_CHUNK_BYTES (16u << 20)
#define MLN_PLAN_MAX_CHUNKS 16
#define MLN_PLAN_POOL_SETS 4096
#define MLN_PLAN_MAX_POOLS 32
enum {
    PK_NONE = 0, PK_UBO_RSCALE, PK_UBO_ZERO, PK_UBO_CONST, PK_UBO_DRV, PK_UBO_SLOT,
    PK_SSBO_ZERO, PK_SSBO_SLOT, PK_IMG
};
typedef struct MlnPlanDesc {
    uint16_t rb;
    uint16_t aux;          // semantic binding b (cbuffer/ssbo index)
    uint8_t type;          // VkDescriptorType
    uint8_t kind;          // PK_*
    uint8_t stg;           // 0 vs, 1 fs
    uint8_t cbsz_set;      // b325: shader declared a real cbuf size for this slot
    uint32_t off;          // offset in the plan's variant storage block
    uint32_t cap;          // reserved bytes (also fixed range for zero/rscale/driver)
    uint32_t zero_range;   // range when an optional slot is unbound
    uint64_t src;          // PK_UBO_CONST: guest constant-bank address
    uint64_t tail_addr[MLN_PLAN_VARIANTS];
    uint32_t tail_epoch[MLN_PLAN_VARIANTS];  // b342: source change epoch (shared page-tracking query per unique tail)
    uint64_t head_chk[MLN_PLAN_VARIANTS];    // b367: content hash of the big-UBO 8KB head last copied into this variant
    uint64_t sm_addr[MLN_PLAN_VARIANTS];     // b372: small-UBO source address last copied into this variant
    uint64_t sm_hash[MLN_PLAN_VARIANTS];     // b372: content hash (skip the slow WC memcpy when unchanged)
    uint32_t sm_range[MLN_PLAN_VARIANTS];
    uint64_t sm_epoch[MLN_PLAN_VARIANTS];    // b395: page write-token of small source
    uint64_t sm_pend[MLN_PLAN_VARIANTS];
    uint64_t head_epoch[MLN_PLAN_VARIANTS];
    uint64_t head_pend[MLN_PLAN_VARIANTS];
    uint64_t head_addr[MLN_PLAN_VARIANTS];
    // b465: command-cache replay recipe: last guest binding of this dynamic descriptor for the variant
    uint64_t rec_addr[MLN_PLAN_VARIANTS];
    uint32_t rec_range[MLN_PLAN_VARIANTS];
    uint8_t rec_valid[MLN_PLAN_VARIANTS];
    uint32_t uf_off[MLN_PLAN_VARIANTS];     // b443: shared small-UBO pool offset the cached descriptor set points at
    VkImageView view;      // PK_IMG: resolved view
    VkSampler sampler;     // PK_IMG: resolved sampler
} MlnPlanDesc;
typedef struct MlnPlanSet {
    uint32_t off, cnt;
    VkDescriptorSetLayout layout;
    VkDescriptorSet ds[MLN_PLAN_VARIANTS];
    uint8_t built[MLN_PLAN_VARIANTS];
    uint64_t h1[MLN_PLAN_VARIANTS], h2[MLN_PLAN_VARIANTS];
    uint16_t dyn_n;        // b377: dynamic descriptors in this set, ascending binding order
    uint16_t *dyn_idx;     // indexes into pl->desc
} MlnPlanSet;
typedef struct MlnPlanVar {
    VkBuffer buf;
    uint64_t base;
    uint8_t *ptr;
    int ready;
} MlnPlanVar;
typedef struct MlnPlan {
    uint64_t key, skey;
    uint32_t occ;
    uint32_t ndesc, bytes;
    uint8_t has_dyn;
    uint16_t ndyn;               // b352: compact list of descriptors plan_update_data actually processes
    uint16_t *dyn;
    VkPipelineLayout layout;
    VkPipeline pipe;
    uint64_t vs_code, fs_code;
    MlnPlanDesc *desc;
    MlnPlanSet sets[4];
    MlnPlanVar var[MLN_PLAN_VARIANTS];
    uint64_t upd_seq[MLN_PLAN_VARIANTS]; // b374: submission seq whose snapshot was last copied into this variant
    uint8_t uf_dirty[MLN_PLAN_VARIANTS]; // b443: a shared-pool offset changed; rebuild this variant's descriptor sets
} MlnPlan;
typedef struct MlnPlanOcc { uint64_t skey; uint32_t cnt; } MlnPlanOcc;
typedef struct MlnPlanChunk { VkBuffer buf; VmaAllocation alloc; uint8_t *ptr; uint32_t size, used; } MlnPlanChunk;
typedef struct MlnPlanPool { VkDescriptorPool pool; uint32_t allocs; } MlnPlanPool;
static MlnPlan *g_ptab[MLN_PLAN_BUCKETS];
static uint32_t g_plans_n, g_plan_admit_fail, g_plan_fail, g_plan_hits, g_plan_miss;
static uint32_t g_plan_upd, g_plan_skip, g_plan_ds_alloc, g_plan_bytes, g_plan_waits, g_plan_resets, g_plan_allocfail;
static uint64_t g_plan_copy_bytes;
static uint32_t g_plan_bypass_push, g_plan_bypass_fb, g_plan_bypass_gmap, g_plan_bypass_gfast, g_plan_bypass_desc,
                g_plan_bypass_occ, g_plan_bypass_build, g_plan_bypass_setup;
static uint64_t g_plan_kind_bytes[6];
static uint64_t g_ub_hist_b[5], g_ub_hist_n[5];
static uint64_t g_ub_big_last, g_ub_big_same;
static uint64_t g_big_grp_b[2][64];
static uint64_t g_ub_bind_b[2][64], g_ub_bind_c[2][64];
static uint32_t g_ub_bind_n[2][64];
static uint32_t g_big_grp_n[2][64], g_big_max;
static uint64_t g_tail_skip_bytes, g_tail_copy_bytes;
extern uint64_t g_freeze_ops, g_freeze_bytes, g_freeze_calls, g_frozen_adds, g_frozen_resolves;
static int g_plan_need_reset;
static MlnPlanOcc g_pocc[MLN_PLAN_OCC_BUCKETS];
static uint64_t g_plan_pending;
static int g_plan_var;
static MlnPlanChunk g_pchunks[MLN_PLAN_MAX_CHUNKS];
static int g_plan_nchunks;
static uint64_t g_plan_store_bytes;
static VkDescriptorPool g_ppool[MLN_PLAN_MAX_POOLS];
static uint32_t g_ppool_allocs[MLN_PLAN_MAX_POOLS];
static int g_ppool_cur;
static int g_plan_npools;
static VkBuffer g_plan_zero_buf, g_plan_rscale_buf;
static VmaAllocation g_plan_zero_alloc, g_plan_rscale_alloc;
static int g_plan_zero_tried, g_plan_rscale_tried;
static MlnPlanVar g_plan_novar;
static int g_plan_rand_mem = -1;

// b377: shared per-submission UBO snapshot pool (one host-visible buffer per plan variant).  Plan descriptors for
// NVN UBO slots 3..18 are VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: the cached descriptor set points at pool base
// 0 with the plan's fixed range, and each replay passes the dynamic offset of the source's slot (deduped by
// (addr,cap) within the submission) so one copy serves every plan/draw that binds the same guest UBO.
#define MLN_UPOOL_SLOTS 65536
typedef struct { uint64_t addr; uint64_t pend; uint32_t cap, off; } UBusySlot;
static VkBuffer g_upool_buf[MLN_PLAN_VARIANTS];
static VmaAllocation g_upool_alloc[MLN_PLAN_VARIANTS];
static uint8_t *g_upool_ptr[MLN_PLAN_VARIANTS];
static uint8_t *g_upool_shadow;
static uint32_t g_upool_cap, g_upool_used, g_upool_align;
static int g_upool_state;   // 0 untried, 1 ok, -1 failed
static UBusySlot g_uslot[MLN_UPOOL_SLOTS];
static uint32_t g_upool_overflow, g_upool_slots, g_upool_copies, g_upool_bytes;
static uint64_t g_upool_req, g_upool_hits;
static uint32_t g_pf_data, g_pf_alloc, g_pf_bad, g_pf_pool, g_pf_doff;

static int plan_upool_ensure(void) {
    if (g_upool_state) return g_upool_state > 0;
    { const char *ue = getenv("LARECOMP_MLN_UBOPOOL"); if (!ue || !*ue || atoi(ue) == 0) { g_upool_state = 2; return 1; } }
    uint32_t dlim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic;
    if (!dlim) { g_upool_state = 2; LOG("[mln] UBO pool skipped: maxDescriptorSetUniformBuffersDynamic=0\n"); return 1; }
    g_upool_state = -1;
    uint32_t al = g_vk.props.limits.minUniformBufferOffsetAlignment;
    if (al < 256) al = 256;
    if ((al & (al - 1)) != 0) al = 256;
    g_upool_align = al;
    uint32_t mb = 16;
    const char *e = getenv("LARECOMP_MLN_UBOPOOL_MB");
    if (e && *e) { int v = atoi(e); if (v >= 1 && v <= 64) mb = (uint32_t)v; }
    g_upool_cap = mb << 20;
    for (int v = 0; v < MLN_PLAN_VARIANTS; v++) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = g_upool_cap,
                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                               VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_upool_buf[v], &g_upool_alloc[v], &info) != VK_SUCCESS ||
            !info.pMappedData) {
            LOG("[mln] UBO pool coherent create failed, retry default (variant %d)\n", v);
            VmaAllocationCreateInfo ai2 = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                           .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                                    VMA_ALLOCATION_CREATE_MAPPED_BIT};
            if (vmaCreateBuffer(g_vk.vma, &bi, &ai2, &g_upool_buf[v], &g_upool_alloc[v], &info) != VK_SUCCESS ||
                !info.pMappedData) {
                LOG("[mln] UBO pool create failed (variant %d, %u MB)\n", v, mb);
                return 0;
            }
            LOG("[mln] UBO pool variant %d non-coherent fallback\n", v);
        }
        g_upool_ptr[v] = (uint8_t *)info.pMappedData;
    }
    if (!g_upool_shadow) {
        g_upool_shadow = (uint8_t *)malloc(g_upool_cap);
        if (!g_upool_shadow) LOG("[mln] UBO pool shadow alloc failed; dedupe disabled\n");
    }
    g_upool_state = 1;
    LOG("[mln] UBO pool ready: %u MB x %d variants, align %u\n", mb, MLN_PLAN_VARIANTS, g_upool_align);
    return 1;
}
static uint64_t plan_fast_hash64(const void *p, uint32_t n);
static uint32_t plan_tail_src_epoch(uint64_t addr, uint64_t size);
// Address-keyed slots with exact content verification.  The slot's data is mirrored in a normal cached host buffer
// (`shadow`); a caller can reuse a slot only when memcmp(shadow, src) == 0, so in-place rewriting of the guest UBO
// between draws allocates a fresh slot and never serves stale bytes.  memcmp (NEON) is much cheaper than hashing
// every binding's bytes, and repeated bindings of an unchanged UBO are a single cached compare.
static int plan_upool_get(int var, uint64_t addr, uint32_t cap, uint32_t range, uint32_t *out_off) {
    static int nodedup = -1;
    if (nodedup < 0) { const char *e = getenv("LARECOMP_MLN_UPOOL_NODEDUP"); nodedup = e && *e && atoi(e) != 0; }
    g_upool_req++;
    if (nodedup || !g_upool_shadow) addr = 0;
    uint32_t h = (uint32_t)((addr >> 4) * 2654435761u ^ (cap * 2246822519u)) & (MLN_UPOOL_SLOTS - 1);
    UBusySlot *e = NULL;
    if (addr) {
        for (int k = 0; k < 64; k++) {
            UBusySlot *c = &g_uslot[h];
            if (c->pend != g_plan_pending) { e = c; break; }
            if (c->addr == addr && c->cap == cap) {
                if (!range || memcmp(g_upool_shadow + c->off, (const void *)(uintptr_t)addr, range) == 0) {
                    g_upool_hits++; *out_off = c->off; return 1;
                }
                e = c; break;  // content changed in place: new snapshot, old slot stays for earlier draws
            }
            h = (h + 1) & (MLN_UPOOL_SLOTS - 1);
        }
        if (!e) { g_upool_overflow++; return 0; }
    }
    uint32_t al = g_upool_align;
    uint32_t off = (g_upool_used + al - 1) & ~(al - 1);
    if (off + cap > g_upool_cap) { g_upool_overflow++; return 0; }
    if (addr && range) {
        memcpy(g_upool_ptr[var] + off, (const void *)(uintptr_t)addr, range);
        memcpy(g_upool_shadow + off, (const void *)(uintptr_t)addr, range);
        vmaFlushAllocation(g_vk.vma, g_upool_alloc[var], off, range);
    }
    if (e) { e->addr = addr; e->pend = g_plan_pending; e->cap = cap; e->off = off; }
    g_upool_used = off + cap;
    g_upool_slots++; g_upool_copies++; g_upool_bytes += range;
    *out_off = off;
    return 1;
}

// b406: fixed-offset shared UBO snapshot pool.  Small UBO slots (cap <= 2 KB) get one persistent slot per
// (variant, guest addr, cap): every plan binding that source points its ordinary UNIFORM_BUFFER descriptor at the
// same pool block, and the block is re-copied only when its per-submission content hash changes.  Unlike the
// dynamic-descriptor pool (b377), this keeps regular descriptors (no dynamic-offset driver slow path) while removing
// duplicate per-plan copies of the same small UBO (unique data is ~0.65 MB/frame vs several MB duplicated).
typedef struct UfSlot { uint64_t addr, hash, last_pend; uint32_t cap, range, off; uint8_t used; } UfSlot;
#define UF_TAB 65536
#define UF_MAX_CAP 2048u
static int g_uf_on = -1, g_uf_state;
static VkBuffer g_uf_buf[MLN_PLAN_VARIANTS];
static VmaAllocation g_uf_alloc[MLN_PLAN_VARIANTS];
static uint8_t *g_uf_ptr[MLN_PLAN_VARIANTS];
static uint32_t g_uf_bytes, g_uf_used[MLN_PLAN_VARIANTS], g_uf_align;
static UfSlot *g_uf_tab[MLN_PLAN_VARIANTS];
static uint32_t g_uf_copies, g_uf_hits, g_uf_fail;
static uint64_t plan_cached_hash(const void *p, uint32_t n);
static int upool_fix_want(void) {
    if (g_uf_on < 0) {
        const char *e = getenv("LARECOMP_MLN_UBOFIX");
        g_uf_on = (e && *e && atoi(e) != 0) ? 1 : 0;  // opt-in experiment only (b406-b410 corrupted rendering)
    }
    return g_uf_on;
}
static int upool_fix_ensure(void) {
    if (!upool_fix_want()) return 0;
    if (g_uf_state) return g_uf_state > 0;
    g_uf_state = -1;
    uint32_t mb = 32;
    const char *e = getenv("LARECOMP_MLN_UBOFIX_MB");
    if (e && *e) { int v = atoi(e); if (v >= 2 && v <= 128) mb = (uint32_t)v; }
    g_uf_bytes = mb << 20;
    for (int v = 0; v < MLN_PLAN_VARIANTS; v++) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = g_uf_bytes,
                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                               VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VkResult vr = vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_uf_buf[v], &g_uf_alloc[v], &info);
        if (vr != VK_SUCCESS || !info.pMappedData) {
            VkBuffer b2 = VK_NULL_HANDLE; VmaAllocation a2 = NULL; VmaAllocationInfo i2;
            if (b2) {}
            if (vr == VK_SUCCESS) { vmaDestroyBuffer(g_vk.vma, g_uf_buf[v], g_uf_alloc[v]); g_uf_buf[v] = VK_NULL_HANDLE; }
            VmaAllocationCreateInfo ai2 = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                           .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                                    VMA_ALLOCATION_CREATE_MAPPED_BIT};
            vr = vmaCreateBuffer(g_vk.vma, &bi, &ai2, &b2, &a2, &i2);
            if (vr != VK_SUCCESS || !i2.pMappedData) {
                if (vr == VK_SUCCESS) vmaDestroyBuffer(g_vk.vma, b2, a2);
                LOG("[mln] ufix: pool create failed (variant %d)\n", v);
                return 0;
            }
            g_uf_buf[v] = b2; g_uf_alloc[v] = a2; info = i2;
        }
        g_uf_ptr[v] = (uint8_t *)info.pMappedData;
        if (!g_uf_tab[v]) g_uf_tab[v] = (UfSlot *)calloc(UF_TAB, sizeof(UfSlot));
        if (!g_uf_tab[v]) return 0;
    }
    g_uf_state = 1;
    uint32_t al = g_vk.props.limits.minUniformBufferOffsetAlignment;
    if (al < 16) al = 256;
    if (al & (al - 1)) al = (al + 255) & ~255u;
    g_uf_align = al;
    LOG("[mln] ufix pool ready: %u MB x %d variants, small slots <=%u, align=%u\n", mb, MLN_PLAN_VARIANTS, UF_MAX_CAP, al);
    return 1;
}
static int uf_get(int v, uint64_t addr, uint32_t cap, uint32_t range, uint32_t *out_off) {
    if (!g_uf_tab[v] || !addr || !cap || cap > UF_MAX_CAP) { g_uf_fail++; return 0; }
    if (!range) range = cap;
    if (range > cap) range = cap;
    UfSlot *t = g_uf_tab[v];
    uint32_t i = (uint32_t)(((addr >> 4) ^ (addr >> 16) ^ ((uint64_t)cap * 2654435761ull)) & (UF_TAB - 1));
    UfSlot *e = NULL;
    for (int k = 0; k < 32; k++) {
        UfSlot *c = &t[(i + (uint32_t)k) & (UF_TAB - 1)];
        if (!c->used) { e = c; break; }
        if (c->addr == addr && c->cap == cap) { e = c; break; }
    }
    if (!e) { g_uf_fail++; return 0; }
    uint64_t hh = plan_cached_hash((const void *)(uintptr_t)addr, range) ^ ((uint64_t)range << 32);
    uint64_t pend = g_plan_pending;
    if (e->used && e->range == range && e->hash == hh) {
        g_uf_hits++; e->last_pend = pend; *out_off = e->off; return 1;
    }
    // Same submission already consumed the old contents of this slot (mid-submission compute/texture write-back
    // changed the source): do not overwrite it under earlier draws; let this draw use the non-plan snapshot path.
    if (e->used && e->last_pend == pend) { g_uf_fail++; return 0; }
    uint32_t off;
    if (e->used) off = e->off;
    else {
        off = (g_uf_used[v] + g_uf_align - 1u) / g_uf_align * g_uf_align;
        if (off + cap > g_uf_bytes) { g_uf_fail++; return 0; }
        g_uf_used[v] = off + cap;
        e->used = 1; e->addr = addr; e->cap = cap; e->off = off;
    }
    memcpy(g_uf_ptr[v] + off, (const void *)(uintptr_t)addr, range);
    e->range = range; e->hash = hh; e->last_pend = pend;
    g_uf_copies++;
    *out_off = off;
    return 1;
}
static void plan_free(MlnPlan *pl);
static uint64_t plan_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}
static uint32_t plan_fbits(float f) { uint32_t u; memcpy(&u, &f, sizeof u); return u; }
static uint64_t plan_hash_sampler(uint64_t h, const MlnSampler *s) {
    if (!s) return plan_mix(h, 0x534d504eull);
    h = plan_mix(h, 0x534d5053ull);
    h = plan_mix(h, ((uint64_t)s->min_filter << 32) | s->mag_filter);
    h = plan_mix(h, ((uint64_t)s->mipmap_filter << 32) | s->reduction_filter);
    h = plan_mix(h, ((uint64_t)s->wrap_s << 42) | ((uint64_t)s->wrap_t << 21) | s->wrap_r);
    h = plan_mix(h, ((uint64_t)plan_fbits(s->lod_bias) << 32) | plan_fbits(s->lod_min));
    h = plan_mix(h, ((uint64_t)plan_fbits(s->lod_max) << 32) | plan_fbits(s->max_aniso));
    h = plan_mix(h, ((uint64_t)s->border_color[0] << 32) | s->border_color[1]);
    h = plan_mix(h, ((uint64_t)s->border_color[2] << 32) | s->border_color[3]);
    h = plan_mix(h, s->compare);
    return h;
}
static uint32_t plan_ubo_zero_range(uint32_t sz, uint32_t max_ubo) {
    if (sz > (64u << 10)) sz = 64u << 10;
    if (sz > max_ubo) sz = max_ubo;
    if (sz < 16) sz = 16;
    return sz;
}
static uint64_t plan_hash_texbind(uint64_t h, const MlnLowerTexBind *tb) {
    if (!tb) return plan_mix(h, 0x544e554cull);
    h = plan_mix(h, tb->valid ? 0x54455831ull : 0x54455830ull);
    h = plan_mix(h, tb->has_view);
    h = plan_hash_sampler(h, tb->sampler);
    if (tb->has_view) {
        const MlnTextureView *v = &tb->view;
        h = plan_mix(h, v->target); h = plan_mix(h, v->format); h = plan_mix(h, v->ds_mode);
        h = plan_mix(h, (uint64_t)(uint32_t)v->layer_min); h = plan_mix(h, (uint64_t)(uint32_t)v->layer_max);
        h = plan_mix(h, (uint64_t)(uint32_t)v->level_min); h = plan_mix(h, (uint64_t)(uint32_t)v->level_max);
        h = plan_mix(h, v->setmask);
        for (int k = 0; k < 4; k++) h = plan_mix(h, v->swizzle[k]);
    }
    h = plan_mix(h, tb->has_tex_swz);
    if (tb->has_tex_swz) for (int k = 0; k < 4; k++) h = plan_mix(h, tb->tex_swz[k]);
    const MlnTexture *mt = tb->texture;
    if (tb->valid && mt) {
        h = plan_mix(h, 0x4d544558ull);
        h = plan_mix(h, (uintptr_t)mt);
        h = plan_mix(h, ((uint64_t)mt->target << 32) | mt->format);
        h = plan_mix(h, ((uint64_t)(uint32_t)mt->width << 32) | (uint32_t)mt->height);
        h = plan_mix(h, ((uint64_t)(uint32_t)mt->layers << 32) | (uint32_t)mt->levels);
        h = plan_mix(h, ((uint64_t)(uint32_t)mt->depth << 32) | (uint32_t)mt->samples);
        h = plan_mix(h, mt->ds_mode); h = plan_mix(h, mt->storage_addr); h = plan_mix(h, mt->storage_size);
        for (int k = 0; k < 4; k++) h = plan_mix(h, mt->swizzle[k]);
    }
    return h;
}
static uint64_t plan_struct_key(const MlnVkPipe *p, const MlnShaderPair *sp, const MlnLowerState *st) {
    uint64_t h = 1469598103934665603ull;
    #define PH(v) (h = plan_mix(h, (uint64_t)(v)))
    PH(0x504c414e); PH(p->layout); PH(p->pipe);
    for (int s = 0; s < 4; s++) PH(p->sets[s]);
    PH(sp->vs_code); PH(sp->fs_code); PH(sp->flags);
    PH(sp->vs_const_addr); PH(sp->vs_const_size); PH(sp->fs_const_addr); PH(sp->fs_const_size);
    for (int s = 0; s < 4; s++) PH(sp->desc_cnt[s]);
    // b354: color-feedback snapshot views are part of the plan structure (a plan built with a snapshot view must not be
    // reused by a draw without one, or with another snapshot).
    PH(g_fb_n);
    for (uint32_t k = 0; k < g_fb_n; k++) { PH(g_fb_src[k]); PH(g_fb_view[k]); }
    // Only bindings the shader pair actually samples belong to the plan's structure.  Unreferenced bound texture
    // units change all the time (the game leaves stale bindings around) and must not invalidate a plan.
    for (int s = 0; s < 4; s++) {
        if (!p->sets[s] || !sp->desc_cnt[s]) continue;
        int n = sp->desc_cnt[s];
        const MlnShaderBind *bl = &sp->desc_b[sp->desc_off[s]];
        const uint8_t *fs = &sp->desc_stg[sp->desc_off[s]];
        for (int i = 0; i < n; i++) {
            uint32_t rb = bl[i].binding, b = rb & 127u;
            VkDescriptorType ty = (VkDescriptorType)bl[i].type;
            int stg = fs[i], slot = st_slot(stg);
            if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                if (b >= 3 && b < 3 + MLN_LOWER_UNI_SLOTS) {
                    const MlnLowerBufBind *ub = &st->uni[slot][b - 3];
                    PH(0x55424900u | (uint32_t)(s << 8) | (uint32_t)i);
                    PH(ub->valid); PH(ub->size);
                }
                continue;
            }
            if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
                if (b < MLN_LOWER_SSBO_SLOTS) {
                    const MlnLowerBufBind *sb2 = &st->ssbo[slot][b];
                    PH(0x53534200u | (uint32_t)(s << 8) | (uint32_t)i);
                    PH(sb2->valid); PH(sb2->size);
                }
                continue;
            }
            if (ty != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && ty != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
                ty != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER && ty != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) continue;
            uint32_t ti = b >= 32 ? b - 32 : b;
            const MlnShaderTexSrc *tx = (b >= 32 && ti < MLN_SHADER_MAX_TEX) ? &(stg ? sp->fs_tex : sp->vs_tex)[ti] : NULL;
            PH(0x494d4700u | (uint32_t)(s << 8) | (uint32_t)i);
            if (tx && tx->bindless) { PH(0x4249444cull); continue; }
            int tslot = (tx && tx->slot != 0xffff) ? (int)tx->slot : (int)ti;
            const MlnLowerTexBind *tb = (tslot >= 0 && tslot < MLN_LOWER_TEX_SLOTS) ? &st->tex[slot][tslot] : NULL;
            if (tb && !tb->valid) tb = &st->tex[slot ^ 1][tslot];
            h = plan_mix(h, tb && tb->valid ? tb->sig : 0x544e554cull);
        }
    }
    #undef PH
    return h ? h : 1;
}
static uint32_t plan_occ_get(uint64_t skey) {
    uint32_t i = (uint32_t)(skey ^ (skey >> 32) ^ (skey >> 17)) & (MLN_PLAN_OCC_BUCKETS - 1);
    for (int k = 0; k < 64; k++) {
        MlnPlanOcc *e = &g_pocc[i];
        if (!e->skey) { e->skey = skey ? skey : 1; e->cnt = 0; return e->cnt++; }
        if (e->skey == (skey ? skey : 1)) return e->cnt++;
        i = (i + 1) & (MLN_PLAN_OCC_BUCKETS - 1);
    }
    return UINT32_MAX;
}
static void plan_reset_cache(void) {
    mlnCmdCacheInvalidateAll("plan cache reset");
    for (uint32_t i = 0; i < MLN_PLAN_BUCKETS; i++) {
        if (g_ptab[i]) { plan_free(g_ptab[i]); g_ptab[i] = NULL; }
    }
    g_plans_n = 0; g_plan_bytes = 0;
    for (int i = 0; i < g_plan_nchunks; i++) g_pchunks[i].used = 0;
    for (int i = 0; i < g_plan_npools; i++) {
        if (g_ppool[i]) vkResetDescriptorPool(g_vk.dev, g_ppool[i], 0);
        g_ppool_allocs[i] = 0;
    }
    g_ppool_cur = 0;
    g_plan_resets++;
}
#define SM_REARM_HASH 65536
static uint64_t g_sm_rhash[SM_REARM_HASH];
static uint64_t g_sm_rpages[SM_REARM_HASH];
static uint32_t g_sm_rn;
static void sm_rearm_note(uint64_t addr, uint64_t size) {
    if (!size) return;
    uint64_t p0 = addr >> 12, p1 = (addr + size - 1) >> 12;
    for (uint64_t p = p0; p <= p1; p++) {
        uint32_t i = (uint32_t)((p * 2654435761ull) & (SM_REARM_HASH - 1));
        for (int k = 0; k < 64; k++) {
            uint64_t v = g_sm_rhash[i];
            if (v == p + 1) break;
            if (!v) {
                g_sm_rhash[i] = p + 1;
                if (g_sm_rn < SM_REARM_HASH) g_sm_rpages[g_sm_rn++] = p;
                break;
            }
            i = (i + 1) & (SM_REARM_HASH - 1);
        }
    }
}
static int sm_rpage_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void sm_rearm_flush(void) {
    if (!g_sm_rn) return;
    qsort(g_sm_rpages, g_sm_rn, sizeof(uint64_t), sm_rpage_cmp);
    uint32_t i = 0;
    while (i < g_sm_rn) {
        uint32_t j = i + 1;
        while (j < g_sm_rn && g_sm_rpages[j] == g_sm_rpages[j - 1] + 1) j++;
        plat_pages_rearm(g_sm_rpages[i] << 12, (uint64_t)(j - i) << 12);
        i = j;
    }
    memset(g_sm_rhash, 0, sizeof g_sm_rhash);
    g_sm_rn = 0;
}
static void plan_flush_cached(void) {
    if (g_plan_rand_mem <= 0 || !g_vk.vma) return;
    for (int i = 0; i < g_plan_nchunks; i++) {
        MlnPlanChunk *c = &g_pchunks[i];
        if (c->alloc && c->used) vmaFlushAllocation(g_vk.vma, c->alloc, 0, c->used);
    }
}
static void plan_frame_sync(void) {
    uint64_t pend = vk_pending_seq();
    if (pend == g_plan_pending) return;
    sm_rearm_flush();
    static uint64_t waited;
    if (g_plan_need_reset) {
        // A fresh scene needs new plans and the table is full: let the previous submission finish, then recycle the
        // whole plan cache (descriptor pools, storage chunks and recipes) instead of leaking sets forever.
        uint64_t need = pend > 1 ? pend - 1 : 0;
        if (need > waited) {
            if (need > vk_completed_seq()) { vk_wait_seq(need); g_plan_waits++; }
            waited = need;
        }
        plan_reset_cache();
        g_plan_need_reset = 0;
    }
    g_plan_pending = pend;
    g_plan_var = (int)((pend - 1) % MLN_PLAN_VARIANTS);
    g_upool_used = 0;
    if (g_upool_state == 0) plan_upool_ensure();
    memset(g_pocc, 0, sizeof g_pocc);
    // Rotate through plan variants across submissions; only wait if the same variant's previous submission (V
    // submissions ago) is still in flight, so CPU recording overlaps the GPU instead of serialising with it.
    if (pend > MLN_PLAN_VARIANTS) {
        uint64_t need = pend - MLN_PLAN_VARIANTS;
        if (need > waited) {
            if (need > vk_completed_seq()) { vk_wait_seq(need); g_plan_waits++; }
            waited = need;
        }
    }
}
static VkBuffer plan_zero_buffer(void) {
    if (g_plan_zero_buf) return g_plan_zero_buf;
    if (g_plan_zero_tried) return VK_NULL_HANDLE;
    g_plan_zero_tried = 1;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 64u << 10,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_plan_zero_buf, &g_plan_zero_alloc, &info) != VK_SUCCESS) {
        g_plan_zero_buf = VK_NULL_HANDLE;
        g_plan_zero_alloc = NULL;
        g_plan_zero_tried = 2;
        return VK_NULL_HANDLE;
    }
    if (info.pMappedData) memset(info.pMappedData, 0, 64u << 10);
    return g_plan_zero_buf;
}
static VkBuffer plan_rscale_buffer(void) {
    if (g_plan_rscale_buf) return g_plan_rscale_buf;
    if (g_plan_rscale_tried) return VK_NULL_HANDLE;
    g_plan_rscale_tried = 1;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 66 * 16,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_plan_rscale_buf, &g_plan_rscale_alloc, &info) != VK_SUCCESS) {
        g_plan_rscale_buf = VK_NULL_HANDLE;
        g_plan_rscale_alloc = NULL;
        g_plan_rscale_tried = 2;
        return VK_NULL_HANDLE;
    }
    if (info.pMappedData) {
        float *f = (float *)info.pMappedData;
        memset(f, 0, 66 * 16);
        f[0] = 1.0f; f[1] = 1.0f;
        for (int i = 0; i < 64; i++) { f[(1 + i) * 4 + 0] = 1.0f; f[(1 + i) * 4 + 1] = 1.0f; }
    }
    return g_plan_rscale_buf;
}
static int plan_store_alloc(uint32_t bytes, MlnPlanVar *out) {
    if (!bytes) { *out = g_plan_novar; out->ready = 1; return 1; }
    bytes = (bytes + 255u) & ~255u;
    int chunk = -1;
    for (int i = 0; i < g_plan_nchunks; i++) {
        MlnPlanChunk *c = &g_pchunks[i];
        if (c->size - c->used >= bytes) { chunk = i; break; }
    }
    static int maxmb = -1;
    if (maxmb < 0) { const char *e = getenv("LARECOMP_MLN_PLAN_MB"); maxmb = e && *e ? atoi(e) : 192; if (maxmb <= 0) maxmb = 192; }
    if (chunk < 0) {
        if (g_plan_nchunks >= MLN_PLAN_MAX_CHUNKS) return 0;
        uint32_t csize = MLN_PLAN_CHUNK_BYTES;
        if (bytes > csize) csize = (bytes + 4095u) & ~4095u;
        if (g_plan_store_bytes + csize > (uint64_t)maxmb << 20) return 0;
        VkBuffer buf = VK_NULL_HANDLE; VmaAllocation alloc = NULL; VmaAllocationInfo info;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = csize,
                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        // b368: HOST_ACCESS_RANDOM selects HOST_CACHED memory.  The plan data path reads its own writes
        // (memcmp skip, big-UBO head hash) every draw; with write-combined memory those reads are uncached and
        // slow.  LARECOMP_MLN_PLAN_RANDOM=0 falls back to sequential-write (WC).
        if (g_plan_rand_mem < 0) {
            const char *e = getenv("LARECOMP_MLN_PLAN_RANDOM");
            // b369: default back to coherent write-combined.  The host-cached (RANDOM) type on this device is
            // not HOST_COHERENT (mem type 0xb), so b412 adds an explicit per-submission flush in mlnVkSubmitFrame.
            g_plan_rand_mem = (e && *e) ? atoi(e) != 0 : 0;
            LOG("[mln] plan storage memory: %s\n", g_plan_rand_mem ? "host-cached (random) + flush" : "write-combined");
        }
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = (g_plan_rand_mem ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                              : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) |
                                               VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VkResult vr = vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &alloc, &info);
        if (vr != VK_SUCCESS && g_plan_rand_mem) {
            VmaAllocationCreateInfo ai2 = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                           .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                                    VMA_ALLOCATION_CREATE_MAPPED_BIT};
            vr = vmaCreateBuffer(g_vk.vma, &bi, &ai2, &buf, &alloc, &info);
            if (vr == VK_SUCCESS) LOG("[mln] plan storage: host-cached unavailable, using write-combined\n");
        }
        if (vr != VK_SUCCESS || !info.pMappedData) {
            if (buf) vmaDestroyBuffer(g_vk.vma, buf, alloc);
            LOG("[mln] plan: storage chunk create failed (%u MB already)\n", g_plan_bytes >> 20);
            return 0;
        }
        chunk = g_plan_nchunks++;
        g_pchunks[chunk] = (MlnPlanChunk){.buf = buf, .alloc = alloc, .ptr = info.pMappedData, .size = csize, .used = 0};
        g_plan_store_bytes += csize;
    }
    MlnPlanChunk *c = &g_pchunks[chunk];
    uint32_t off = c->used;
    c->used += bytes;
    *out = (MlnPlanVar){.buf = c->buf, .base = off, .ptr = c->ptr + off, .ready = 1};
    g_plan_bytes += bytes;
    return 1;
}
static VkDescriptorPool plan_new_pool(void) {
    if (g_plan_npools >= MLN_PLAN_MAX_POOLS) return VK_NULL_HANDLE;
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 49152}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 8192},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 2048}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 65536},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 4096}, {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 2048},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 4096},
        {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1024}
    };
    VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                     .maxSets = MLN_PLAN_POOL_SETS,
                                     .poolSizeCount = (uint32_t)(sizeof sizes / sizeof sizes[0]), .pPoolSizes = sizes};
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &pool);
    if (r != VK_SUCCESS) { LOG("[mln] plan: descriptor pool create failed r=%d\n", (int)r); return VK_NULL_HANDLE; }
    int i = g_plan_npools++;
    g_ppool[i] = pool; g_ppool_allocs[i] = 0;
    return pool;
}
static VkDescriptorSet plan_alloc_set(VkDescriptorSetLayout layout) {
    for (int attempt = 0; attempt < 4; attempt++) {
        if (!g_plan_npools) {
            if (!plan_new_pool()) return VK_NULL_HANDLE;
            g_ppool_cur = 0;
        }
        int i = g_ppool_cur;
        if (i >= g_plan_npools) i = g_ppool_cur = g_plan_npools - 1;
        if (g_ppool_allocs[i] >= MLN_PLAN_POOL_SETS) {
            int j = i + 1;
            while (j < g_plan_npools && g_ppool_allocs[j] >= MLN_PLAN_POOL_SETS) j++;
            if (j < g_plan_npools) { g_ppool_cur = j; continue; }
            if (!plan_new_pool()) return VK_NULL_HANDLE;
            g_ppool_cur = g_plan_npools - 1; continue;
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = g_ppool[i], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet ds = VK_NULL_HANDLE;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &ds);
        if (r == VK_SUCCESS && ds) { g_ppool_allocs[i]++; g_plan_ds_alloc++; return ds; }
        if (r == VK_ERROR_OUT_OF_POOL_MEMORY || r == VK_ERROR_FRAGMENTED_POOL) { g_ppool_allocs[i] = MLN_PLAN_POOL_SETS; continue; }
        LOG("[mln] plan: descriptor set alloc failed r=%d\n", (int)r);
        return VK_NULL_HANDLE;
    }
    return VK_NULL_HANDLE;
}
static int plan_reserve(uint32_t *cur, uint32_t bytes, uint32_t *out) {
    if (bytes > (4u << 20) || bytes > (4u << 20) - *cur) return 0;
    uint32_t o = (*cur + 255u) & ~255u;
    if (o + bytes > (4u << 20)) return 0;
    *out = o; *cur = o + bytes;
    return 1;
}
static void plan_free(MlnPlan *pl) {
    if (!pl) return;
    for (int s = 0; s < 4; s++) free(pl->sets[s].dyn_idx);
    free(pl->dyn);
    free(pl->desc);
    free(pl);
}
static MlnPlan *plan_build(uint64_t skey, uint32_t occ, uint64_t key, const MlnVkPipe *p, const MlnShaderPair *sp,
                           const MlnLowerState *st) {
    uint32_t max_ubo = g_vk.props.limits.maxUniformBufferRange ? g_vk.props.limits.maxUniformBufferRange : 65536;
    uint32_t max_ssbo = g_vk.props.limits.maxStorageBufferRange ? g_vk.props.limits.maxStorageBufferRange : 134217728;
    int total = 0;
    for (int s = 0; s < 4; s++) if (p->sets[s] && sp->desc_cnt[s]) total += sp->desc_cnt[s];
    if (total <= 0 || total > MLN_PLAN_MAX_DESC) return NULL;
    MlnPlanDesc *desc = (MlnPlanDesc *)calloc((size_t)total, sizeof *desc);
    MlnPlan *pl = (MlnPlan *)calloc(1, sizeof *pl);
    if (!desc || !pl) { free(desc); free(pl); return NULL; }
    pl->key = key; pl->skey = skey; pl->occ = occ; pl->layout = p->layout; pl->pipe = p->pipe;
    pl->vs_code = sp->vs_code; pl->fs_code = sp->fs_code;
    uint32_t cur = 0; int di = 0, ok = 1;
    for (int s = 0; s < 4 && ok; s++) {
        if (!p->sets[s] || !sp->desc_cnt[s]) continue;
        pl->sets[s].off = (uint32_t)di;
        pl->sets[s].layout = p->sets[s];
        int n = sp->desc_cnt[s];
        const MlnShaderBind *bl = &sp->desc_b[sp->desc_off[s]];
        const uint8_t *fs = &sp->desc_stg[sp->desc_off[s]];
        for (int i = 0; i < n && ok; i++, di++) {
            MlnPlanDesc *d = &desc[di];
            uint32_t rb = bl[i].binding, b = rb & 127u;
            VkDescriptorType ty = (VkDescriptorType)bl[i].type;
            int stg = fs[i], slot = st_slot(stg);
            const uint32_t *cbsz = stg ? sp->fs_cbuf_size : sp->vs_cbuf_size;
            d->rb = (uint16_t)rb; d->type = (uint8_t)ty; d->stg = (uint8_t)(stg ? 1 : 0); d->aux = (uint16_t)b;
            if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                if (b == 18) {
                    d->kind = PK_UBO_RSCALE; d->cap = 66 * 16;
                } else if (b == 19) {
                    d->kind = PK_UBO_ZERO; d->cap = 32;
                } else if (b == 23) {
                    d->kind = PK_UBO_ZERO; d->cap = 16 + 64 * 16;
                } else if (b == 1) {
                    uint32_t sz = stg ? sp->fs_const_size : sp->vs_const_size;
                    uint64_t ca = stg ? sp->fs_const_addr : sp->vs_const_addr;
                    if (sz < cbsz[1]) sz = cbsz[1];
                    if (!sz) sz = 16;
                    if (ca && sz <= (1u << 20)) {
                        if (sz > (64u << 10)) { ok = 0; break; }
                        d->kind = PK_UBO_CONST; d->cap = sz; d->src = ca; pl->has_dyn = 1;
                        ok = plan_reserve(&cur, sz, &d->off);
                    } else {
                        d->kind = PK_UBO_ZERO; d->cap = plan_ubo_zero_range(64, max_ubo);
                    }
                } else if (b == 0) {
                    uint32_t sz = cbsz[0] ? cbsz[0] : 256;
                    if (sz > 0x800) sz = 0x800;
                    if (sz < 16) sz = 16;
                    d->kind = PK_UBO_DRV; d->cap = sz; pl->has_dyn = 1;
                    ok = plan_reserve(&cur, sz, &d->off);
                } else if (b >= 3 && b < 3 + MLN_LOWER_UNI_SLOTS) {
                    const MlnLowerBufBind *ub = &st->uni[slot][b - 3];
                    uint32_t sz = cbsz[b] ? cbsz[b] : 256;
                    uint32_t zr = sz;
                    if (zr > (64u << 10)) zr = 64u << 10;
                    if (zr > max_ubo) zr = max_ubo;
                    if (zr < 16) zr = 16;
                    uint32_t cap = 0;
                    if (ub->valid && ub->addr) {
                        cap = ub->size ? ub->size : 256;
                        if (cap > sz) cap = sz;
                        if (cap > max_ubo) cap = max_ubo;
                        if (cap < 16) cap = 16;
                    }
                    d->kind = PK_UBO_SLOT; d->cap = cap; d->zero_range = zr;
                    d->cbsz_set = cbsz[b] ? 1 : 0;
                    if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                        // b381: data lives in the shared per-submission UBO pool, selected by dynamic offset in replay.
                    } else if (cap) {
                        // b406: small UBO slots live in the fixed-offset shared pool, not per-plan storage.
                        if (!(g_uf_state > 0 && cap <= UF_MAX_CAP)) ok = plan_reserve(&cur, cap, &d->off);
                        pl->has_dyn = 1;
                    }
                } else {
                    uint32_t sz = (b < 18 && cbsz[b]) ? cbsz[b] : 256;
                    d->kind = PK_UBO_ZERO; d->cap = plan_ubo_zero_range(sz, max_ubo);
                }
            } else if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
                if (b == 17 || b == 21 || b == 22 || b == 20) {
                    uint32_t range = (b == 22) ? 4096 : (b == 20 ? (uint32_t)((MLN_GMAP_MAX + 1) * 16) : (64u << 10));
                    if (range > (64u << 10)) ok = 0;
                    else { d->kind = PK_SSBO_ZERO; d->cap = range; d->zero_range = range; }
                } else if (b < MLN_LOWER_SSBO_SLOTS) {
                    const MlnLowerBufBind *sb2 = &st->ssbo[slot][b];
                    uint32_t cap = 0;
                    if (sb2->valid && sb2->addr) {
                        uint32_t range = sb2->size ? sb2->size : 256;
                        if (range > max_ssbo) range = max_ssbo;
                        if (range > (1u << 20)) ok = 0;
                        else cap = range < 16 ? 16 : range;
                    }
                    d->kind = PK_SSBO_SLOT; d->cap = cap; d->zero_range = 64;
                    if (ok && cap) { ok = plan_reserve(&cur, cap, &d->off); pl->has_dyn = 1; }
                } else {
                    d->kind = PK_SSBO_ZERO; d->cap = 64; d->zero_range = 64;
                }
            } else if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                       ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                uint32_t ti = b >= 32 ? b - 32 : b;
                const MlnShaderTexSrc *tx = (b >= 32 && ti < MLN_SHADER_MAX_TEX) ? &(stg ? sp->fs_tex : sp->vs_tex)[ti] : NULL;
                if (tx && tx->bindless) { ok = 0; break; }
                const MlnLowerTexBind *tb = NULL;
                int tslot = (tx && tx->slot != 0xffff) ? (int)tx->slot : (int)ti;
                tb = (tslot >= 0 && tslot < MLN_LOWER_TEX_SLOTS) ? &st->tex[slot][tslot] : NULL;
                if (tb && !tb->valid) tb = &st->tex[slot ^ 1][tslot];
                MlnVkTex *vt = (tb && tb->texture) ? vk_tex_get(tb->texture) : NULL;
                d->kind = PK_IMG;
                if (!vt) {
                    d->type = (uint8_t)(ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                                              : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
                    d->sampler = vk_smp_for(tb ? tb->sampler : NULL);
                    d->view = vk_dummy_view(1);
                } else {
                    d->sampler = (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) ? VK_NULL_HANDLE : vk_smp_for(tb ? tb->sampler : NULL);
                    if (tx && tx->type == TEXTYPE_3D && !vt->is3d) {
                        d->view = vk_tex_arr_view(vt, tb);
                    } else if (vt->is3d && !(tx && tx->type == TEXTYPE_3D)) {
                        uint32_t sly = 0;
                        if (tb->has_view && (tb->view.setmask & 2) && tb->view.layer_min >= 0) sly = (uint32_t)tb->view.layer_min;
                        d->view = vk_tex_slice_view(vt, 0, sly, vt->fmt);
                    } else {
                        d->view = (tx && (tx->type == TEXTYPE_2D_ARRAY || tx->type == TEXTYPE_CUBE_ARRAY))
                                      ? vk_tex_arr_view(vt, tb) : vk_tex_swz_view(vt, tb);
                    }
                    // b354: snapshot substitute for color-feedback binds (same rule as the old descriptor path)
                    for (uint32_t f = 0; f < g_fb_n; f++)
                        if (g_fb_src[f] == vt->img) { d->view = g_fb_view[f]; break; }
                }
            } else {
                d->kind = PK_NONE;
            }
        }
        if (ok) pl->sets[s].cnt = (uint32_t)di - pl->sets[s].off;
    }
    if (!ok || di <= 0) { free(desc); free(pl); return NULL; }
    pl->desc = desc; pl->ndesc = (uint32_t)di; pl->bytes = cur;
    for (int s = 0; s < 4; s++) {
        MlnPlanSet *ps = &pl->sets[s];
        if (!ps->cnt) continue;
        uint32_t dn = 0;
        for (uint32_t k = 0; k < ps->cnt; k++)
            if (desc[ps->off + k].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) dn++;
        if (!dn) continue;
        ps->dyn_idx = (uint16_t *)malloc((size_t)dn * sizeof *ps->dyn_idx);
        if (!ps->dyn_idx) { free(desc); pl->desc = NULL; plan_free(pl); return NULL; }
        uint32_t j = 0;
        for (uint32_t k = 0; k < ps->cnt; k++) {
            if (desc[ps->off + k].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) continue;
            uint32_t idx = ps->off + k, q = j++;
            while (q > 0 && desc[ps->dyn_idx[q - 1]].rb > desc[idx].rb) {
                ps->dyn_idx[q] = ps->dyn_idx[q - 1]; q--;
            }
            ps->dyn_idx[q] = (uint16_t)idx;
        }
        ps->dyn_n = (uint16_t)dn;
    }
    {   // b352: dynamic descriptors only (static PK_IMG / zero / rscale are skipped every frame otherwise)
        // b377: PK_UBO_SLOT data is copied into the shared UBO pool during replay instead of per-plan storage.
        uint32_t nd = 0;
        for (uint32_t i = 0; i < pl->ndesc; i++) {
            uint8_t kd = desc[i].kind;
            if ((kd == PK_UBO_CONST || kd == PK_UBO_DRV || kd == PK_SSBO_SLOT ||
                 (kd == PK_UBO_SLOT && desc[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)) && desc[i].cap) nd++;
        }
        if (nd) {
            pl->dyn = (uint16_t *)malloc((size_t)nd * sizeof *pl->dyn);
            if (!pl->dyn) { free(desc); pl->desc = NULL; plan_free(pl); return NULL; }
            uint32_t j = 0;
            for (uint32_t i = 0; i < pl->ndesc; i++) {
                uint8_t kd = desc[i].kind;
                if ((kd == PK_UBO_CONST || kd == PK_UBO_DRV || kd == PK_SSBO_SLOT ||
                     (kd == PK_UBO_SLOT && desc[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)) && desc[i].cap)
                    pl->dyn[j++] = (uint16_t)i;
            }
            pl->ndyn = (uint16_t)nd;
        }
        pl->has_dyn = nd ? 1 : 0;
    }
    return pl;
}
static MlnPlan *plan_lookup(uint64_t key, uint64_t skey, uint32_t occ, const MlnVkPipe *p, const MlnShaderPair *sp) {
    uint32_t i = (uint32_t)(key ^ (key >> 32) ^ (key >> 17)) & (MLN_PLAN_BUCKETS - 1);
    for (int k = 0; k < 64; k++) {
        MlnPlan *pl = g_ptab[i];
        if (!pl) return NULL;
        if (pl->key == key && pl->skey == skey && pl->occ == occ && pl->layout == p->layout && pl->pipe == p->pipe &&
            pl->vs_code == sp->vs_code && pl->fs_code == sp->fs_code) return pl;
        i = (i + 1) & (MLN_PLAN_BUCKETS - 1);
    }
    return NULL;
}
static int plan_insert(MlnPlan *pl) {
    if (g_plans_n >= MLN_PLAN_MAX) { g_plan_admit_fail++; g_plan_need_reset = 1; return 0; }
    uint32_t i = (uint32_t)(pl->key ^ (pl->key >> 32) ^ (pl->key >> 17)) & (MLN_PLAN_BUCKETS - 1);
    for (int k = 0; k < 64; k++) {
        if (!g_ptab[i]) {
            g_ptab[i] = pl; g_plans_n++;
            if (g_plans_n >= MLN_PLAN_MAX - 256) g_plan_need_reset = 1;
            return 1;
        }
        i = (i + 1) & (MLN_PLAN_BUCKETS - 1);
    }
    g_plan_admit_fail++;
    g_plan_need_reset = 1;
    return 0;
}
// b342: many plans bind the same big UBO source tail.  Query its page changes once per submission instead of doing
// a plat_written_pages/mprotect syscall per plan, and give each source a monotonic change epoch that plans compare
// against their last copied epoch (works even for plans not visited every submission).
typedef struct PlanTailSrc {
    uint64_t addr, size, pend;
    uint32_t epoch, seen;
} PlanTailSrc;
static uint64_t g_plan_skip_bytes;
static int g_plan_cmp_on = -1;
static inline int plan_cmp_enabled(void) {
    if (g_plan_cmp_on < 0) {
        const char *e = getenv("LARECOMP_MLN_PLANCMP");
        // b369: default off.  A/B: memcmp reads WC/uncached destination memory every descriptor; copying
        // unconditionally was faster (data 4.8 vs 5.2 ms, PERF 17.23 vs 16.64).
        g_plan_cmp_on = (!e || !*e) ? 0 : atoi(e) != 0;
    }
    return g_plan_cmp_on;
}
#define PLAN_TAIL_SRC_N 64
static PlanTailSrc g_plan_tail_src[PLAN_TAIL_SRC_N];
static uint32_t plan_tail_src_epoch(uint64_t addr, uint64_t size) {
    uint64_t h = (addr >> 4) ^ (addr >> 16) ^ (size * 0x9e3779b97f4a7c15ull);
    uint32_t base = (uint32_t)(h & (PLAN_TAIL_SRC_N - 1));
    uint64_t pend = vk_pending_seq();
    for (uint32_t k = 0; k < PLAN_TAIL_SRC_N; k++) {
        PlanTailSrc *e = &g_plan_tail_src[(base + k) & (PLAN_TAIL_SRC_N - 1)];
        if (e->addr == addr && e->size == size) {
            if (e->pend != pend) {
                uint32_t now = 0;
                int ch = vk_pages_changed(addr, size, e->seen, &now);
                if (ch != 0) e->epoch++;  // changed, or no tracking: force a copy for every plan this submission
                if (ch >= 0) e->seen = now;
                e->pend = pend;
            }
            return e->epoch;
        }
        if (!e->addr) {
            e->addr = addr; e->size = size; e->epoch = 1; e->seen = 0; e->pend = 0;
            // fall through to the query on the next loop turn (pend != current)
            uint32_t now = 0;
            int ch = vk_pages_changed(addr, size, 0, &now);
            if (ch < 0) e->epoch++;
            if (ch >= 0) e->seen = now;
            e->pend = pend;
            return e->epoch;
        }
    }
    return 0;  // table full: safer to force a copy (epoch 0 never matches a valid plan except fresh)
}
// b394: page-write epoch for small UBO sources (separate larger table; per submission, one page-tracking query per
// unique source; unchanged sources let the plan slot skip both content hashing and copying).
#define PLAN_SM_SRC_N 8192
static PlanTailSrc g_plan_sm_src[PLAN_SM_SRC_N];
static int g_sm_epoch_on = -1;
static uint32_t plan_sm_src_epoch(uint64_t addr, uint64_t size) {
    if (g_sm_epoch_on < 0) {
        const char *e = getenv("LARECOMP_MLN_SMEPOCH");
        g_sm_epoch_on = (e && *e) ? atoi(e) != 0 : 0;  // b395: opt-in only; measured no gain (data 4.7->5.8ms)
    }
    if (!g_sm_epoch_on) return 0;
    uint64_t h = (addr >> 4) ^ (addr >> 16) ^ (size * 0x9e3779b97f4a7c15ull);
    uint32_t base = (uint32_t)(h & (PLAN_SM_SRC_N - 1));
    uint64_t pend = vk_pending_seq();
    for (uint32_t k = 0; k < PLAN_SM_SRC_N; k++) {
        PlanTailSrc *e = &g_plan_sm_src[(base + k) & (PLAN_SM_SRC_N - 1)];
        if (e->addr == addr && e->size == size) {
            if (e->pend != pend) {
                uint32_t now = 0;
                int ch = vk_pages_changed(addr, size, e->seen, &now);
                if (ch != 0) e->epoch++;
                if (ch >= 0) e->seen = now;
                e->pend = pend;
            }
            return e->epoch;
        }
        if (!e->addr) {
            e->addr = addr; e->size = size; e->epoch = 1; e->seen = 0; e->pend = 0;
            uint32_t now = 0;
            int ch = vk_pages_changed(addr, size, 0, &now);
            if (ch < 0) e->epoch++;
            if (ch >= 0) e->seen = now;
            e->pend = pend;
            return e->epoch;
        }
    }
    return 0;
}
static uint64_t g_sm_skip_bytes;
static uint32_t g_plan_same_skips;
#define PLAN_UD_N 65536
typedef struct PlanUdBuck { uint64_t addr; uint64_t pend; uint32_t size; } PlanUdBuck;
static PlanUdBuck g_plan_ud[PLAN_UD_N];
static uint64_t g_ud_bytes_total, g_ud_bytes_uniq;
static uint32_t g_ud_n_total, g_ud_n_uniq;
static void plan_ud_note(uint64_t addr, uint32_t size) {
    uint64_t pend = g_plan_pending;
    uint32_t i = (uint32_t)(((addr >> 4) ^ (addr >> 16) ^ (size * 2654435761u)) & (PLAN_UD_N - 1));
    for (int k = 0; k < 32; k++) {
        PlanUdBuck *b = &g_plan_ud[(i + k) & (PLAN_UD_N - 1)];
        if (b->pend != pend) { b->pend = pend; b->addr = addr; b->size = size; g_ud_n_uniq++; g_ud_bytes_uniq += size; break; }
        if (b->addr == addr && b->size == size) break;
    }
    g_ud_n_total++; g_ud_bytes_total += size;
}
// b372: fast 4-way independent-chain content hash for small UBO slots (reads cached guest RAM; the destination plan
// storage is write-combined so even a 1 KB memcpy there is slow).  Return nonzero.
static uint64_t plan_fast_hash64(const void *p, uint32_t n) {
    const uint8_t *q = (const uint8_t *)p;
    const uint64_t K = 1099511628211ull;
    uint64_t a = 0x243f6a8885a308d3ull ^ n, b = 0x13198a2e03707344ull, c = 0xa4093822299f31d0ull,
             d = 0x082efa98ec4e6c89ull;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, q + i, 8); memcpy(&w1, q + i + 8, 8);
        memcpy(&w2, q + i + 16, 8); memcpy(&w3, q + i + 24, 8);
        a = (a ^ w0) * K; b = (b ^ w1) * K; c = (c ^ w2) * K; d = (d ^ w3) * K;
    }
    for (; i + 8 <= n; i += 8) {
        uint64_t w; memcpy(&w, q + i, 8);
        a = (a ^ w) * K;
    }
    uint64_t t = 0;
    for (; i < n; i++) t = (t << 8) | q[i];
    if (i > n - (n & 7)) a = (a ^ t) * K;
    uint64_t h = a ^ ((b << 17) | (b >> 47)) ^ ((c << 31) | (c >> 33)) ^ ((d << 47) | (d >> 17));
    h ^= h >> 29; h *= 0x9e3779b97f4a7c15ull; h ^= h >> 32;
    return h | 1;
}
// b404: per-submission content-hash memo.  Many plans bind the same guest UBO ranges; hashing each range once
// per submission avoids repeatedly reading the same write-combined guest pages in plan_update_data.
#define PLAN_HC_N 8192
typedef struct PlanHC { uint64_t pend, addr, h, ep; uint32_t size, pad; } PlanHC;
static PlanHC g_plan_hc[PLAN_HC_N];
static uint32_t g_phc_hit, g_phc_miss;
uint64_t g_phc_epoch;  // bumped whenever lowering mutates the guest heap mid-submission (cswb_drain)
static uint64_t plan_cached_hash(const void *p, uint32_t n) {
    uint64_t addr = (uint64_t)(uintptr_t)p, pend = g_plan_pending, ep = g_phc_epoch;
    if (!pend || !addr) return plan_fast_hash64(p, n);
    uint32_t i = (uint32_t)(((addr >> 6) ^ (addr >> 18) ^ ((uint64_t)n * 2654435761ull)) & (PLAN_HC_N - 1));
    for (int k = 0; k < 4; k++) {
        PlanHC *e = &g_plan_hc[(i + (uint32_t)k) & (PLAN_HC_N - 1)];
        if (e->pend != pend || e->ep != ep) break;
        if (e->addr == addr && e->size == n) { g_phc_hit++; return e->h; }
    }
    uint64_t h = plan_fast_hash64(p, n);
    PlanHC *e = &g_plan_hc[i];
    for (int k = 0; k < 4; k++) {
        PlanHC *c = &g_plan_hc[(i + (uint32_t)k) & (PLAN_HC_N - 1)];
        if (c->pend != pend || c->ep != ep || c->addr == addr) { c->pend = pend; c->ep = ep; c->addr = addr; c->size = n; c->h = h; break; }
        if (k == 3) { e->pend = pend; e->ep = ep; e->addr = addr; e->size = n; e->h = h; }
    }
    g_phc_miss++;
    return h;
}
static uint32_t plan_ub_slot_range(const MlnShaderPair *sp, const MlnPlanDesc *d, const MlnLowerBufBind *ub) {
    uint32_t max_ubo = g_vk.props.limits.maxUniformBufferRange ? g_vk.props.limits.maxUniformBufferRange : 65536;
    const uint32_t *cbsz = d->stg ? sp->fs_cbuf_size : sp->vs_cbuf_size;
    uint32_t sz = cbsz[d->aux] ? cbsz[d->aux] : 256;
    uint32_t range = ub->size ? ub->size : 256;
    if (range > sz) range = sz;
    if (range > max_ubo) range = max_ubo;
    if (range < 16) range = 16;
    return range;
}
static int plan_update_data(MlnPlan *pl, const MlnShaderPair *sp, const MlnLowerState *st, uint8_t *vp, int pfo) {
    if (!pl->has_dyn) return 1;
    if (g_mln_cc_capture && g_uf_state > 0) CC_FAIL(2);  // shared-pool dynamic offsets are not cacheable yet
    if (!vp) {
        int all_pool = g_uf_state > 0;
        for (uint32_t j = 0; all_pool && j < pl->ndyn; j++) {
            MlnPlanDesc *d = &pl->desc[pl->dyn[j]];
            if (!(d->kind == PK_UBO_SLOT && d->cap && d->cap <= UF_MAX_CAP)) all_pool = 0;
        }
        if (!all_pool) return 0;
    }
    uint32_t max_ubo = g_vk.props.limits.maxUniformBufferRange ? g_vk.props.limits.maxUniformBufferRange : 65536;
    uint32_t max_ssbo = g_vk.props.limits.maxStorageBufferRange ? g_vk.props.limits.maxStorageBufferRange : 134217728;
    for (uint32_t jj = 0; jj < pl->ndyn; jj++) {
        MlnPlanDesc *d = &pl->desc[pl->dyn[jj]];
        uint64_t it0 = pfo ? pf_now() : 0;
        int slot = st_slot(d->stg);
        const uint32_t *cbsz = d->stg ? sp->fs_cbuf_size : sp->vs_cbuf_size;
        switch (d->kind) {
            case PK_UBO_CONST: {
                if (!d->src) return 0;
                if (pfo) { g_plan_copy_bytes += d->cap; g_plan_kind_bytes[0] += d->cap; }
                const void *psrc = (const void *)(uintptr_t)d->src;
                uint64_t ch0 = pfo ? pf_now() : 0;
                // b459: share the per-submission content hash across plans (same guest range is bound by ~9 plans on average):
// 18k slot updates/frame were hashing only ~1.9k distinct ranges.
uint64_t hh = plan_cached_hash(psrc, d->cap);
                if (pfo) pf_const_hash_ns += pf_now() - ch0;
                uint32_t v = (uint32_t)(g_plan_var < MLN_PLAN_VARIANTS ? g_plan_var : 0);
                if (d->sm_addr[v] == d->src && d->sm_range[v] == d->cap && d->sm_hash[v] == hh) {
                    if (pfo) { g_plan_skip_bytes += d->cap; g_sm_skip_bytes += d->cap; }
                } else {
                    uint64_t cc0 = pfo ? pf_now() : 0;
                    memcpy(vp + d->off, psrc, d->cap);
                    if (pfo) { pf_const_copy_ns += pf_now() - cc0; pf_const_copy_bytes += d->cap; }
                    d->sm_addr[v] = d->src; d->sm_hash[v] = hh; d->sm_range[v] = d->cap;
                }
                break;
            }
            case PK_UBO_DRV: {
                uint32_t sz = d->cap;
                if (pfo) g_plan_kind_bytes[3] += sz;
                uint8_t *dst = vp + d->off;
                memset(dst, 0, sz);
                uint32_t base = 0x110 + 0x100 * (d->stg ? 4 : 0);
                for (int q = 0; q < 16; q++) {
                    uint32_t off = base + 16u * (uint32_t)q;
                    if (off + 12 > sz) break;
                    const MlnLowerBufBind *sb2 = &st->ssbo[slot][q];
                    uint32_t *e = (uint32_t *)(dst + off);
                    uint64_t a = sb2->valid ? sb2->addr : 0;
                    e[0] = (uint32_t)a; e[1] = (uint32_t)(a >> 32); e[2] = sb2->valid ? sb2->size : 0;
                }
                break;
            }
            case PK_UBO_SLOT: {
                const MlnLowerBufBind *ub = &st->uni[slot][d->aux - 3];
                if (!ub->valid || !ub->addr) break;
                uint32_t sz = cbsz[d->aux] ? cbsz[d->aux] : 256;
                uint32_t range = ub->size ? ub->size : 256;
                if (range > sz) range = sz;
                if (range > max_ubo) range = max_ubo;
                if (range < 16) range = 16;
                if (range > d->cap) return 0;
                if (g_mln_cc_capture) {
                    int rv = g_plan_var < MLN_PLAN_VARIANTS ? g_plan_var : 0;
                    d->rec_addr[rv] = (uint64_t)ub->addr;
                    d->rec_range[rv] = range;
                    d->rec_valid[rv] = 1;
                }
                if (g_uf_state > 0 && d->cap && d->cap <= UF_MAX_CAP) {
                    uint32_t uoff = 0;
                    uint32_t v = (uint32_t)(g_plan_var < MLN_PLAN_VARIANTS ? g_plan_var : 0);
                    if (!uf_get(v, (uint64_t)ub->addr, d->cap, range, &uoff))
                        return 0;
                    if (d->uf_off[v] != uoff) {
                        d->uf_off[v] = uoff;
                        pl->uf_dirty[v] = 1;
                    }
                    break;
                }
                if (pfo) {
                    g_plan_copy_bytes += range; g_plan_kind_bytes[2] += range; g_plan_kind_bytes[4]++;
                    if (d->aux < 64) { g_ub_bind_b[d->stg][d->aux] += range; g_ub_bind_n[d->stg][d->aux]++; }
                    if (!d->cbsz_set) g_plan_kind_bytes[5] += range;
                    int hb = range <= 256 ? 0 : range <= 512 ? 1 : range <= 1024 ? 2 : range <= 2048 ? 3 : 4;
                    g_ub_hist_b[hb] += range; g_ub_hist_n[hb]++;
                    if (range > 2048) {
                        if (g_ub_big_last == (uint64_t)ub->addr) g_ub_big_same++; g_ub_big_last = (uint64_t)ub->addr;
                        if (d->aux < 64) { g_big_grp_b[d->stg][d->aux] += range; g_big_grp_n[d->stg][d->aux]++; }
                        if (range > g_big_max) g_big_max = range;
                    }
                }
                uint32_t v = (uint32_t)(g_plan_var < MLN_PLAN_VARIANTS ? g_plan_var : 0);
                if (range >= 12288) {  // b332: first 8 KB copied every time; rest via page write tracking
                    const uint32_t head = 8192;
                    const uint32_t tsz = range - head;
                    const uint64_t taddr = (uint64_t)ub->addr + head;
                    const void *psrc = (const void *)(uintptr_t)ub->addr;
                    // b367: WC writes of the 8KB head are expensive; skip when its content matches what this
                    // variant already holds (variant rotates mod 3, content of static big UBOs repeats).
                    const uint8_t *hp = (const uint8_t *)psrc;
                    static int headhash_on = -1;
                    if (headhash_on < 0) {
                        const char *e = getenv("LARECOMP_MLN_HEADHASH");
                        headhash_on = (e && *e && atoi(e) == 0) ? 0 : 1;
                    }
                    uint64_t hh = 1469598103934665603ull;
                    uint64_t hep = 0; int hok = g_sm_epoch_on && plat_pages_token((uint64_t)ub->addr, head, &hep);
                    if (hok) sm_rearm_note((uint64_t)ub->addr, head);
                    uint64_t hpend = vk_pending_seq();
                    int hepskip = hok && d->head_addr[v] == (uint64_t)ub->addr && d->head_epoch[v] == hep &&
                                  d->head_pend[v] != hpend;
                    if (hepskip) {
                        if (pfo) g_head_skip_bytes += head;
                        d->head_pend[v] = hpend;
                    } else {
                        if (headhash_on) {
                            for (uint32_t hi = 0; hi < head; hi += 8) {
                                uint64_t w; memcpy(&w, hp + hi, 8);
                                hh = (hh ^ w) * 1099511628211ull;
                            }
                            hh |= 1;
                        } else hh = 0;
                        if (headhash_on && d->head_chk[v] == hh) {
                            if (pfo) g_head_skip_bytes += head;
                        } else {
                            memcpy(vp + d->off, psrc, head);
                            if (pfo) { g_head_copy_bytes += head; if (d->aux < 64) g_ub_bind_c[d->stg][d->aux] += head; }
                            d->head_chk[v] = hh;
                        }
                        d->head_epoch[v] = hep; d->head_pend[v] = hpend; d->head_addr[v] = (uint64_t)ub->addr;
                    }
                    uint32_t ep = plan_tail_src_epoch(taddr, tsz);
                    if (ep && d->tail_addr[v] == taddr && d->tail_epoch[v] == ep) {
                        if (pfo) g_tail_skip_bytes += tsz;
                    } else {
                        memcpy(vp + d->off + head, (const void *)(uintptr_t)taddr, tsz);
                        if (pfo) { g_tail_copy_bytes += tsz; if (d->aux < 64) g_ub_bind_c[d->stg][d->aux] += tsz; }
                        d->tail_addr[v] = ep ? taddr : 0;
                        d->tail_epoch[v] = ep;
                    }
                } else {
                    if (pfo) plan_ud_note((uint64_t)ub->addr, range);
                    const void *psrc = (const void *)(uintptr_t)ub->addr;
                    uint64_t sep = 0; int sep_ok = g_sm_epoch_on && plat_pages_token((uint64_t)ub->addr, range, &sep);
                    if (sep_ok) sm_rearm_note((uint64_t)ub->addr, range);
                    uint64_t spend = vk_pending_seq();
                    if (sep_ok && d->sm_addr[v] == (uint64_t)ub->addr && d->sm_range[v] == range &&
                        d->sm_epoch[v] == sep && d->sm_pend[v] != spend) {
                        if (pfo) { g_plan_skip_bytes += range; g_sm_skip_bytes += range; }
                        d->sm_pend[v] = spend;
                    } else {
                    static int smhash_on = -1;
                    if (smhash_on < 0) {
                        const char *e = getenv("LARECOMP_MLN_SMHASH");
                        smhash_on = (!e || !*e) ? 1 : atoi(e) != 0;
                    }
                    uint64_t hh = 0;
                    if (smhash_on) {
                        uint64_t sh0 = pfo ? pf_now() : 0;
                        // b459: per-submission hash memo for small UBO slots too (see PK_UBO_CONST note above)
                        hh = plan_cached_hash(psrc, range);
                        if (pfo) pf_sm_hash_ns += pf_now() - sh0;
                    }
                    // b458: the plan variant storage only cares about bytes, not the guest source address.  The game rotates UBO
// addresses every frame; requiring sm_addr[v]==addr made every rotating-but-identical UBO copy again (perfdata
// smcopy ~4.3 MB/frame for only 0.65 MB of distinct content).  Matching on (range, content hash) alone reuses the
// already-copied bytes in this variant.  Hash collisions are the same 64-bit FNV risk the existing same-address skip accepts.
                    if (hh && d->sm_range[v] == range && d->sm_hash[v] == hh) {
                        if (pfo) { g_plan_skip_bytes += range; g_sm_skip_bytes += range; }
                    } else {
                        if (plan_cmp_enabled() && memcmp(vp + d->off, psrc, range) == 0) g_plan_skip_bytes += range;
                        else {
                            uint64_t sc0 = pfo ? pf_now() : 0;
                            memcpy(vp + d->off, psrc, range);
                            if (pfo) { pf_sm_copy_ns += pf_now() - sc0; pf_sm_copy_bytes += range; pf_sm_copy_n++; }
                            if (pfo && d->aux < 64) g_ub_bind_c[d->stg][d->aux] += range;
                        }
                        if (hh) { d->sm_addr[v] = (uint64_t)ub->addr; d->sm_hash[v] = hh; d->sm_range[v] = range; }
                        else d->sm_addr[v] = 0;
                    }
                    d->sm_epoch[v] = sep; d->sm_pend[v] = spend;
                    }
                }
                break;
            }
            case PK_SSBO_SLOT: {
                const MlnLowerBufBind *sb2 = &st->ssbo[slot][d->aux];
                if (!sb2->valid || !sb2->addr) break;
                uint32_t range = sb2->size ? sb2->size : 256;
                if (range > max_ssbo) range = max_ssbo;
                if (range > d->cap) return 0;
                if (g_mln_cc_capture) {
                    int rv = g_plan_var < MLN_PLAN_VARIANTS ? g_plan_var : 0;
                    d->rec_addr[rv] = (uint64_t)sb2->addr;
                    d->rec_range[rv] = range;
                    d->rec_valid[rv] = 1;
                }
                if (range) {
                    if (pfo) { g_plan_copy_bytes += range; g_plan_kind_bytes[1] += range; }
                    memcpy(vp + d->off, (const void *)(uintptr_t)sb2->addr, range);
                }
                break;
            }
            default: break;
        }
        if (pfo) { pf_data_kind_ns[d->kind] += pf_now() - it0; pf_data_kind_n[d->kind]++; }
    }
    return 1;
}
// b465: refresh a plan variant from the bindings recorded at capture time (command-cache replay).  Mirrors
// plan_update_data's per-kind copy/skip paths without needing the live MlnLowerState; driver-constant blocks are
// left as captured (their storage-buffer bindings are part of the frozen plan structure).
static int plan_update_data_rec(MlnPlan *pl, uint8_t *vp, int v) {
    if (!pl->has_dyn) return 1;
    if (v < 0 || v >= MLN_PLAN_VARIANTS) return 0;
    uint32_t max_ubo = g_vk.props.limits.maxUniformBufferRange ? g_vk.props.limits.maxUniformBufferRange : 65536;
    uint32_t max_ssbo = g_vk.props.limits.maxStorageBufferRange ? g_vk.props.limits.maxStorageBufferRange : 134217728;
    for (uint32_t jj = 0; jj < pl->ndyn; jj++) {
        MlnPlanDesc *d = &pl->desc[pl->dyn[jj]];
        switch (d->kind) {
            case PK_UBO_CONST: {
                if (!d->src) return 0;
                const void *psrc = (const void *)(uintptr_t)d->src;
                uint64_t hh = plan_cached_hash(psrc, d->cap);
                if (!(d->sm_addr[v] == d->src && d->sm_range[v] == d->cap && d->sm_hash[v] == hh)) {
                    memcpy(vp + d->off, psrc, d->cap);
                    d->sm_addr[v] = d->src; d->sm_hash[v] = hh; d->sm_range[v] = d->cap;
                }
                break;
            }
            case PK_UBO_DRV:
                break;  // captured bytes stay in this plan's variant storage
            case PK_UBO_SLOT: {
                if (!d->rec_valid[v] || !d->rec_addr[v]) break;
                uint64_t uaddr = d->rec_addr[v];
                uint32_t range = d->rec_range[v];
                if (!range) break;
                if (range > max_ubo) range = max_ubo;
                if (range < 16) range = 16;
                if (range > d->cap) return 0;
                if (range >= 12288) {
                    const uint32_t head = 8192;
                    const uint32_t tsz = range - head;
                    const uint64_t taddr = uaddr + head;
                    const void *psrc = (const void *)(uintptr_t)uaddr;
                    const uint8_t *hp = (const uint8_t *)psrc;
                    uint64_t hh = 1469598103934665603ull;
                    uint64_t hep = 0; int hok = g_sm_epoch_on && plat_pages_token(uaddr, head, &hep);
                    if (hok) sm_rearm_note(uaddr, head);
                    uint64_t hpend = vk_pending_seq();
                    int hepskip = hok && d->head_addr[v] == uaddr && d->head_epoch[v] == hep && d->head_pend[v] != hpend;
                    if (hepskip) {
                        d->head_pend[v] = hpend;
                    } else {
                        for (uint32_t hi = 0; hi < head; hi += 8) {
                            uint64_t w; memcpy(&w, hp + hi, 8);
                            hh = (hh ^ w) * 1099511628211ull;
                        }
                        hh |= 1;
                        if (d->head_chk[v] != hh) {
                            memcpy(vp + d->off, psrc, head);
                            d->head_chk[v] = hh;
                        }
                        d->head_epoch[v] = hep; d->head_pend[v] = hpend; d->head_addr[v] = uaddr;
                    }
                    uint32_t ep = plan_tail_src_epoch(taddr, tsz);
                    if (ep && d->tail_addr[v] == taddr && d->tail_epoch[v] == ep) {
                    } else {
                        memcpy(vp + d->off + head, (const void *)(uintptr_t)taddr, tsz);
                        d->tail_addr[v] = ep ? taddr : 0;
                        d->tail_epoch[v] = ep;
                    }
                } else {
                    const void *psrc = (const void *)(uintptr_t)uaddr;
                    uint64_t sep = 0; int sep_ok = g_sm_epoch_on && plat_pages_token(uaddr, range, &sep);
                    if (sep_ok) sm_rearm_note(uaddr, range);
                    uint64_t spend = vk_pending_seq();
                    if (sep_ok && d->sm_addr[v] == uaddr && d->sm_range[v] == range &&
                        d->sm_epoch[v] == sep && d->sm_pend[v] != spend) {
                        d->sm_pend[v] = spend;
                    } else {
                        uint64_t hh = plan_cached_hash(psrc, range);
                        if (hh && d->sm_range[v] == range && d->sm_hash[v] == hh) {
                        } else {
                            if (!(plan_cmp_enabled() && memcmp(vp + d->off, psrc, range) == 0))
                                memcpy(vp + d->off, psrc, range);
                            if (hh) { d->sm_addr[v] = uaddr; d->sm_hash[v] = hh; d->sm_range[v] = range; }
                            else d->sm_addr[v] = 0;
                        }
                        d->sm_epoch[v] = sep; d->sm_pend[v] = spend;
                    }
                }
                break;
            }
            case PK_SSBO_SLOT: {
                if (!d->rec_valid[v] || !d->rec_addr[v] || !d->rec_range[v]) break;
                uint64_t saddr = d->rec_addr[v];
                uint32_t range = d->rec_range[v];
                if (range > max_ssbo) range = max_ssbo;
                if (range > d->cap) return 0;
                const void *psrc = (const void *)(uintptr_t)saddr;
                uint64_t hh = plan_cached_hash(psrc, range);
                if (hh && d->sm_range[v] == range && d->sm_hash[v] == hh) {
                } else {
                    memcpy(vp + d->off, psrc, range);
                    d->sm_addr[v] = saddr; d->sm_hash[v] = hh; d->sm_range[v] = range;
                }
                break;
            }
            default: break;
        }
    }
    return 1;
}
// Replay a cached plan.  Returns 1 when every set was handled; 0 lets the caller fall back to the old lowering path.
static int plan_replay(VkCommandBuffer cb, MlnPlan *pl, const MlnVkPipe *p, const MlnShaderPair *sp,
                       const MlnLowerState *st) {
    int pfo = pf_on();
    int v = g_plan_var;
    if (!pl->var[v].ready) {
        if (pl->bytes) {
            if (!plan_store_alloc(pl->bytes, &pl->var[v])) { g_plan_allocfail++; return 0; }
        } else {
            pl->var[v] = g_plan_novar;
        }
    }
    uint8_t *vp = pl->var[v].ptr;
    VkBuffer vbuf = pl->var[v].buf;
    uint64_t vbase = pl->var[v].base;
    uint64_t pdt0 = pfo ? pf_now() : 0;
    int data_ok;
    if (pl->has_dyn && g_plan_pending && pl->upd_seq[v] == g_plan_pending) {
        // b374: every draw in a submission lowers against the same guest snapshot; a plan replayed more than once
        // here sees identical source bytes, so copy its dynamic data at most once per submission.
        data_ok = 1;
        if (pfo) g_plan_same_skips++;
    } else {
        data_ok = !pl->has_dyn || plan_update_data(pl, sp, st, vp, pfo);
        if (data_ok && pl->has_dyn && g_plan_pending) pl->upd_seq[v] = g_plan_pending;
        if (data_ok && pl->has_dyn && g_mln_cc_capture) mln_cc_event_plan(pl);
        if (!data_ok && g_mln_cc_capture) CC_FAIL(3);
    }
    if (pfo) pf_plan_data_ns += pf_now() - pdt0;
    if (!data_ok) { g_plan_fail++; g_pf_data++; return 0; }
    if (v >= 0 && v < MLN_PLAN_VARIANTS && pl->uf_dirty[v]) {
        for (int s = 0; s < 4; s++) pl->sets[s].built[v] = 0;
        pl->uf_dirty[v] = 0;
    }
    uint64_t pbl0 = pfo ? pf_now() : 0;
    VkBuffer zb = VK_NULL_HANDLE, rb = VK_NULL_HANDLE;
    int zb_tried = 0, rb_tried = 0;
    VkDescriptorSet bind_ds[4];
    uint8_t bind_s[4];
    int nb = 0;
    uint32_t doffs[MLN_PLAN_MAX_DESC];
    uint32_t set_doff_off[4] = {0}, set_doff_cnt[4] = {0};
    uint32_t doff_tot = 0;
    for (int s = 0; s < 4; s++) {
        MlnPlanSet *ps = &pl->sets[s];
        if (!ps->cnt) continue;
        if (!ps->ds[v]) {
            VkDescriptorSet ns = plan_alloc_set(ps->layout);
            if (!ns) { g_plan_fail++; g_pf_alloc++; return 0; }
            ps->ds[v] = ns; ps->built[v] = 0; ps->h1[v] = ps->h2[v] = 0;
        }
        VkDescriptorSet ds = ps->ds[v];
        if (!ps->built[v]) {
            VkDescriptorBufferInfo binfo[MLN_SHADER_MAX_BINDS * 2];
            VkDescriptorImageInfo iinfo[MLN_SHADER_MAX_BINDS * 2];
            VkWriteDescriptorSet wr[MLN_SHADER_MAX_BINDS * 2];
            int nw = 0, bad = 0;
            for (uint32_t k = 0; k < ps->cnt && !bad; k++) {
                MlnPlanDesc *d = &pl->desc[ps->off + k];
                if (d->kind == PK_NONE) continue;
                if (d->kind == PK_IMG) {
                    iinfo[nw].sampler = d->sampler;
                    iinfo[nw].imageView = d->view;
                    iinfo[nw].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                    memset(&wr[nw], 0, sizeof wr[nw]);
                    wr[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    wr[nw].dstSet = ds; wr[nw].dstBinding = d->rb; wr[nw].descriptorCount = 1;
                    wr[nw].descriptorType = (VkDescriptorType)d->type;
                    wr[nw].pImageInfo = &iinfo[nw];
                    nw++;
                    continue;
                }
                VkSpan spn = {0};
                uint32_t range = 0;
                switch (d->kind) {
                    case PK_UBO_RSCALE:
                        if (!rb_tried) { rb = plan_rscale_buffer(); rb_tried = 1; }
                        spn.buf = rb; spn.off = 0; range = d->cap;
                        break;
                    case PK_UBO_ZERO:
                    case PK_SSBO_ZERO:
                        if (!zb_tried) { zb = plan_zero_buffer(); zb_tried = 1; }
                        spn.buf = zb; spn.off = 0; range = d->cap;
                        break;
                    case PK_UBO_CONST:
                    case PK_UBO_DRV:
                        if (!vp) { bad = 1; break; }
                        spn.buf = vbuf; spn.off = vbase + d->off; spn.ptr = vp + d->off;
                        range = d->cap;
                        break;
                    case PK_UBO_SLOT: {
                        int slot = st_slot(d->stg);
                        const MlnLowerBufBind *ub = &st->uni[slot][d->aux - 3];
                        if (ub->valid && ub->addr && d->cap) {
                            if (d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                                spn.buf = g_upool_buf[v]; spn.off = 0; range = d->cap;
                            } else if (g_uf_state > 0 && d->cap && d->cap <= UF_MAX_CAP) {
                                uint32_t rr = plan_ub_slot_range(sp, d, ub);
                                uint32_t uoff = 0;
                                if (!uf_get(v, (uint64_t)ub->addr, d->cap, rr, &uoff)) { bad = 1; break; }
                                d->uf_off[v] = uoff;
                                spn.buf = g_uf_buf[v]; spn.off = uoff; range = d->cap;
                            } else {
                                if (!vp) { bad = 1; break; }
                                spn.buf = vbuf; spn.off = vbase + d->off; spn.ptr = vp + d->off; range = d->cap;
                            }
                        } else {
                            if (!zb_tried) { zb = plan_zero_buffer(); zb_tried = 1; }
                            spn.buf = zb; spn.off = 0; range = d->zero_range;
                        }
                        break;
                    }
                    case PK_SSBO_SLOT: {
                        int slot = st_slot(d->stg);
                        const MlnLowerBufBind *sb2 = &st->ssbo[slot][d->aux];
                        if (sb2->valid && sb2->addr) {
                            if (!vp) { bad = 1; break; }
                            spn.buf = vbuf; spn.off = vbase + d->off; spn.ptr = vp + d->off;
                            range = d->cap;
                        } else {
                            if (!zb_tried) { zb = plan_zero_buffer(); zb_tried = 1; }
                            spn.buf = zb; spn.off = 0; range = d->zero_range;
                        }
                        break;
                    }
                    default: bad = 1; break;
                }
                if (bad) break;
                if (!spn.buf) { bad = 1; break; }
                desc_write_buf(&wr[nw], ds, d->rb, (VkDescriptorType)d->type, &binfo[nw], spn.buf, spn.off, range ? range : 16);
                nw++;
            }
            if (bad) { g_plan_fail++; g_pf_bad++; return 0; }
            uint64_t pfu0 = pfo ? pf_now() : 0;
            if (nw) vkUpdateDescriptorSets(g_vk.dev, nw, wr, 0, NULL);
            {
                static int pdy_log;
                if (pdy_log < 6 && ps->dyn_n) {
                    pdy_log++;
                    LOG("[mln] pdyndbg#%d set=%d cnt=%u nw=%d dyn_n=%u:", pdy_log, s, ps->cnt, nw, ps->dyn_n);
                    for (uint32_t k = 0; k < ps->dyn_n && k < 10; k++) {
                        MlnPlanDesc *d = &pl->desc[ps->dyn_idx[k]];
                        LOG(" [rb=%u kind=%u type=%u cap=%u aux=%u]", d->rb, d->kind, d->type, d->cap, d->aux);
                    }
                    LOG("\n");
                }
            }
            if (pfo) { pf_desc_upd_ns += pf_now() - pfu0; pf_descupd++; pf_descwrites += nw; }
            ps->built[v] = 1;
            g_plan_upd++;
        } else {
            g_plan_skip++;
        }
        if (ps->dyn_n) {
            set_doff_off[s] = doff_tot;
            for (uint32_t k = 0; k < ps->dyn_n; k++) {
                MlnPlanDesc *d = &pl->desc[ps->dyn_idx[k]];
                uint32_t off = 0;
                if (d->kind == PK_UBO_SLOT && d->cap) {
                    int slot = st_slot(d->stg);
                    const MlnLowerBufBind *ub = &st->uni[slot][d->aux - 3];
                    if (ub->valid && ub->addr) {
                        if (!plan_upool_get(v, ub->addr, d->cap, d->cap, &off)) {
                            g_plan_fail++; g_pf_pool++;
                            return 0;
                        }
                    }
                }
                if (doff_tot >= MLN_PLAN_MAX_DESC) { g_plan_fail++; g_pf_doff++; return 0; }
                doffs[doff_tot++] = off;
            }
            set_doff_cnt[s] = ps->dyn_n;
            {
                static int pdo_log;
                if (pdo_log < 6) {
                    pdo_log++;
                    LOG("[mln] pdoff#%d s=%d dyn_n=%u:", pdo_log, s, ps->dyn_n);
                    for (uint32_t k = 0; k < ps->dyn_n && k < 10; k++)
                        LOG(" %u", doffs[set_doff_off[s] + k]);
                    LOG("\n");
                }
            }
        }
        if (!ps->dyn_n && g_dsc.valid && g_dsc.dslayout == p->layout && g_dsc.ds_v[s] && g_dsc.ds[s] == ds) {
            g_dsc_skips[4]++;
        } else {
            bind_s[nb] = (uint8_t)s; bind_ds[nb] = ds; nb++;
        }
    }
    if (nb) {
        uint64_t pfb0 = pfo ? pf_now() : 0;
        for (int i = 0; i < nb; ) {
            int j = i + 1;
            while (j < nb && bind_s[j] == (uint8_t)(bind_s[j - 1] + 1)) j++;
            uint32_t dcnt = 0, first_off = 0;
            int got_off = 0;
            for (int k = i; k < j; k++) {
                if (set_doff_cnt[bind_s[k]]) {
                    if (!got_off) { first_off = set_doff_off[bind_s[k]]; got_off = 1; }
                    dcnt += set_doff_cnt[bind_s[k]];
                }
            }
            const uint32_t *po = dcnt ? &doffs[first_off] : NULL;
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, bind_s[i], (uint32_t)(j - i),
                                    &bind_ds[i], dcnt, po);
            i = j;
        }
        if (pfo) pf_desc_bind_ns += pf_now() - pfb0;
    }
    if (nb && g_dsc.valid) {
        if (g_dsc.dslayout != p->layout) { memset(g_dsc.ds_v, 0, sizeof g_dsc.ds_v); g_dsc.dslayout = p->layout; }
        for (int i = 0; i < nb; i++) { g_dsc.ds[bind_s[i]] = bind_ds[i]; g_dsc.ds_v[bind_s[i]] = 1; }
    }
    if (pfo) pf_plan_bindloop_ns += pf_now() - pbl0;
    return 1;
}
static int plan_try_bind(VkCommandBuffer cb, const MlnVkPipe *p, const MlnShaderPair *sp, const MlnLowerState *st) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_MLN_PLAN"); on = !(e && *e && atoi(e) == 0); }
    if (!on) return 0;
    upool_fix_ensure();
    if (!plan_upool_ensure()) { g_plan_bypass_setup++; return 0; }
    if (mln_push_on()) { g_plan_bypass_push++; return 0; }
    // b354: feedback draws are plan-cacheable too (the snapshot view is part of plan_struct_key)
    if (g_gmap_span.buf) { g_plan_bypass_gmap++; return 0; }
    if (g_gfast.buf) { g_plan_bypass_gfast++; return 0; }
    int total = 0;
    for (int s = 0; s < 4; s++) if (p->sets[s] && sp->desc_cnt[s]) total += sp->desc_cnt[s];
    if (!total || total > MLN_PLAN_MAX_DESC) { g_plan_bypass_desc++; return 0; }
    int pfo = pf_on();
    uint64_t pwt0 = pfo ? pf_now() : 0;
    plan_frame_sync();
    if (pfo) pf_plan_wait_ns += pf_now() - pwt0;
    uint64_t pkt0 = pfo ? pf_now() : 0;
    uint64_t skey;
    {
        // b369: bind_gen is now a narrow plan-structure generation (only valid/size/sig changes bump it), so
        // consecutive draws usually share the same struct key.  16-entry direct-mapped cache keyed by (p, sp).
        typedef struct { const MlnVkPipe *p; const MlnShaderPair *sp; uint64_t seq, gen, fbh, skey; int fbn; } PkMemo;
        static PkMemo mk_memo[16];
        static uint32_t mk_hits, mk_misses, mk_bad;
        static int mk_chk = -1;
        if (mk_chk < 0) mk_chk = getenv("LARECOMP_MLN_PKCHECK") != NULL;
        uint64_t fbh = 0;
        if (g_fb_n) {
            fbh = 0x9e3779b97f4a7c15ull;
            for (uint32_t k = 0; k < g_fb_n; k++) {
                fbh ^= (uint64_t)(uintptr_t)g_fb_src[k];
                fbh = fbh * 0x100000001b3ull + (uint64_t)(uintptr_t)g_fb_view[k];
            }
        }
        uint64_t seq = g_plan_pending;
        uint32_t mi = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u ^ ((uintptr_t)sp >> 4) * 2246822519u) & 15;
        PkMemo *me = &mk_memo[mi];
        if (me->seq == seq && me->p == p && me->sp == sp && me->gen == st->bind_gen && me->fbn == g_fb_n &&
            me->fbh == fbh) {
            skey = me->skey;
            if (mk_chk) {
                uint64_t real = plan_struct_key(p, sp, st);
                if (real != skey) {
                    if (mk_bad++ < 8) LOG("[mln] pkcheck MISMATCH hit=%llx real=%llx p=%p sp=%p gen=%llu\n",
                        (unsigned long long)skey, (unsigned long long)real, (void *)p, (void *)sp, (unsigned long long)st->bind_gen);
                    skey = real; me->skey = real;
                }
            }
            mk_hits++;
        } else {
            skey = plan_struct_key(p, sp, st);
            *me = (PkMemo){ p, sp, seq, st->bind_gen, fbh, skey, g_fb_n };
            mk_misses++;
        }
        g_pk_hits = mk_hits; g_pk_misses = mk_misses; g_pk_bad = mk_bad;
    }
    static int noocc = -1;
    if (noocc < 0) { const char *e = getenv("LARECOMP_MLN_PLANOCC"); noocc = e ? atoi(e) != 0 : 0; }
    uint32_t occ = noocc ? 0 : plan_occ_get(skey);
    if (occ == UINT32_MAX) { g_plan_bypass_occ++; return 0; }
    uint64_t key = plan_mix(skey, 0x9e3779b97f4a7c15ull * (occ + 1));
    MlnPlan *pl = plan_lookup(key, skey, occ, p, sp);
    if (pfo) pf_plan_key_ns += pf_now() - pkt0;
    if (pl) {
        g_plan_hits++;
    } else {
        g_plan_miss++;
        static int dbg = -1; static uint64_t dbg_seq; static uint32_t dbg_n;
        if (dbg < 0) dbg = getenv("LARECOMP_MLN_PLAN_DEBUG") != NULL;
        if (dbg) {
            if (dbg_seq != vk_pending_seq()) { dbg_seq = vk_pending_seq(); dbg_n = 0; }
            if (dbg_n++ < 4)
                LOG("[plan] miss skey=%llx occ=%u pipe=%llx lay=%llx s=%llx,%llx,%llx,%llx sp=%llx/%llx fl=%llx\n",
                    (unsigned long long)skey, occ, (unsigned long long)(uintptr_t)p->pipe,
                    (unsigned long long)(uintptr_t)p->layout, (unsigned long long)(uintptr_t)p->sets[0],
                    (unsigned long long)(uintptr_t)p->sets[1], (unsigned long long)(uintptr_t)p->sets[2],
                    (unsigned long long)(uintptr_t)p->sets[3], (unsigned long long)sp->vs_code,
                    (unsigned long long)sp->fs_code, (unsigned long long)sp->flags);
        }
        uint64_t pb0 = pfo ? pf_now() : 0;
        if (g_plans_n >= MLN_PLAN_MAX) { g_plan_admit_fail++; g_plan_need_reset = 1; g_plan_bypass_build++; return 0; }
        pl = plan_build(skey, occ, key, p, sp, st);
        if (!pl) { if (pfo) pf_plan_build_ns += pf_now() - pb0; g_plan_bypass_build++; return 0; }
        if (!plan_insert(pl)) { plan_free(pl); if (pfo) pf_plan_build_ns += pf_now() - pb0; g_plan_bypass_build++; return 0; }
        if (pfo) pf_plan_build_ns += pf_now() - pb0;
    }
    return plan_replay(cb, pl, p, sp, st);
}

static void vk_desc_bind(VkCommandBuffer cb, const MlnVkPipe *p, const MlnShaderPair *sp, const MlnLowerState *st) {
    int pfo = pf_on();
    uint64_t t0 = pfo ? pf_now() : 0;
    if (plan_try_bind(cb, p, sp, st)) {
        if (pfo) pf_desc_ns += pf_now() - t0;
        return;
    }
    uint64_t old0 = pfo ? pf_now() : 0;
    if (g_mln_cc_capture) CC_FAIL(4);  // generic descriptor path uses per-submission pools: not cacheable
    vk_desc_bind_inner(cb, p, sp, st);
    if (pfo) { uint64_t d = pf_now() - old0; pf_desc_old_ns += d; pf_desc_ns += d; }
}

// shader pair lookup with a small direct cache (program pointer + flags), so the mutex in mlnShaderPair is taken only
// on a new program / new flags combination
typedef struct MlnShPairCache {
    const MlnProgram *pr;
    const MlnShaderStage *vs, *fs;
    uint64_t flags;
    const MlnShaderPair *sp;
    uint64_t fs_key, vs_key;  // b283: passdbg_key() cached with the pair (was hashed 512B 4-6x per draw)
} MlnShPairCache;
// b360: 8-entry linear cache thrashed in the open world (pair lookup = 22 ms/frame under PERF: every miss
// re-hashed both shader code blocks and scanned the global pair list under its mutex).  Use a 4096-slot
// open-addressed cache keyed by program pointer + flags, plus a last-hit fast path for runs of the same program.
// b361: 256 slots / 4-way still missed 6% of draws in the open world; open addressing never evicts a live pair.
#define MLN_SPC_N 4096
static MlnShPairCache g_spc[MLN_SPC_N];
static uint32_t g_spc_used;
static const MlnShPairCache *g_spc_last;
static uint32_t g_spc_hits, g_spc_misses;
static inline uint32_t shpair_cache_idx(const MlnProgram *pr, uint64_t flags) {
    uint64_t x = (uint64_t)(uintptr_t)pr;
    x ^= x >> 17; x *= 0x9e3779b97f4a7c15ull; x ^= x >> 29;
    x ^= flags * 0x100000001b3ull;
    return (uint32_t)(x ^ (x >> 32)) & (MLN_SPC_N - 1);
}
static inline int shpair_cache_match(const MlnShPairCache *c, const MlnProgram *pr, const MlnShaderStage *vs,
                                     const MlnShaderStage *fs, uint64_t flags) {
    return c->sp && c->pr == pr && c->vs == vs && c->fs == fs && c->flags == flags &&
           c->vs->code_addr == vs->code_addr && c->fs->code_addr == fs->code_addr;
}

// b185: LARECOMP_MLN_WATCH_FK=<comma-separated 8-hex fs keys> diagnostic.
//   fkpair#N  = shader_pair_for() looked up/compiled a pair for a watched fs key (the game built a program with it)
//   fkwatch#N = a draw with a watched fs key actually reached vk_draw (first 8 + every 256th hit per key)
static uint32_t g_wfk[8];
static int g_wfk_n, g_wfk_init;
static uint32_t g_wfk_hits[8];
static int watch_fk_idx(uint32_t fk8) {
    if (!g_wfk_init) {
        g_wfk_init = 1;
        const char *e = getenv("LARECOMP_MLN_WATCH_FK");
        if (e && *e) {
            const char *p = e;
            while (*p && g_wfk_n < 8) {
                char *end = NULL;
                unsigned long v = strtoul(p, &end, 16);
                if (end == p) break;
                g_wfk[g_wfk_n++] = (uint32_t)v;
                p = end;
                while (*p == ',' || *p == ' ') p++;
            }
        }
    }
    for (int i = 0; i < g_wfk_n; i++)
        if (g_wfk[i] == fk8) return i;
    return -1;
}

int mlnVkWatchFkIdx(uint32_t fk8) { return watch_fk_idx(fk8); }  // b190: used by mln_shim_more.c prog_set_shaders (wkprog)

static const MlnShaderPair *shader_pair_for(const MlnProgram *pr, const MlnShaderStage *vs, const MlnShaderStage *fs,
                                            uint64_t flags, uint64_t *fs_key_out, uint64_t *vs_key_out) {
    if (g_spc_last && shpair_cache_match(g_spc_last, pr, vs, fs, flags)) {
        g_spc_hits++;
        if (fs_key_out) *fs_key_out = g_spc_last->fs_key;
        if (vs_key_out) *vs_key_out = g_spc_last->vs_key;
        return g_spc_last->sp;
    }
    uint32_t ci_ = shpair_cache_idx(pr, flags);
    MlnShPairCache *ce_ = NULL;
    int cache_room_ = g_spc_used < (MLN_SPC_N * 3) / 4;
    if (cache_room_) {
        for (int probe_ = 0; probe_ < 64; probe_++) {
            MlnShPairCache *c_ = &g_spc[(ci_ + (uint32_t)probe_) & (MLN_SPC_N - 1)];
            if (!c_->sp) { ce_ = c_; break; }
            if (shpair_cache_match(c_, pr, vs, fs, flags)) {
                g_spc_hits++;
                g_spc_last = c_;
                if (fs_key_out) *fs_key_out = c_->fs_key;
                if (vs_key_out) *vs_key_out = c_->vs_key;
                return c_->sp;
            }
        }
    }
    g_spc_misses++;
    uint64_t fskey_ = passdbg_key(fs->code_addr), vskey_ = passdbg_key(vs->code_addr);
    if (fs_key_out) *fs_key_out = fskey_;
    if (vs_key_out) *vs_key_out = vskey_;
    {
        static uint32_t g_wfk_pair_n[8];
        uint32_t fk8_ = (uint32_t)(fskey_ >> 32);
        int wi_ = watch_fk_idx(fk8_);
        if (wi_ >= 0 && g_wfk_pair_n[wi_] < 4) {
            g_wfk_pair_n[wi_]++;
            LOG("[mln] fkpair#%u fk=%08x vs=%08x flags=%llx\n", g_wfk_pair_n[wi_], fk8_,
                (uint32_t)(vskey_ >> 32), (unsigned long long)flags);
        }
    }
    const MlnShaderPair *sp = mlnShaderPair(vs->code_addr, vs->code_size ? (uint32_t)vs->code_size : 0x10000u, vs->const_size,
                                            vs->const_addr, vs->const_size, fs->code_addr,
                                            fs->code_size ? (uint32_t)fs->code_size : 0x10000u, fs->const_size, fs->const_addr,
                                            fs->const_size, flags);
    if (ce_ && sp) {
        ce_->pr = pr; ce_->vs = vs; ce_->fs = fs; ce_->flags = flags; ce_->sp = sp;
        ce_->fs_key = fskey_; ce_->vs_key = vskey_;
        g_spc_used++;
        g_spc_last = ce_;
    }
    return sp;
}

static int bi_off_mode(void) {  // b232: LARECOMP_MLN_BI_OFF=1 -> fold base_instance into instanced stream binding offset + firstInstance=0
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_BI_OFF"); v = (e && *e && e[0] != '0') ? 1 : 0; }
    return v;
}
static VkSpan vb_span_for(const MlnPipeKey *k, const MlnLowerDraw *d, const MlnLowerState *st, uint32_t s) {
    const MlnLowerVb *vb = &st->vb[s];
    if (!vb->bound || !vb->addr) return (VkSpan){0};
    // b358/b360: a bound vertex stream that no vertex attribute of the current pipeline reads does not need to be
    // snapshotted or bound; used mask and per-stream max attribute end are precomputed in build_pipe_key.
    if (k && s < MLN_MAX_VERTEX_STREAMS && !(k->stream_used_mask & (1u << s))) return (VkSpan){0};
    uint32_t stride = k ? k->stream_stride[s] : 0;
    uint64_t maxoff = (k && s < MLN_MAX_VERTEX_STREAMS) ? (uint64_t)k->stream_maxoff[s] : 0;
    uint64_t sz;
    if (d->indexed) {
        sz = vb->size ? vb->size : (maxoff + (uint64_t)(stride ? stride : 16) * 1024);
    } else {
        uint32_t ic = d->instance_count ? d->instance_count : 1;
        uint32_t div = k ? k->stream_divisor[s] : 0;
        uint64_t cnt = div ? (uint64_t)(bi_off_mode() ? d->base_instance : 0) + ic : (uint64_t)d->first_vertex + d->vertex_count;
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
// b202: LARECOMP_MLN_DUMPFS accepts a comma list (up to 8 keys), each with its own 6-dump budget; the total is capped
// at 48 dumps.  (One build / one capture can now cover mountains + ground + grass together.)
static uint64_t g_df_keys[8];
static int g_df_nkeys;
static int g_df_cnt[8];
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
        if (g_df_on) {
            const char *p = e;
            while (*p && g_df_nkeys < 8) {
                while (*p == ' ' || *p == ',' || *p == '+') p++;
                if (!*p) break;
                char *end = NULL;
                unsigned long long v = strtoull(p, &end, 16);
                if (end == p) break;
                g_df_keys[g_df_nkeys++] = (uint64_t)v;
                p = end;
            }
            if (g_df_nkeys > 0) g_df_key = g_df_keys[0];
        }
        const char *ce = getenv("LARECOMP_MLN_DF_FULL");  // b127
        if (ce && *ce) g_df_cap = (uint32_t)strtoul(ce, NULL, 0);
        if (g_df_cap < 1024) g_df_cap = 1024;
        if (g_df_cap > (64u << 20)) g_df_cap = 64u << 20;
    }
    if (!g_df_on) return;
    {   // b89: LARECOMP_MLN_DUMPFS_FROM=<g_frames>: only dump from that rendered frame on (skip the boot/warm-up hits)
        const char *fe = getenv("LARECOMP_MLN_DUMPFS_FROM");
        if (fe && *fe && (uint32_t)atoi(fe) > 0 && g_frames < (uint32_t)atoi(fe)) return;
    }
    {   // b233: compact line for EVERY matching draw: bi + instanced-stream w values at slot bi (the gate inputs a4.w/a5.w)
        int ki = -1;
        for (int j = 0; j < g_df_nkeys; j++) if ((uint32_t)(fskey >> 32) == (uint32_t)g_df_keys[j]) { ki = j; break; }
        if (ki >= 0) {
            float a4w = -1.f, a5w = -1.f, a5w0 = -1.f, cbt0 = -1.f, cbt1 = -1.f;
            if (st->uni[0][7].valid && st->uni[0][7].addr) {
                memcpy(&cbt0, (const void *)(uintptr_t)(st->uni[0][7].addr + 0x20u), 4);
                memcpy(&cbt1, (const void *)(uintptr_t)(st->uni[0][7].addr + 0x24u), 4);
            }
            if (st->vb[2].bound && st->vb[2].addr && st->vb[2].size >= 16u)
                memcpy(&a5w0, (const void *)(uintptr_t)(st->vb[2].addr + 12u), 4);
            if (st->vb[1].bound && st->vb[1].addr && (uint64_t)d->base_instance * 16u + 16u <= (uint64_t)st->vb[1].size)
                memcpy(&a4w, (const void *)(uintptr_t)(st->vb[1].addr + (uint64_t)d->base_instance * 16u + 12u), 4);
            if (st->vb[2].bound && st->vb[2].addr && (uint64_t)d->base_instance * 16u + 16u <= (uint64_t)st->vb[2].size)
                memcpy(&a5w, (const void *)(uintptr_t)(st->vb[2].addr + (uint64_t)d->base_instance * 16u + 12u), 4);
            LOG("[mln] dfskb key=%08x bi=%u a4w=%.2f a5w=%.2f a5w0=%.2f cbt0=%.2f cbt1=%.2f n=%u inst=%u vb2=%llx/%u vs=%llx\n", (uint32_t)(fskey >> 32), d->base_instance, a4w, a5w, a5w0, cbt0, cbt1,
                d->indexed ? d->index_count : d->vertex_count, d->instance_count, (unsigned long long)st->vb[2].addr, st->vb[2].size,
                (unsigned long long)sp->vs_code);
        }
    }
    {   // b202: match against the key list; 6 dumps per key, 48 total
        int ki = -1;
        for (int i = 0; i < g_df_nkeys; i++) if ((uint32_t)(fskey >> 32) == (uint32_t)g_df_keys[i]) { ki = i; break; }
        if (ki < 0 || g_df_cnt[ki] >= 32) return;
        if (g_df_n >= 64) return;
        g_df_cnt[ki]++;
    }
    g_df_n++;
    LOG("[mln] dfsk #%d key=%08x n=%u inst=%u it=%u fv=%u fi=%u bi=%u flags=%llx vs=%llx fs=%llx gmem=%x/%x cbsz0=%u/%u cbsz1=%u/%u vsc=%llx+%u fsc=%llx+%u vb0=%llx/%u/%u s0=%u\n",
        g_df_n, (uint32_t)(fskey >> 32), d->indexed ? d->index_count : d->vertex_count, d->instance_count, d->index_type, d->first_vertex,
        d->first_index, d->base_instance, sp->flags, (unsigned long long)sp->vs_code, (unsigned long long)sp->fs_code, sp->vs_gmemf,
        sp->fs_gmemf, sp->vs_cbuf_size[0], sp->fs_cbuf_size[0], sp->vs_cbuf_size[1], sp->fs_cbuf_size[1],
        (unsigned long long)sp->vs_const_addr, sp->vs_const_size, (unsigned long long)sp->fs_const_addr, sp->fs_const_size,
        (unsigned long long)st->vb[0].addr, st->vb[0].size, st->vb[0].stride, k ? k->stream_stride[0] : 0);
    // b202: the fixed-function state that the binding dump never showed: depth test/write/func, cull, blend, masks,
    // depth range, polygon offset, viewport/scissor, and the live pass (RT formats / depth format).
    LOG("[mln] dfsk pipe topo=%u primrst=%u poly=%u cull=%u ff=%u dt=%u dw=%u dfn=%u st=%u be=%x wm=%x,%x,%x,%x,%x,%x,%x,%x dr=%g..%g biasen=%x units=%g scale=%g clamp=%g\n",
        k ? k->topology : 0, k ? k->prim_restart : 0, k ? k->poly_mode : 0, k ? k->cull : 0, k ? k->front_face : 0,
        k ? k->depth_test : 0, k ? k->depth_write : 0, k ? k->depth_func : 0, k ? k->stencil_test : 0,
        k ? k->blend_enable_mask : 0, k ? k->write_mask[0] : 0, k ? k->write_mask[1] : 0, k ? k->write_mask[2] : 0,
        k ? k->write_mask[3] : 0, k ? k->write_mask[4] : 0, k ? k->write_mask[5] : 0, k ? k->write_mask[6] : 0,
        k ? k->write_mask[7] : 0, (double)st->depth_near, (double)st->depth_far, st->offset_enables,
        (double)st->offset_units, (double)st->offset_scale, (double)st->offset_clamp);
    LOG("[mln] dfsk rt %ux%u nc=%u cmask=%x dsf=%x cf=%x,%x,%x,%x,%x,%x,%x,%x dclamp=%u rdisc=%u atc=%u vp=%.3g,%.3g,%.3g,%.3g sc=%d,%d,%d,%d\n",
        g_ra_w, g_ra_h, g_ra_ncolor, g_ra_cmask, (unsigned)g_ra_dsf, (unsigned)g_ra_cf[0], (unsigned)g_ra_cf[1],
        (unsigned)g_ra_cf[2], (unsigned)g_ra_cf[3], (unsigned)g_ra_cf[4], (unsigned)g_ra_cf[5], (unsigned)g_ra_cf[6],
        (unsigned)g_ra_cf[7], k ? k->depth_clamp : 0, k ? k->raster_discard : 0, k ? k->alpha_to_coverage : 0,
        (double)st->vp_x, (double)st->vp_y, (double)st->vp_w, (double)st->vp_h, st->sc_x, st->sc_y, st->sc_w, st->sc_h);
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
    for (int s = 0; s < MLN_MAX_VERTEX_STREAMS; s++) {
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
    // b225: FS push constants (NVN fcb1: fog/scatter coefficients etc.) - vsconst was dumped, fsconst was only ever
    // visible by its address/size in the dfsk header (fsc=addr+size), never by value
    if (sp->fs_const_addr && sp->fs_const_size) {
        uint32_t nb = sp->fs_const_size < 256 ? sp->fs_const_size : 256;
        df_hex("fsconst", sp->fs_const_addr, nb);
    }
    if (st->uni[0][0].valid && st->uni[0][0].addr) df_hex("uni0_0(cb3)", st->uni[0][0].addr, st->uni[0][0].size);
    if (st->uni[1][0].valid && st->uni[1][0].addr) df_hex("uni1_0(cb3)", st->uni[1][0].addr, st->uni[1][0].size);
    if (st->uni[0][10].valid && st->uni[0][10].addr) df_hex("uni0_10(cb13)", st->uni[0][10].addr, 32);
    if (st->uni[1][1].valid && st->uni[1][1].addr) df_hex("uni1_1(cb4)", st->uni[1][1].addr, 16);
    if (st->uni[0][1].valid && st->uni[0][1].addr) df_hex("uni0_1(vs_cb4)", st->uni[0][1].addr, st->uni[0][1].size);
    // b127: remaining uniform blocks of both stages (VS cb5; FS cb5 / cb6 / cb7 - cb7 are 1ad85f81's material params)
    if (st->uni[0][2].valid && st->uni[0][2].addr) df_hex("uni0_2(cb5)", st->uni[0][2].addr, st->uni[0][2].size);
    if (st->uni[1][2].valid && st->uni[1][2].addr) df_hex("uni1_2(cb5)", st->uni[1][2].addr, st->uni[1][2].size);
    if (st->uni[1][3].valid && st->uni[1][3].addr) df_hex("uni1_3(cb6)", st->uni[1][3].addr, st->uni[1][3].size);
    if (st->uni[1][4].valid && st->uni[1][4].addr) df_hex("uni1_4(cb7)", st->uni[1][4].addr, st->uni[1][4].size);
    // b228: cb8/cb9 (VF/fragment projection+water constants) - needed to interpret 916ac5ca water VS r10 depth gate
    // b229: fix VS indices (cb8=uni[0][5], cb9=uni[0][6], cb10=uni[0][7]); b228 mistakenly used uni[0][8]/[9] (=cb11/cb12)
    if (st->uni[0][5].valid && st->uni[0][5].addr) df_hex("uni0_5(cb8)", st->uni[0][5].addr, st->uni[0][5].size);
    if (st->uni[1][5].valid && st->uni[1][5].addr) df_hex("uni1_5(cb8)", st->uni[1][5].addr, st->uni[1][5].size);
    if (st->uni[0][6].valid && st->uni[0][6].addr) df_hex("uni0_6(cb9)", st->uni[0][6].addr, st->uni[0][6].size);
    if (st->uni[1][6].valid && st->uni[1][6].addr) df_hex("uni1_6(cb9)", st->uni[1][6].addr, st->uni[1][6].size < 2048 ? st->uni[1][6].size : 2048);
    if (st->uni[0][7].valid && st->uni[0][7].addr) df_hex("uni0_7(cb10)", st->uni[0][7].addr, st->uni[0][7].size);
    if (st->uni[0][15].valid && st->uni[0][15].addr) df_hex("uni0_15(cb15)", st->uni[0][15].addr, st->uni[0][15].size);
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
        const MlnSampler *sm2 = tbb->sampler;
        LOG("[mln] dfsk fstex[%d] handle=%x fmt=%x %dx%d L%d D%d lay=%d tgt=%u flags=%x addr=%llx has_view=%u v{sm=%x lv=%d..%d ly=%d..%d fmt=%x swz=%u,%u,%u,%u} smp{%s mf=%u/%u mip=%u wrap=%u,%u,%u lod=%g..%g bias=%g aniso=%g cmp=%u}\n",
            tq, tbb->handle, mt2->format, (int)mt2->width, (int)mt2->height, (int)mt2->levels, (int)mt2->depth,
            (int)mt2->layers, (unsigned)mt2->target, mt2->flags, (unsigned long long)mt2->storage_addr, tbb->has_view,
            tbb->view.setmask, tbb->view.level_min, tbb->view.level_max, tbb->view.layer_min, tbb->view.layer_max,
            tbb->view.format, tbb->view.swizzle[0], tbb->view.swizzle[1], tbb->view.swizzle[2], tbb->view.swizzle[3],
            sm2 ? "s" : "-", sm2 ? sm2->min_filter : 0u, sm2 ? sm2->mag_filter : 0u, sm2 ? sm2->mipmap_filter : 0u,
            sm2 ? sm2->wrap_s : 0u, sm2 ? sm2->wrap_t : 0u, sm2 ? sm2->wrap_r : 0u,
            sm2 ? (double)sm2->lod_min : 0.0, sm2 ? (double)sm2->lod_max : 0.0, sm2 ? (double)sm2->lod_bias : 0.0,
            sm2 ? (double)sm2->max_aniso : 0.0, sm2 ? sm2->compare : 0u);
    }
    for (uint32_t tq = 0; tq < sp->fs_ntex && tq < 8; tq++)
        LOG("[mln] dfsk fstexsrc[%u] slot=%u bindless=%u type=%u cbuf=%u off=%x\n", tq, (unsigned)sp->fs_tex[tq].slot,
            (unsigned)sp->fs_tex[tq].bindless, (unsigned)sp->fs_tex[tq].type, (unsigned)sp->fs_tex[tq].cbuf, sp->fs_tex[tq].off);
    // b225: the fstex[0..7] dump above only covers NVN slots 0..7, but programs bind sparse slots (fog/scatter 4 draws:
    // t0..t5 -> slots 12,1,10,13,9,14 per fstexsrc) so the textures they really sample were never shown.  Dump the bind
    // for each unit the program references (fs_tex[tq].slot -> st->tex[1][slot]).
    for (uint32_t tq = 0; tq < sp->fs_ntex && tq < 8; tq++) {
        uint32_t sl = sp->fs_tex[tq].slot;
        if (sl >= MLN_LOWER_TEX_SLOTS) continue;
        const MlnLowerTexBind *tbu = &st->tex[1][sl];
        if (!tbu->valid || !tbu->texture) continue;
        const MlnTexture *mt3 = tbu->texture;
        const MlnSampler *sm3 = tbu->sampler;
        LOG("[mln] dfsk fstex_u[%u] slot=%u handle=%x fmt=%x %dx%d L%d D%d lay=%d tgt=%u flags=%x addr=%llx has_view=%u v{sm=%x lv=%d..%d ly=%d..%d fmt=%x swz=%u,%u,%u,%u} smp{%s mf=%u/%u mip=%u wrap=%u,%u,%u lod=%g..%g bias=%g aniso=%g cmp=%u}\n",
            tq, sl, tbu->handle, mt3->format, (int)mt3->width, (int)mt3->height, (int)mt3->levels, (int)mt3->depth,
            (int)mt3->layers, (unsigned)mt3->target, mt3->flags, (unsigned long long)mt3->storage_addr, tbu->has_view,
            tbu->view.setmask, tbu->view.level_min, tbu->view.level_max, tbu->view.layer_min, tbu->view.layer_max,
            tbu->view.format, tbu->view.swizzle[0], tbu->view.swizzle[1], tbu->view.swizzle[2], tbu->view.swizzle[3],
            sm3 ? "s" : "-", sm3 ? sm3->min_filter : 0u, sm3 ? sm3->mag_filter : 0u, sm3 ? sm3->mipmap_filter : 0u,
            sm3 ? sm3->wrap_s : 0u, sm3 ? sm3->wrap_t : 0u, sm3 ? sm3->wrap_r : 0u,
            sm3 ? (double)sm3->lod_min : 0.0, sm3 ? (double)sm3->lod_max : 0.0, sm3 ? (double)sm3->lod_bias : 0.0,
            sm3 ? (double)sm3->max_aniso : 0.0, sm3 ? sm3->compare : 0u);
    }
    // b201: vertex-stage texture units (the grass VS samples a 320x64 R16 table that the FS-only dump never showed)
    for (int tq = 0; tq < 8; tq++) {
        const MlnLowerTexBind *tvb = &st->tex[0][tq];
        if (!tvb->valid || !tvb->texture) continue;
        const MlnTexture *mtv = tvb->texture;
        LOG("[mln] dfsk vstex[%d] handle=%x fmt=%x %dx%d L%d D%d lay=%d tgt=%u has_view=%u v{sm=%x lv=%d..%d ly=%d..%d fmt=%x swz=%u,%u,%u,%u} flags=%x addr=%llx\n", tq, tvb->handle,
            mtv->format, (int)mtv->width, (int)mtv->height, (int)mtv->levels, (int)mtv->depth, (int)mtv->layers,
            (unsigned)mtv->target, tvb->has_view, tvb->view.setmask, tvb->view.level_min, tvb->view.level_max,
            tvb->view.layer_min, tvb->view.layer_max, tvb->view.format, tvb->view.swizzle[0], tvb->view.swizzle[1],
            tvb->view.swizzle[2], tvb->view.swizzle[3], mtv->flags, (unsigned long long)mtv->storage_addr);
        if (tq == 0 && mtv->storage_addr) {
            uint32_t nb = mtv->storage_size < 512 ? mtv->storage_size : 512;
            if (nb) df_hex("vstex0", mtv->storage_addr, nb);
        }
    }
    for (uint32_t tq = 0; tq < sp->vs_ntex && tq < 8; tq++)
        LOG("[mln] dfsk vstexsrc[%u] slot=%u bindless=%u type=%u cbuf=%u off=%x\n", tq, (unsigned)sp->vs_tex[tq].slot,
            (unsigned)sp->vs_tex[tq].bindless, (unsigned)sp->vs_tex[tq].type, (unsigned)sp->vs_tex[tq].cbuf, sp->vs_tex[tq].off);
    // b225: same used-slot dump for the vertex stage (vstex[0..7] has the same slot>7 blind spot)
    for (uint32_t tq = 0; tq < sp->vs_ntex && tq < 8; tq++) {
        uint32_t sl = sp->vs_tex[tq].slot;
        if (sl >= MLN_LOWER_TEX_SLOTS) continue;
        const MlnLowerTexBind *tvu = &st->tex[0][sl];
        if (!tvu->valid || !tvu->texture) continue;
        const MlnTexture *mtv2 = tvu->texture;
        const MlnSampler *smv = tvu->sampler;
        LOG("[mln] dfsk vstex_u[%u] slot=%u handle=%x fmt=%x %dx%d L%d D%d lay=%d tgt=%u flags=%x addr=%llx has_view=%u v{sm=%x lv=%d..%d ly=%d..%d fmt=%x swz=%u,%u,%u,%u} smp{%s mf=%u/%u mip=%u wrap=%u,%u,%u lod=%g..%g bias=%g aniso=%g cmp=%u}\n",
            tq, sl, tvu->handle, mtv2->format, (int)mtv2->width, (int)mtv2->height, (int)mtv2->levels, (int)mtv2->depth,
            (int)mtv2->layers, (unsigned)mtv2->target, mtv2->flags, (unsigned long long)mtv2->storage_addr, tvu->has_view,
            tvu->view.setmask, tvu->view.level_min, tvu->view.level_max, tvu->view.layer_min, tvu->view.layer_max,
            tvu->view.format, tvu->view.swizzle[0], tvu->view.swizzle[1], tvu->view.swizzle[2], tvu->view.swizzle[3],
            smv ? "s" : "-", smv ? smv->min_filter : 0u, smv ? smv->mag_filter : 0u, smv ? smv->mipmap_filter : 0u,
            smv ? smv->wrap_s : 0u, smv ? smv->wrap_t : 0u, smv ? smv->wrap_r : 0u,
            smv ? (double)smv->lod_min : 0.0, smv ? (double)smv->lod_max : 0.0, smv ? (double)smv->lod_bias : 0.0,
            smv ? (double)smv->max_aniso : 0.0, smv ? smv->compare : 0u);
    }
}

// b202: draw-side A/B for chosen FS keys (one capture can try several toggles; each run is one config):
//   LARECOMP_MLN_FORCE_FK=<hex,...>  LARECOMP_MLN_FORCE_FLAGS=nodepth,always,nocull,nobias,nowrite
//     nodepth: depth test off; always: depth test on + compare ALWAYS; nocull: cull none; nobias: depth bias off;
//     nowrite: depth write off.  Changed keys get a salted hash so they build their own pipelines.
static int g_force_init = -1;
static uint32_t g_force_fk[8];
static int g_force_nfk, g_force_flags;
static int g_force_nlog;

static int g_cswb_npend;  // b175: pending async compute write-backs (slots defined in the compute block below)
static void cswb_drain(void);  // b175: apply finished compute write-backs to the guest heap
static uint32_t g_pd_skipdraws;  // b218: draws dropped by passdbg skipfs (cumulative; printed in the present line block)
static uint32_t g_pd_attdraws;   // b218: draws re-piped by passdbg attctl (cumulative)

// b325: pre-draw upload check only looks at texture slots this shader pair actually references.
static int texbind_needs_upload(const MlnLowerTexBind *tb2) {
    if (!tb2->valid || !tb2->texture) return 0;
    MlnTexture *tx2 = tb2->texture;
    if (!tx2->storage_addr || tx2->width <= 0 || tx2->height <= 0) return 0;
    MlnVkTex *vt2 = NULL;
    int fi2 = vk_tex_find_fast(tx2);
    if (fi2 >= 0) vt2 = &g_tex[fi2];
    if (vt2 && !mln_tex_needs_upload(vt2)) return 0;
    VkFormat vf2 = vk_format(tx2->format);
    if (vf2 == VK_FORMAT_UNDEFINED || vf_is_depth(vf2)) return 0;
    return 1;
}
static int draw_needs_preupload(const MlnLowerState *st, const MlnShaderPair *sp) {
    int full = 0;
    for (int s2 = 0; s2 < 2 && !full; s2++) {
        const MlnShaderTexSrc *tx = s2 ? sp->fs_tex : sp->vs_tex;
        uint32_t nt = s2 ? sp->fs_ntex : sp->vs_ntex;
        for (uint32_t i = 0; i < nt && i < MLN_SHADER_MAX_TEX; i++)
            if (tx[i].bindless || tx[i].slot == 0xffff || tx[i].slot >= MLN_LOWER_TEX_SLOTS) { full = 1; break; }
    }
    if (full) {
        for (int s2 = 0; s2 < 2; s2++)
            for (int q2 = 0; q2 < MLN_LOWER_TEX_SLOTS; q2++)
                if (texbind_needs_upload(&st->tex[s2][q2])) return 1;
        return 0;
    }
    for (int s2 = 0; s2 < 2; s2++) {
        const MlnShaderTexSrc *tx = s2 ? sp->fs_tex : sp->vs_tex;
        uint32_t nt = s2 ? sp->fs_ntex : sp->vs_ntex;
        for (uint32_t i = 0; i < nt && i < MLN_SHADER_MAX_TEX; i++) {
            uint32_t sl = tx[i].slot;
            if (sl >= MLN_LOWER_TEX_SLOTS) continue;
            if (texbind_needs_upload(&st->tex[0][sl]) || texbind_needs_upload(&st->tex[1][sl])) return 1;
        }
    }
    return 0;
}

static void vk_draw_inner(void *u, const MlnLowerDraw *d, const MlnLowerState *st) {
    (void)u;
    g_hook_draw++;
    if (g_scope_close_pending) vk_scope_close_flush();
    int pfo = pf_on();
    if (pfo) pf_draws++;
    uint64_t pfht = pfo ? pf_now() : 0;
    if (g_cswb_npend) cswb_drain();  // b175: the heap has a previous submission's compute results before snapshots are taken
    int dskip = draw_sel_skip();  // b68: per-frame draw-index bisect (see draw_sel_skip)
    draw_log_hook(d, st);         // b69: LARECOMP_MLN_DRAWLOG diagnostics (see draw_log_hook)
    if (pfo) pf_head_ns += pf_now() - pfht;
    if (!vk_on() || !have_device() || !d || !d->key || !st || !st->program) { MISS(MS_DRAW_CTX); return; }
    if (!vk_rendering_active()) { MISS(MS_DRAW_NOREND); return; }
    g_bar_pending = 0;  // pending guest barriers were flushed before the pass began; none belong inside it
    g_fb_n = 0;  // b289: feedback snapshots are per draw (vk_feedback_prepare fills them late)
    const MlnProgram *pr = st->program;
    const MlnShaderStage *vs = NULL, *fs = NULL;
    for (int i = 0; i < MLN_MAX_SHADER_STAGES; i++) {
        if (!(pr->stage_mask & (1u << i))) continue;
        if (pr->stages[i].stage == 0) vs = &pr->stages[i];
        else if (pr->stages[i].stage == 1) fs = &pr->stages[i];
    }
    if (!vs || !fs || !vs->code_addr || !fs->code_addr) { MISS(MS_DRAW_NOSHD); return; }
    const MlnPipeKey *k = d->key;
    uint64_t flags = 0;
    if (mlnShimWindowOrigin() == 0) flags |= 1;
    if (mlnShimDepthMode() == 0) flags |= 2;
    uint32_t na = k->attrib_count < 16 ? k->attrib_count : 16;
    for (uint32_t i = 0; i < na; i++) flags |= (uint64_t)attr_kind(k->attrib_format[i]) << (8 + 2 * i);
    uint64_t pfp = pfo ? pf_now() : 0;
    uint64_t fskey = 0, vskey = 0;
    const MlnShaderPair *sp = shader_pair_for(pr, vs, fs, flags, &fskey, &vskey);
    if (pfo) pf_pair_ns += pf_now() - pfp;
    {   // b215/b325: sampled texture not uploaded yet must upload before the draw; only check shader-referenced slots
        uint64_t pft = pfo ? pf_now() : 0;
        if (draw_needs_preupload(st, sp)) vk_pass_break_for_upload(st);
        if (pfo) pf_preup_ns += pf_now() - pft;
        if (!vk_rendering_active()) { MISS(MS_DRAW_NOREND); return; }
    }
    uint32_t fk8_ = (uint32_t)(fskey >> 32), vk8_ = (uint32_t)(vskey >> 32);
    uint64_t pfm = pfo ? pf_now() : 0;
    {   // b185: watched-fs diagnostic (LARECOMP_MLN_WATCH_FK)
        int wi_ = watch_fk_idx(fk8_);
        if (wi_ >= 0) {
            uint32_t n_ = ++g_wfk_hits[wi_];
            if (n_ <= 8 || (n_ & 255u) == 0)
                LOG("[mln] fkwatch#%u fk=%08x vs=%08x n=%u inst=%u idx=%d vp=%g,%g,%g,%g\n", n_, fk8_, vk8_,
                    d->indexed ? d->index_count : d->vertex_count,
                    d->instance_count, d->indexed, (double)st->vp_x, (double)st->vp_y, (double)st->vp_w, (double)st->vp_h);
        }
    }
    MlnPipeKey fkk;
    int force_hit = 0;
    if (g_force_init < 0) {
        g_force_init = 0;
        const char *fk = getenv("LARECOMP_MLN_FORCE_FK");
        const char *ff = getenv("LARECOMP_MLN_FORCE_FLAGS");
        if (fk && *fk) {
            const char *p = fk;
            while (*p && g_force_nfk < 8) {
                while (*p == ' ' || *p == ',' || *p == '+') p++;
                if (!*p) break;
                char *end = NULL;
                unsigned long long v = strtoull(p, &end, 16);
                if (end == p) break;
                g_force_fk[g_force_nfk++] = (uint32_t)v;
                p = end;
            }
            if (ff) {
                if (strstr(ff, "nodepth")) g_force_flags |= 1;
                if (strstr(ff, "always")) g_force_flags |= 2;
                if (strstr(ff, "nocull")) g_force_flags |= 4;
                if (strstr(ff, "nobias")) g_force_flags |= 8;
                if (strstr(ff, "nowrite")) g_force_flags |= 16;
            }
            if (g_force_nfk) LOG("[mln] force on: fk0=%08x n=%d flags=%x\n", g_force_fk[0], g_force_nfk, g_force_flags);
        }
    }
    if (g_force_nfk) {
        uint32_t fk8f = fk8_;
        for (int i = 0; i < g_force_nfk; i++) if (g_force_fk[i] == fk8f) {
            fkk = *k;
            if (g_force_flags & 1) fkk.depth_test = 0;
            if (g_force_flags & 2) { fkk.depth_test = 1; fkk.depth_func = 0; }  // nvn_compare_fn(0) = ALWAYS
            if (g_force_flags & 4) fkk.cull = 0;
            if (g_force_flags & 16) fkk.depth_write = 0;
            fkk.hash ^= 0xF0F0F0F0F0F0F0F1ull ^ ((uint64_t)g_force_flags << 40);
            k = &fkk;
            force_hit = 1;
            if (g_force_nlog++ < 12)
                LOG("[mln] force#%d fk=%08x flags=%x dt=%u dw=%u dfn=%u cull=%u\n", g_force_nlog, fk8f, g_force_flags,
                    fkk.depth_test, fkk.depth_write, fkk.depth_func, fkk.cull);
            break;
        }
    }
    if (g_ra_w == 256 && g_ra_h == 256) {  // b202: the 256x256 height-tile passes (2 of 8 tiles came back all zero)
        static int d256_n;
        if (d256_n < 64) {
            d256_n++;
            LOG("[mln] d256 #%d fk=%08x/%08x n=%u inst=%u idx=%d vp=%g,%g,%g,%g sc=%d,%d,%d,%d cf=%x,%x,%x,%x dsf=%x\n",
                d256_n, fk8_, vk8_,
                d->indexed ? d->index_count : d->vertex_count, d->instance_count, d->indexed, (double)st->vp_x,
                (double)st->vp_y, (double)st->vp_w, (double)st->vp_h, st->sc_x, st->sc_y, st->sc_w, st->sc_h,
                (unsigned)g_ra_cf[0], (unsigned)g_ra_cf[1], (unsigned)g_ra_cf[2], (unsigned)g_ra_cf[3], (unsigned)g_ra_dsf);
        }
    }
    if ((g_ra_w == 256 && g_ra_h == 256) || (g_ra_w == 1024 && g_ra_h == 1024) ||
        fk8_ == 0xa8b1eda6u) {  // b211..b215 (LARECOMP_MLN_HTD=1): height-tile passes (256, the 1024x1024 scaler, any a8b1eda6), RT guest address,
        static int htd_on = -1;            // cb3 UBO contents, t0 binding, blend/write-mask.  b213: A line for every 256x256
        if (htd_on < 0) { const char *e = getenv("LARECOMP_MLN_HTD"); htd_on = e && *e && strcmp(e, "0") != 0; }
        if (htd_on) {                      // pass (throttled per (rt,fk)), B/C detail for the tile / pool / S rts
            uint32_t fs8 = fk8_, vs8 = vk8_;
            uint64_t rt = g_ra_addr0;
            int istile = rt >= 0x365433000ull && rt <= 0x365533000ull;
            int ispool = rt >= 0x35b000000ull && rt < 0x35d400000ull;
            int hit = istile || ispool || rt == 0x3dc247000ull || fs8 == 0xa8b1eda6u;
            static struct { uint64_t rt; uint32_t fs8; uint32_t n; } htd_seen[128];
            static int htd_nseen, htd_grp, htd_lines, htd_id;
            int hk;
            for (hk = 0; hk < htd_nseen; hk++) if (htd_seen[hk].rt == rt && htd_seen[hk].fs8 == fs8) break;
            if (hk == htd_nseen) {
                // (evict the oldest entry when full: replace slot 0)
                if (htd_nseen < 128) htd_seen[htd_nseen++] = (typeof(htd_seen[0])){rt, fs8, 0};
                else { hk = 0; htd_seen[0] = (typeof(htd_seen[0])){rt, fs8, 0}; }
            }
            uint32_t cnt = ++htd_seen[hk].n;
            int detail = hit && cnt <= 6 && htd_grp < 640;
            if (detail) htd_grp++;
            if ((detail || cnt <= 2 || (cnt % 300) == 0) && htd_lines < 5000) {
                htd_lines++;
                htd_id++;
                LOG("[mln] htd#%d A rt=%llx P=%ux%u vkf=%x cm=%x dsf=%x fk=%08x/%08x n=%u inst=%u it=%u vo=%d vp=%g,%g,%g,%g sc=%d,%d,%d,%d bem=%x bl=%u,%u,%u,%u,%u,%u wm=%x dw=%u dt=%u dfn=%u cull=%u\n",
                    htd_id, (unsigned long long)rt, g_ra_w, g_ra_h, (unsigned)g_ra_cf[0], g_ra_cmask, (unsigned)g_ra_dsf, fs8, vs8,
                    d->indexed ? d->index_count : d->vertex_count, d->instance_count, (unsigned)d->index_type, d->vertex_offset,
                    (double)st->vp_x, (double)st->vp_y, (double)st->vp_w, (double)st->vp_h, st->sc_x, st->sc_y, st->sc_w,
                    st->sc_h, (unsigned)k->blend_enable_mask, (unsigned)k->blend[0].src_c, (unsigned)k->blend[0].dst_c,
                    (unsigned)k->blend[0].src_a, (unsigned)k->blend[0].dst_a, (unsigned)k->blend[0].op_c,
                    (unsigned)k->blend[0].op_a, (unsigned)k->write_mask[0], (unsigned)k->depth_write, (unsigned)k->depth_test,
                    (unsigned)k->depth_func, (unsigned)k->cull);
                if (detail) {
                    for (int s = 0; s < 2; s++) {
                        const MlnLowerBufBind *u = &st->uni[s][0];
                        uint32_t v[16] = {0};
                        if (u->valid && u->addr) memcpy(v, (const void *)(uintptr_t)u->addr, u->size < sizeof v ? u->size : sizeof v);
                        LOG("[mln] htd#%d B s%d cb3=%llx sz=%u v=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
                            htd_id, s, (unsigned long long)(u->valid ? u->addr : 0), u->size, v[0], v[1], v[2], v[3], v[4],
                            v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
                    }
                    for (int s = 0; s < 2; s++) {
                        const MlnLowerTexBind *tb = &st->tex[s][0];
                        if (tb->valid && tb->texture) {
                            const MlnTexture *mt = tb->texture;
                            const MlnVkTex *tvx = vk_tex_get(tb->texture);
                            LOG("[mln] htd#%d C s%d t0 h=%x f=%x %dx%d L%d D%d lay=%d tgt=%u addr=%llx hv=%u v{sm=%x lv=%d..%d ly=%d..%d fmt=%x} tv{hc=%u lin=%u go=%u wgen=%u upb=%llu hash=%016llx}\n",
                                htd_id, s, tb->handle, mt->format, (int)mt->width, (int)mt->height, (int)mt->levels,
                                (int)mt->depth, (int)mt->layers, (unsigned)mt->target, (unsigned long long)mt->storage_addr,
                                tb->has_view, tb->view.setmask, tb->view.level_min, tb->view.level_max, tb->view.layer_min,
                                tb->view.layer_max, tb->view.format,
                                tvx ? tvx->has_content : 0u, tvx ? tvx->linear_up : 0u, tvx ? tvx->gpu_owned : 0u,
                                tvx ? tvx->wgen : 0u, (unsigned long long)(tvx ? tvx->upload_bytes : 0),
                                (unsigned long long)(tvx ? tvx->data_hash : 0));
                        }
                    }
                }
            }
        }
    }
    VDBG("draw n=%u inst=%u idx=%d hash=%llx prog=%p attribs=%u\n", d->indexed ? d->index_count : d->vertex_count,
         d->instance_count, d->indexed, (unsigned long long)d->pipe_hash, (void *)pr, k->attrib_count);
    if (pfo) pf_mid_ns += pf_now() - pfm;
    uint64_t pfm2 = pfo ? pf_now() : 0;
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
    // b299 DEBUG: LARECOMP_MLN_SKIPVS=<vs8[,vs8...]> - skip draws whose VS key prefix matches
    {
        static int sv_init, sv_n; static uint32_t sv_k[16];
        if (!sv_init) { sv_init = 1; const char *e = getenv("LARECOMP_MLN_SKIPVS"); if (e && *e) { char tmp[256]; snprintf(tmp, sizeof tmp, "%s", e);
            for (char *p = tmp; p && *p && sv_n < 16;) { char *c = strchr(p, ','); if (c) *c = 0; if (*p) sv_k[sv_n++] = (uint32_t)strtoul(p, NULL, 16); p = c ? c + 1 : NULL; } } }
        if (sv_n) for (int i = 0; i < sv_n; i++) if ((uint32_t)(vskey >> 32) == sv_k[i]) { g_pd_skipdraws++; return; }
    }
    if (!g_wb_scope_vs && !g_wb_scope_fs) {  // b201: first draw of the open pass (which shader wrote an eligible target)
        g_wb_scope_vs = vskey;
        g_wb_scope_fs = fskey;
        g_wb_scope_vp[0] = st->vp_x; g_wb_scope_vp[1] = st->vp_y; g_wb_scope_vp[2] = st->vp_w; g_wb_scope_vp[3] = st->vp_h;
        g_wb_scope_sc[0] = st->sc_x; g_wb_scope_sc[1] = st->sc_y; g_wb_scope_sc[2] = st->sc_w; g_wb_scope_sc[3] = st->sc_h;
    }
    // pass debugger (passdbg.c): record the draw into an armed frame's passdump, skipfs / attctl (hot reload)
    MlnPipeKey pd_kk;
    if (passdbg_watch()) {
        uint64_t pd_vs = vskey;
        uint64_t pd_fs = fskey;
        if (passdbg_armed()) {
            PassdbgGeom pd_g = {st->vp_x, st->vp_y, st->vp_w, st->vp_h, st->sc_x, st->sc_y, st->sc_w, st->sc_h, g_ra_w,
                                g_ra_h};
            passdbg_draw(pd_vs, pd_fs, k->blend_enable_mask,
                         (uint32_t)k->write_mask[0] | ((uint32_t)k->write_mask[1] << 4) | ((uint32_t)k->write_mask[2] << 8) |
                             ((uint32_t)k->write_mask[3] << 12),
                         d->indexed ? d->index_count : d->vertex_count, &pd_g);
        }
        if (passdbg_skip_fs(pd_fs)) { g_pd_skipdraws++; return; }  // skipfs: this fragment shader's draws are not drawn (b218: counted)
        uint32_t pd_am = passdbg_att_mask(pd_fs);  // attctl: colour attachments not written (own pipeline variant)
        if (pd_am) {
            g_pd_attdraws++;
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
        if (g_pdfsel_on && fk8_ == g_pdfsel_fs8) g_curpass_pdfsel_hit = 1;  // b274
        if (g_ffs_on) for (int j_ = 0; j_ < g_ffs_n; j_++) if (fk8_ == g_ffs_fs8[j_]) { g_ffs_hit = 1; break; } // b297 list
        uint32_t h_ = (fk8_ * 2654435761u) >> 16;
        int hit_ = 0;
        for (uint32_t j_ = 0; j_ < 8; j_++) {
            uint32_t s_ = g_fk_seen[(h_ + j_) & 65535u];
            if (s_ == fk8_) { hit_ = 1; break; }
            if (!s_) { g_fk_seen[(h_ + j_) & 65535u] = fk8_; break; }
        }
        if (!hit_) {
            g_fknew_n++;
            LOG("[mln] fknew#%u fk=%08x vk=%08x P=%ux%u vp=%g,%g,%g,%g nc=%u cm=%x n=%u\n", g_fknew_n, fk8_, vk8_,
                g_ra_w, g_ra_h, (double)st->vp_x, (double)st->vp_y, (double)st->vp_w, (double)st->vp_h, g_ra_ncolor, g_ra_cmask,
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
    if (!vk_feedback_prepare(st, fk8_)) return;  // b289: color-feedback snapshot + pass re-begin before binding
    VkCommandBuffer cb = vk_cmd();
    if (pfo) pf_mid2_ns += pf_now() - pfm2;
    uint64_t pft = pfo ? pf_now() : 0;
    if (g_dsc.valid && g_dsc.pipe == p->pipe) g_dsc_skips[0]++;
    else { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe); if (g_dsc.valid) g_dsc.pipe = p->pipe; }
    {   // b199: NVN polygon offset -> Vulkan depth bias (legacy exec.c: on = poly[3] & 4, vkCmdSetDepthBias(f[1], f[2],
        // f[0]); D16 targets kept as D32/D24 get the constant bias x256 like legacy)
        static int nobias = -1;
        static float d16k = 256.0f;
        static uint32_t nbias_log;
        if (nobias < 0) {
            nobias = env_flag("LARECOMP_NO_DEPTH_BIAS") || env_flag("LARECOMP_MLN_NO_BIAS");
            const char *e = getenv("LARECOMP_DEPTH16_BIAS");
            if (e && *e) d16k = (float)atof(e);
        }
        int on = ((st->offset_enables & 4) && !nobias && !(force_hit && (g_force_flags & 8)));
        if (on) g_bias_draws++;
        int wide = on && vk_depth16_wide(k->depth_format, g_ra_dsf);
        float cf = on ? st->offset_units : 0.0f, sf = on ? st->offset_scale : 0.0f, cl = on ? st->offset_clamp : 0.0f;
        if (wide) cf *= d16k;
        if (g_dsc.valid && g_dsc.bias_v && g_dsc.bias_on == on && g_dsc.bias_c == cf && g_dsc.bias_s == sf && g_dsc.bias_l == cl) {
            g_dsc_skips[5]++;
        } else {
            vkCmdSetDepthBias(cb, cf, cl, sf);
            if (g_vk.eds2) vkCmdSetDepthBiasEnable(cb, on ? VK_TRUE : VK_FALSE);
            if (g_dsc.valid) { g_dsc.bias_v = 1; g_dsc.bias_on = on; g_dsc.bias_c = cf; g_dsc.bias_s = sf; g_dsc.bias_l = cl; }
        }
        if (on && (cf != 0.0f || sf != 0.0f || cl != 0.0f) && nbias_log < 6) {
            nbias_log++;
            LOG("[mln] depth bias on: const=%g slope=%g clamp=%g depthFmt=%#x vk=%d wide=%d eds2=%d\n", cf, sf, cl,
                k->depth_format, (int)g_ra_dsf, wide, (int)g_vk.eds2);
        }
    }
    if (pfo) pf_bind_ns += pf_now() - pft;
    pft = pfo ? pf_now() : 0;
    gmem_prepare(st, sp);  // b74: GMap/GFast copy for a shader that reads global memory (before the descriptor sets)
    if (pfo) pf_gmem_ns += pf_now() - pft;
    { uint64_t pfd = pfo ? pf_now() : 0;
      draw_dump_state(d, st, sp, k, fskey);  // b85 (only with LARECOMP_MLN_DUMPFS)
      if (pfo) pf_dump_ns += pf_now() - pfd; }
    vk_desc_bind(cb, p, sp, st);
    VDBG("draw desc ok\n");
    pft = pfo ? pf_now() : 0;
    // legacy viewport convention: y-up NDC, origin top-left -> y + h, negative height; depth clamped to [0,1]
    VkViewport vp;
    float w = st->vp_w, h = st->vp_h;
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    float zn = st->depth_near < 0 ? 0 : (st->depth_near > 1 ? 1 : st->depth_near);
    float zf = st->depth_far < 0 ? 0 : (st->depth_far > 1 ? 1 : st->depth_far);
    vp.x = st->vp_x; vp.y = st->vp_y + h; vp.width = w; vp.height = -h;
    vp.minDepth = zn; vp.maxDepth = zf;
    if (g_dsc.valid && g_dsc.vp_v && memcmp(&g_dsc.vp, &vp, sizeof vp) == 0) g_dsc_skips[1]++;
    else { vkCmdSetViewport(cb, 0, 1, &vp); if (g_dsc.valid) { g_dsc.vp = vp; g_dsc.vp_v = 1; } }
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
    if (g_dsc.valid && g_dsc.sc_v && g_dsc.sc.offset.x == sx && g_dsc.sc.offset.y == sy &&
        g_dsc.sc.extent.width == (uint32_t)sw && g_dsc.sc.extent.height == (uint32_t)sh) g_dsc_skips[1]++;
    else { vkCmdSetScissor(cb, 0, 1, &sc); if (g_dsc.valid) { g_dsc.sc = sc; g_dsc.sc_v = 1; } }
    const float *bc = st->blend_const;
    if (g_dsc.valid && g_dsc.bc_v && memcmp(g_dsc.bc, bc, sizeof g_dsc.bc) == 0) g_dsc_skips[1]++;
    else { vkCmdSetBlendConstants(cb, bc); if (g_dsc.valid) { memcpy(g_dsc.bc, bc, sizeof g_dsc.bc); g_dsc.bc_v = 1; } }
    ring_push(5, d->indexed ? d->index_count : d->vertex_count, d->instance_count, d->pipe_hash, (uint64_t)vs->code_addr);
    if (pfo) pf_state_ns += pf_now() - pft;
    VDBG("draw state set\n");
    // vertex buffers: snapshot each bound stream into transient memory for this draw
    pft = pfo ? pf_now() : 0;
    for (uint32_t s = 0; s < MLN_MAX_VERTEX_STREAMS; s++) {
        if (!st->vb[s].bound || !st->vb[s].addr) continue;
        VkSpan spn = vb_span_for(k, d, st, s);
        if (!spn.buf) continue;
        VkBuffer b = spn.buf;
        VkDeviceSize bo = spn.off;
        if (bi_off_mode() && k->stream_divisor[s] && d->base_instance) {
            uint64_t stride = k->stream_stride[s] ? k->stream_stride[s] : 16;
            bo += (VkDeviceSize)d->base_instance * stride;
        }
        if (g_dsc.valid && g_dsc.vb[s] == b && g_dsc.vbo[s] == bo) g_dsc_skips[2]++;
        else { vkCmdBindVertexBuffers(cb, s, 1, &b, &bo); if (g_dsc.valid) { g_dsc.vb[s] = b; g_dsc.vbo[s] = bo; } }
    }
    if (pfo) pf_vb_ns += pf_now() - pft;
    if (d->indexed) {
        if (!d->index_count) return;
        uint32_t fbi = bi_off_mode() ? 0u : d->base_instance;
        uint32_t isz = d->index_type == 0 ? 1 : d->index_type == 1 ? 2 : 4;
        if (d->index_type == 3) isz = 4;
        uint64_t need = ((uint64_t)d->first_index + d->index_count) * isz;
        if (need < 64) need = 64;
        if (need > (48u << 20)) need = 48u << 20;
        g_ib_copies++;
        if (d->index_type == 0) {
            // U8 indices: Vulkan has no U8 index type -> expand to U16 in transient memory (BOTW's models use this)
            g_ib_u8++;
            pft = pfo ? pf_now() : 0;
            uint32_t n = d->index_count;
            VkSpan dst = vk_transient((uint64_t)n * 2 + 2, 256);
            if (!dst.buf || !dst.ptr) { MISS(MS_DRAW_IB); return; }
            const uint8_t *src = (const uint8_t *)(uintptr_t)(d->index_addr + d->first_index);
            uint16_t *o = (uint16_t *)dst.ptr;
            for (uint32_t i = 0; i < n; i++) o[i] = src[i];
            if (g_dsc.valid && g_dsc.ib == dst.buf && g_dsc.ibo == dst.off && g_dsc.ibt == VK_INDEX_TYPE_UINT16) g_dsc_skips[3]++;
            else { vkCmdBindIndexBuffer(cb, dst.buf, dst.off, VK_INDEX_TYPE_UINT16); if (g_dsc.valid) { g_dsc.ib = dst.buf; g_dsc.ibo = dst.off; g_dsc.ibt = VK_INDEX_TYPE_UINT16; } }
            if (pfo) { pf_ib_ns += pf_now() - pft; pft = pf_now(); }
            if (!mln_nodraw() && !dskip) vkCmdDrawIndexed(cb, n, d->instance_count ? d->instance_count : 1, 0, d->vertex_offset, fbi);
            if (pfo) pf_cmd_ns += pf_now() - pft;
        } else {
            pft = pfo ? pf_now() : 0;
            VkSpan ib = span_copy(d->index_addr, (uint32_t)need, 256);
            if (!ib.buf) { MISS(MS_DRAW_IB); return; }
            VkIndexType it = isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            if (g_dsc.valid && g_dsc.ib == ib.buf && g_dsc.ibo == ib.off && g_dsc.ibt == it) g_dsc_skips[3]++;
            else { vkCmdBindIndexBuffer(cb, ib.buf, ib.off, it); if (g_dsc.valid) { g_dsc.ib = ib.buf; g_dsc.ibo = ib.off; g_dsc.ibt = it; } }
            if (pfo) { pf_ib_ns += pf_now() - pft; pft = pf_now(); }
            if (!mln_nodraw() && !dskip) vkCmdDrawIndexed(cb, d->index_count, d->instance_count ? d->instance_count : 1, d->first_index, d->vertex_offset, fbi);
            if (pfo) pf_cmd_ns += pf_now() - pft;
        }
    } else if (d->vertex_count) {
        pft = pfo ? pf_now() : 0;
        if (!mln_nodraw() && !dskip) vkCmdDraw(cb, d->vertex_count, d->instance_count ? d->instance_count : 1, d->first_vertex, bi_off_mode() ? 0u : d->first_instance);
        if (pfo) pf_cmd_ns += pf_now() - pft;
    }
    VDBG("draw issued\n");
}
static void vk_draw(void *u, const MlnLowerDraw *d, const MlnLowerState *st) {
    int pfo = pf_on();
    uint64_t t0 = pfo ? pf_now() : 0;
    vk_draw_inner(u, d, st);
    if (pfo) pf_draw_ns += pf_now() - t0;
}

// ================================================================ b174: compute (CS) dispatch
// vk_dispatch was an empty stub (counted, MISS, dropped).  A compute program is a MlnProgram whose stage slot 5 holds
// the Maxwell compute code (no NVN/SPH header); the workgroup size comes from the control block +0x748 (read by the
// shim into MlnShaderStage.local); the pipeline is made on first dispatch with the specialization constants 0..2 the
// translator emits.  Conventions follow the graphics path:
//   - set 0: cbufs 0..17.  cbuf 0 is the driver constant block, whose compute layout legacy cbuf_info() defines:
//     0x200 = gx, gy, gz; 0x210 + 16*i = the stage's uniform buffers; 0x310 + 16*i = its storage buffers.
//     cbuf 1 = inline constants (code + const_offset), 18 = RScale, 20 = GMap, 21 = GFast, GMem (17) zero stand-in;
//     sampled textures 32+i read st->tex[5][slot] like legacy shader_texture_object(5, ...).
//   - compute GLSL addresses global memory through GMap/GFast (translate.c): before the dispatch the bound storage
//     buffers (st->ssbo[5][0..15]) are copied to a transient buffer (GFast) + table (GMap); when the shader stores
//     (gmemf bit1) the ranges are read back after a flush and the words that changed are written to the guest heap.
void renderer_flush(void);  // (exec.c: submit + wait; defined/declared again below for the pass dump)
typedef struct MlnVkCPipe {
    uint64_t code;
    uint32_t csize, _pad;
    const MlnShaderCompute *cp;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSetLayout set;
    int state;  // 1 ok, 2 failed
} MlnVkCPipe;
static MlnVkCPipe *g_cspipes;
static uint32_t g_cnspipes, g_ccspipes;
static uint32_t g_cs_ok, g_cs_fail, g_cs_noprog, g_cs_pipefail, g_cs_store, g_cs_kb, g_cs_skipped;
static uint32_t g_cs_seen[2];  // b176: programs whose first dispatch was already logged (idx 1..64)
// b181: where the frame time goes in compute (cumulative ns; print as ms in the present line)
static uint64_t cs_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t g_cs_ns_all, g_cs_ns_prep, g_cs_ns_fin, g_cs_ns_drain;
static uint32_t g_cs_inpass;  // dispatches that had to end an open render scope

static const MlnShaderCompute *shader_compute_for(const MlnShaderStage *cs) {
    static struct { const MlnShaderStage *cs; uint64_t code; uint32_t csize; const MlnShaderCompute *cp; } c[8];
    static uint32_t next;
    for (int i = 0; i < 8; i++)
        if (c[i].cs == cs && c[i].code == cs->code_addr && c[i].csize == cs->const_size && c[i].cp) return c[i].cp;
    const MlnShaderCompute *cp = mlnShaderCompute(cs->code_addr, cs->code_size ? (uint32_t)cs->code_size : 0x10000u,
                                                  cs->const_size, cs->const_addr, cs->const_size, cs->local);
    if (cp) {
        uint32_t k = next++ & 7;
        c[k].cs = cs; c[k].code = cs->code_addr; c[k].csize = cs->const_size; c[k].cp = cp;
    }
    return cp;
}

static MlnVkCPipe *cpipe_get(const MlnShaderCompute *cp) {
    for (uint32_t i = 0; i < g_cnspipes; i++)
        if (g_cspipes[i].code == cp->code && g_cspipes[i].csize == cp->csize) return &g_cspipes[i];
    if (g_cnspipes == g_ccspipes) {
        uint32_t cap = g_ccspipes ? g_ccspipes * 2 : 32;
        MlnVkCPipe *n = (MlnVkCPipe *)realloc(g_cspipes, (size_t)cap * sizeof(MlnVkCPipe));
        if (!n) return NULL;
        g_cspipes = n; g_ccspipes = cap;
    }
    MlnVkCPipe e;
    memset(&e, 0, sizeof e);
    e.code = cp->code; e.csize = cp->csize; e.cp = cp;
    VkBindingInfo bi[MLN_SHADER_MAX_BINDS];
    int nb = cp->nbinds < MLN_SHADER_MAX_BINDS ? cp->nbinds : MLN_SHADER_MAX_BINDS;
    for (int i = 0; i < nb; i++) bi[i] = (VkBindingInfo){cp->binds[i].set, cp->binds[i].binding, (VkDescriptorType)cp->binds[i].type};
    e.set = vk_set_layout(bi, nb, 0, VK_SHADER_STAGE_COMPUTE_BIT);
    VkPipelineLayoutCreateInfo pli;
    memset(&pli, 0, sizeof pli);
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &e.set;
    if (vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &e.layout) != VK_SUCCESS) {
        g_cs_pipefail++;
        LOG("[mln] cs: vkCreatePipelineLayout failed code=%llx binds=%d\n", (unsigned long long)cp->code, nb);
        e.state = 2; g_cnspipes++; e.pipe = VK_NULL_HANDLE;
        g_cspipes[g_cnspipes - 1] = e;
        return &g_cspipes[g_cnspipes - 1];
    }
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec;
    memset(&spec, 0, sizeof spec);
    spec.mapEntryCount = 3; spec.pMapEntries = me; spec.dataSize = 12; spec.pData = (const void *)cp->local;
    VkComputePipelineCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = (VkShaderModule)(uintptr_t)cp->mod;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &spec;
    ci.layout = e.layout;
    VkResult vr = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &e.pipe);
    if (vr != VK_SUCCESS) {
        g_cs_pipefail++;
        if (g_cs_pipefail <= 8)
            LOG("[mln] cs pipeline fail vr=%d code=%llx local=%ux%ux%u binds=%d\n", (int)vr, (unsigned long long)cp->code,
                cp->local[0], cp->local[1], cp->local[2], nb);
        e.state = 2;
    } else e.state = 1;
    g_cnspipes++;
    g_cspipes[g_cnspipes - 1] = e;
    return &g_cspipes[g_cnspipes - 1];
}

// b175: the write-back is asynchronous, like legacy's gcopy_retire (exec.c): a host-visible staging slot per store
// dispatch, applied to the guest heap (changed words only, against the pre-dispatch shadow) once its submission
// completes (vk_completed_seq).  b178: 64 slots x 256 KB (all compute programs' GFast total is 2..18 KB; the 1 MB
// slice was never the limit — the slot COUNT was: in-game 18..22 storing dispatches a frame with ~3 submissions in
// flight = 54+ pending slots, so 16 filled up mid-frame and the wait deadlocked on the not-yet-submitted current seq).
// b182: the staging slot IS the GFast buffer (direct-to-staging): no GPU copy, no post-dispatch barrier.
#define CS_WB_SLOTS 64
#define CS_WB_SLICE (256u << 10)  // bytes per slot (fallback: synchronous write-back when a dispatch's ranges exceed it)
typedef struct CsWb {
    uint8_t pending;
    uint64_t seq;  // the submission that carries the dispatch (vk_pending_seq when recorded)
    uint64_t code; // b195: compute program code (for LARECOMP_MLN_CS_STATS correlation)
    uint32_t bytes;
    int nr;
    struct { uint64_t lo, hi, off; } r[MLN_GMAP_MAX];
    uint8_t *shadow;  // heap [lo,hi) as it was before the dispatch (malloc)
} CsWb;
static CsWb g_cswb[CS_WB_SLOTS];
static VkBuffer g_cswb_buf;
static VmaAllocation g_cswb_mem;
static uint8_t *g_cswb_ptr;
static uint32_t g_cswb_words;
static uint32_t g_cs_wb_fail, g_cs_wb_sync, g_cs_direct;
static int cswb_ensure(void);
static void cswb_drain(void);

// ---- the dispatch's GFast copy (all ranges merged, in heap offsets) + GMap table
static VkSpan g_cgfast, g_cgmap;
static int g_cg_direct;  // b182: g_cgfast is a cswb slot the shader wrote into (no copy / no post-dispatch barrier)
static uint32_t g_cgfast_bytes;
static uint32_t g_cgmap_tab[(MLN_GMAP_MAX + 1) * 4];
static struct { uint64_t lo, hi, off; } g_cgr[MLN_GMAP_MAX];   // merged MAP ranges: heap [lo,hi) at GFast byte off
static int g_cgr_n;
static struct { uint64_t lo, hi, off; } g_cgwb[MLN_GMAP_MAX];  // WRITE-BACK ranges (storage buffers only): heap [lo,hi) at GFast byte off
static int g_cgwb_n;

static void cgmem_prepare(const MlnLowerState *st, const MlnShaderCompute *cp) {
    g_cgfast = (VkSpan){0}; g_cgmap = (VkSpan){0}; g_cgfast_bytes = 0; g_cgr_n = 0; g_cgwb_n = 0; g_cg_direct = 0;
    memset(g_cgmap_tab, 0, sizeof g_cgmap_tab);
    if (!(cp->gmemf & 1)) return;
    // b180: the map must also cover the compute stage's UNIFORM buffers and a 4 KB margin before each range:
    //  - the shaders read their list count through a *global* load at ubuf[5][7]+0x24 (cb0[40] holds that ubo's
    //    address, see 10fe96e5 pc 68 / 88-90 `if (count <= workidx) break;`).  With only the storage buffers mapped
    //    gfind() missed -> gmem_ zero stand-in -> count 0 -> every invocation broke -> changed=0 words (b178/b179).
    //  - legacy gcopy_ranges (exec.c:7864) widens each range by LARECOMP_GMARGIN=4 KB: "the lighting's shaders read
    //    a header 0x100-0x200 bytes before the light list's bound address (the light count)".
    struct { uint64_t lo, hi; } r[32];
    int n = 0;
    const uint64_t margin = 4096;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < 16; i++) {
            const MlnLowerBufBind *b = pass == 0 ? &st->ssbo[5][i] : &st->uni[5][i];
            uint64_t a = b->valid ? b->addr : 0, sz = b->size;
            if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > HEAP_MAX) continue;
            uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
            lo = lo > margin ? (lo - margin) & ~255ull : 0;
            if (hi > HEAP_MAX) hi = HEAP_MAX;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
            r[k].lo = lo; r[k].hi = hi;
        }
    if (!n) return;
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    if (m > MLN_GMAP_MAX) m = MLN_GMAP_MAX;
    uint64_t total = 0;
    for (int i = 0; i < m; i++) total += (r[i].hi - r[i].lo + 255) & ~255ull;
    if (total > (64ull << 20)) return;  // (too much: loads read zero, stores go to the zero stand-in)
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        g_cgmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        g_cgmap_tab[i * 4 + 1] = (uint32_t)len;
        g_cgmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        g_cgr[i].lo = r[i].lo; g_cgr[i].hi = r[i].hi; g_cgr[i].off = off;
        off += (len + 255) & ~255ull;
    }
    g_cgmap_tab[MLN_GMAP_MAX * 4] = (uint32_t)m;
    g_cgr_n = m;
    g_cgfast_bytes = (uint32_t)total;
    g_cs_kb += (uint32_t)(total >> 10);
    // b180: write-back stays on the storage buffer ranges only (no margins / uniform buffers: the CPU may write those
    // while the submission is in flight, a blind compare-and-copy from the shadow would clobber them -- legacy #401).
    struct { uint64_t lo, hi; } w[16];
    int wn = 0;
    for (int i = 0; i < 16; i++) {
        const MlnLowerBufBind *sb = &st->ssbo[5][i];
        uint64_t a = sb->valid ? sb->addr : 0, sz = sb->size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > HEAP_MAX) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > HEAP_MAX) hi = HEAP_MAX;
        int k = wn++;
        while (k > 0 && w[k - 1].lo > lo) { w[k] = w[k - 1]; k--; }
        w[k].lo = lo; w[k].hi = hi;
    }
    int wm = 0;
    for (int i = 0; i < wn; i++) {
        if (wm && w[i].lo <= w[wm - 1].hi) { if (w[i].hi > w[wm - 1].hi) w[wm - 1].hi = w[i].hi; }
        else w[wm++] = w[i];
    }
    for (int i = 0; i < wm && g_cgwb_n < MLN_GMAP_MAX; i++) {
        int j = -1;
        for (int k = 0; k < m; k++)
            if (g_cgr[k].lo <= w[i].lo && w[i].hi <= g_cgr[k].hi) { j = k; break; }
        if (j < 0) continue;
        g_cgwb[g_cgwb_n].lo = w[i].lo; g_cgwb[g_cgwb_n].hi = w[i].hi;
        g_cgwb[g_cgwb_n].off = g_cgr[j].off + (w[i].lo - g_cgr[j].lo);
        g_cgwb_n++;
    }
    // b182: direct-to-staging -- for a storing dispatch take a cswb slot, copy the heap ranges into it (the slot IS the
    // GFast descriptor), let the shader write it, and let cswb_drain apply the changed words when the submission is
    // done.  Saves the GPU GFast->staging copy and the two full barriers around it (b181: CPU time in dispatch was
    // 0.44 ms a frame, the frame time 123 ms -> the cost was GPU side: 3 full barriers x 16 dispatches a frame).
    if ((cp->gmemf & 2) && g_cgwb_n > 0 && total <= CS_WB_SLICE && cswb_ensure()) {
        int slot = -1;
        for (int i = 0; i < CS_WB_SLOTS; i++)
            if (!g_cswb[i].pending) { slot = i; break; }
        if (slot < 0) {
            cswb_drain();
            for (int i = 0; i < CS_WB_SLOTS; i++)
                if (!g_cswb[i].pending) { slot = i; break; }
        }
        if (slot >= 0) {
            CsWb *w = &g_cswb[slot];
            uint8_t *dst = g_cswb_ptr + (uint64_t)slot * CS_WB_SLICE;
            w->shadow = (uint8_t *)malloc((size_t)total);
            if (w->shadow) {
                for (int i = 0; i < m; i++)
                    memcpy(dst + g_cgr[i].off, (const void *)(uintptr_t)(HEAP_BASE + g_cgr[i].lo),
                           (size_t)(g_cgr[i].hi - g_cgr[i].lo));
                for (int k = 0; k < g_cgwb_n; k++)
                    memcpy(w->shadow + g_cgwb[k].off, dst + g_cgwb[k].off, (size_t)(g_cgwb[k].hi - g_cgwb[k].lo));
                vmaFlushAllocation(g_vk.vma, g_cswb_mem, (uint64_t)slot * CS_WB_SLICE, total);
                w->bytes = (uint32_t)total;
                w->nr = g_cgwb_n;
                memcpy(w->r, g_cgwb, sizeof g_cgwb[0] * (size_t)g_cgwb_n);
                w->seq = vk_pending_seq();
                w->code = cp->code;
                w->pending = 1;
                g_cswb_npend++;
                g_cgfast = (VkSpan){g_cswb_buf, (uint64_t)slot * CS_WB_SLICE, dst};
                g_cg_direct = 1;
                g_cs_direct++;
            } else g_cs_wb_fail++;
        }
    }
    if (!g_cg_direct) {  // read-only dispatch (gmemf&1 only) or no slot: the old transient-arena copy
        g_cgfast = vk_transient(total, 256);
        if (!g_cgfast.buf || !g_cgfast.ptr) { g_cgfast = (VkSpan){0}; g_cgr_n = 0; g_cgwb_n = 0; return; }
        for (int i = 0; i < m; i++)
            memcpy((uint8_t *)g_cgfast.ptr + g_cgr[i].off, (const void *)(uintptr_t)(HEAP_BASE + g_cgr[i].lo),
                   (size_t)(g_cgr[i].hi - g_cgr[i].lo));
    }
    g_cgmap = vk_transient(sizeof g_cgmap_tab, 256);
    if (g_cgmap.buf && g_cgmap.ptr) memcpy(g_cgmap.ptr, g_cgmap_tab, sizeof g_cgmap_tab);
    else g_cgmap = (VkSpan){0};
}

// (b175/b178/b182 slot definitions moved above cgmem_prepare: the direct-to-staging path fills a slot there)

static int cswb_ensure(void) {
    if (g_cswb_buf) return 1;
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = (VkDeviceSize)CS_WB_SLOTS * CS_WB_SLICE;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;  // b182: GFast descriptor too
    VmaAllocationCreateInfo ai;
    memset(&ai, 0, sizeof ai);
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info;
    memset(&info, 0, sizeof info);
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_cswb_buf, &g_cswb_mem, &info) != VK_SUCCESS) {
        g_cswb_buf = VK_NULL_HANDLE;
        g_cswb_mem = NULL;
        return 0;
    }
    g_cswb_ptr = (uint8_t *)info.pMappedData;
    return 1;
}

// b195 (diagnostic, LARECOMP_MLN_CS_STATS=1): value-range stats of every compute write-back range.
// Goal: tell whether a compute kernel writes all-zero / NaN / stale data into the guest heap (the grass-placement
// hypothesis) and give each kernel a fingerprint (range addr/len + value distribution).
static int cs_stats_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_MLN_CS_STATS"); on = e && *e && strcmp(e, "0") != 0; }
    return on;
}
static void cs_wb_stats(uint32_t slot, const CsWb *w, uint32_t changed, const uint32_t *rchg) {
    if (!cs_stats_on() || !g_cswb_ptr) return;
    const uint8_t *base = g_cswb_ptr + (uint64_t)slot * CS_WB_SLICE;
    uint32_t tz = 0, tnz = 0, tnan = 0, tinf = 0;
    float tmin = 0, tmax = 0;
    int thave = 0;
    char rbuf[MLN_GMAP_MAX][180];
    int nr = w->nr < MLN_GMAP_MAX ? w->nr : MLN_GMAP_MAX;
    for (int k = 0; k < nr; k++) {
        uint64_t len = w->r[k].hi - w->r[k].lo;
        const uint8_t *p = base + w->r[k].off;
        uint32_t rz = 0, rnz = 0, rnan = 0, rinf = 0, w0 = 0, w1 = 0;
        float rmin = 0, rmax = 0;
        int rhave = 0;
        uint64_t q = 0;
        for (; q + 4 <= len; q += 4) {
            uint32_t u;
            memcpy(&u, p + q, 4);
            if (q == 0) w0 = u;
            else if (q == 4) w1 = u;
            if (!u) { rz++; continue; }
            rnz++;
            if ((u & 0x7f800000u) == 0x7f800000u) { if (u & 0x7fffffu) rnan++; else rinf++; }
            else {
                float f;
                memcpy(&f, &u, 4);
                if (!rhave || f < rmin) rmin = f;
                if (!rhave || f > rmax) rmax = f;
                rhave = 1;
            }
        }
        tz += rz; tnz += rnz; tnan += rnan; tinf += rinf;
        if (rhave) { if (!thave || rmin < tmin) tmin = rmin; if (!thave || rmax > tmax) tmax = rmax; thave = 1; }
        if (k < 4)
            snprintf(rbuf[k], sizeof rbuf[k], " [%llx+%llx c=%u z=%u nan=%u inf=%u rng=%.4g..%.4g w=%08x,%08x]",
                     (unsigned long long)w->r[k].lo, (unsigned long long)len, rchg ? rchg[k] : 0, rz, rnan, rinf,
                     rhave ? rmin : 0.0f, rhave ? rmax : 0.0f, w0, w1);
    }
    LOG("[mln] csstat#%u code=%llx %uKB nr=%d chg=%u z=%u nz=%u nan=%u inf=%u fmin=%.4g fmax=%.4g |%s%s%s%s\n",
        g_cs_store, (unsigned long long)w->code, w->bytes >> 10, w->nr, changed, tz, tnz, tnan, tinf,
        thave ? tmin : 0.0f, thave ? tmax : 0.0f, nr > 0 ? rbuf[0] : "", nr > 1 ? rbuf[1] : "", nr > 2 ? rbuf[2] : "", nr > 3 ? rbuf[3] : "");
}

// Apply finished slots to the guest heap (changed words only; the shadow keeps heap metadata / CPU writes in the
// merged gaps untouched) and drop stale span snapshots of the written ranges.
static void cswb_drain(void) {
    if (!g_cswb_npend || !g_cswb_buf) return;
    uint64_t ct0 = cs_now_ns();
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < CS_WB_SLOTS; i++) {
        CsWb *w = &g_cswb[i];
        if (!w->pending || w->seq > done) continue;
        uint32_t changed = 0;
        uint32_t rchg[MLN_GMAP_MAX];
        memset(rchg, 0, sizeof rchg[0] * (size_t)(w->nr > 0 ? w->nr : 1));
        if (w->shadow && g_cswb_ptr) {
            vmaInvalidateAllocation(g_vk.vma, g_cswb_mem, (uint64_t)i * CS_WB_SLICE, w->bytes);
            const uint8_t *src = g_cswb_ptr + (uint64_t)i * CS_WB_SLICE;
            for (int k = 0; k < w->nr; k++) {
                const uint8_t *g = src + w->r[k].off, *sh = w->shadow + w->r[k].off;
                uint64_t len = w->r[k].hi - w->r[k].lo;
                uint8_t *dst = (uint8_t *)(uintptr_t)(HEAP_BASE + w->r[k].lo);
                if (memcmp(g, sh, (size_t)len)) {
                    uint64_t q = 0;
                    uint32_t rc = 0;
                    for (; q + 8 <= len; q += 8)
                        if (memcmp(g + q, sh + q, 8)) { memcpy(dst + q, g + q, 8); changed++; rc++; }
                    for (; q < len; q++)
                        if (g[q] != sh[q]) { dst[q] = g[q]; changed++; rc++; }
                    rchg[k] = rc;
                    g_cswb_words += changed;
                    span_invalidate(HEAP_BASE + w->r[k].lo, (uint32_t)len);
                }
            }
        }
        if (cs_stats_on()) cs_wb_stats((uint32_t)i, w, changed, rchg);
        free(w->shadow);
        w->shadow = NULL;
        w->pending = 0;
        g_cswb_npend--;
        g_cs_store++;
        if (g_cs_store <= 6 || g_cs_store == 64 || g_cs_store == 1024)
            LOG("[mln] cs store#%u (async) %u KB ranges=%d changed=%u words\n", g_cs_store, w->bytes >> 10, w->nr, changed);
    }
    g_cs_ns_drain += cs_now_ns() - ct0;
    g_phc_epoch++;
}

// b191 (Phase C experiment): nvnSyncWait used to return instantly, so a guest that fences + waits after a compute
// dispatch and then reads the heap saw stale bytes (compute write-backs only land at the next lowering / submit).
// Now the wait really waits for the GPU and applies pending compute write-backs first.  LARECOMP_MLN_SYNC_DRAIN=0
// restores the old instant-wait behaviour.
void mlnVkSyncDrain(void) {
    // LARECOMP_MLN_SYNC_DRAIN: "0" = old instant return; "1" = old blocking wait (wait for the last submission
    // whenever a write-back is pending); default (lazy) = never block here, just apply whatever has already completed.
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("LARECOMP_MLN_SYNC_DRAIN");
        mode = !e || !*e ? 2 : (atoi(e) == 0 ? 0 : 1);
    }
    if (mode == 0) return;
    int pfo = pf_on();
    uint64_t t0 = pfo ? pf_now() : 0;
    uint64_t pend = vk_pending_seq();           // submit_seq + 1: the last submission already made is pend - 1
    if (mode == 1) {
        int wb_pending = 0;
        pthread_mutex_lock(&g_wb_lock);
        for (int i = 0; i < MLN_WB_SLOTS; i++)
            if (g_wb_ent[i].busy && g_wb_ent[i].seq < pend) { wb_pending = 1; break; }
        pthread_mutex_unlock(&g_wb_lock);
        if (pend > 1 && (g_cswb_npend || wb_pending)) {
            g_drain_waits++;
            if (vk_completed_seq() < pend - 1) vk_wait_seq(pend - 1);
        } else {
            g_drain_skips++;
        }
    } else {
        // b294: lazy sync.  A plain frame-fence wait serialized the CPU lowering of the next frame behind the GPU
        // (A/B with SYNC_DRAIN=0: 5.93 -> 9.55 fps).  MLN never writes guest memory except through the queued
        // compute/texture write-backs, and those are applied below as soon as their submission has completed (and
        // again before/after every lowering, draw and present).  Blocking here is only kept as the "1" fallback.
        g_drain_skips++;
    }
    if (g_cswb_npend) cswb_drain();
    mln_wb_drain(vk_completed_seq());  // b199: GPU->CPU texture write-backs land before the guest reads the heap
    if (pfo) { pf_sync_ns += pf_now() - t0; pf_sync_calls++; }
}

// After a storing dispatch: queue the GFast -> staging copy; applied later by cswb_drain.  Falls back to the
// synchronous path (b174: flush + vk_readback) when the ranges exceed a slot or all slots are in flight.
static void cgmem_finish(VkCommandBuffer cb, const MlnShaderCompute *cp) {
    if (!(cp->gmemf & 2) || !g_cgwb_n || !g_cgfast.buf) return;
    if (g_cgfast_bytes <= CS_WB_SLICE && cswb_ensure()) {
        int slot = -1;
        for (int i = 0; i < CS_WB_SLOTS; i++)
            if (!g_cswb[i].pending) { slot = i; break; }
        if (slot < 0) {
            cswb_drain();
            for (int i = 0; i < CS_WB_SLOTS; i++)
                if (!g_cswb[i].pending) { slot = i; break; }
        }
        if (slot < 0) {  // all in flight: wait for the oldest ALREADY SUBMITTED one, then retry
            uint64_t pend = vk_pending_seq(), oldest = ~0ull;
            for (int i = 0; i < CS_WB_SLOTS; i++)
                if (g_cswb[i].pending && g_cswb[i].seq < pend && g_cswb[i].seq < oldest) oldest = g_cswb[i].seq;
            // b178: slots recorded by the submission being recorded right now carry seq == pend, which no wait can
            // ever satisfy -> do NOT wait (b175-b177 blocked here until the watchdog killed us); fall through to the
            // synchronous path instead.
            if (oldest != ~0ull) vk_wait_seq(oldest);
            cswb_drain();
            for (int i = 0; i < CS_WB_SLOTS; i++)
                if (!g_cswb[i].pending) { slot = i; break; }
        }
        if (slot >= 0) {
            CsWb *w = &g_cswb[slot];
            w->shadow = (uint8_t *)malloc(g_cgfast_bytes);
            if (w->shadow) {
                for (int k = 0; k < g_cgwb_n; k++)
                    memcpy(w->shadow + g_cgwb[k].off, (const void *)(uintptr_t)(HEAP_BASE + g_cgwb[k].lo),
                           (size_t)(g_cgwb[k].hi - g_cgwb[k].lo));
                VkBufferCopy cps[MLN_GMAP_MAX];
                uint64_t base = (uint64_t)slot * CS_WB_SLICE;
                // b177: g_cgfast is a span inside the transient arena: its buffer offset must be added (legacy does:
                // gc_span.off + ...).  Without it the copy read arena data from offset 0 and the write-back poisoned
                // the guest heap (b175/b176 hang: see doc 0158).
                for (int k = 0; k < g_cgwb_n; k++)
                    cps[k] = (VkBufferCopy){g_cgfast.off + g_cgwb[k].off, base + g_cgwb[k].off, g_cgwb[k].hi - g_cgwb[k].lo};
                // b178: dispatch write -> transfer read needs the barrier BEFORE the copy (it used to sit after
                // it, so the copy saw the pre-dispatch bytes: changed=0 in b177, see F-043).
                vk_full_barrier(cb);
                vkCmdCopyBuffer(cb, g_cgfast.buf, g_cswb_buf, (uint32_t)g_cgwb_n, cps);
                vk_full_barrier(cb);
                w->bytes = g_cgfast_bytes;
                w->nr = g_cgwb_n;
                memcpy(w->r, g_cgwb, sizeof g_cgwb[0] * (size_t)g_cgwb_n);
                w->seq = vk_pending_seq();
                w->code = cp->code;
                w->pending = 1;
                g_cswb_npend++;
                return;
            }
            g_cs_wb_fail++;
        }
    }
    // synchronous fallback (b174 path)
    g_cs_wb_sync++;
    VkSpan rb = vk_readback(g_cgfast_bytes);
    VkBufferCopy cps[MLN_GMAP_MAX];
    // b177: add the spans' buffer offsets (see cgmem_finish; rb is a vk_readback span too)
    for (int i = 0; i < g_cgwb_n; i++)
        cps[i] = (VkBufferCopy){g_cgfast.off + g_cgwb[i].off, rb.off + g_cgwb[i].off, g_cgwb[i].hi - g_cgwb[i].lo};
    // b178: dispatch write -> copy: barrier first (same reason as the async branch)
    vk_full_barrier(cb);
    vkCmdCopyBuffer(cb, g_cgfast.buf, rb.buf, (uint32_t)g_cgwb_n, cps);
    vk_full_barrier(cb);
    renderer_flush();
    vk_readback_ready(g_cgfast_bytes);
    uint32_t changed = 0;
    for (int i = 0; i < g_cgwb_n; i++) {
        const uint8_t *src = (const uint8_t *)rb.ptr + g_cgwb[i].off;
        const uint8_t *sh = (const uint8_t *)g_cgfast.ptr + g_cgwb[i].off;
        uint64_t len = g_cgwb[i].hi - g_cgwb[i].lo;
        uint8_t *dst = (uint8_t *)(uintptr_t)(HEAP_BASE + g_cgwb[i].lo);
        if (!memcmp(src, sh, (size_t)len)) continue;
        uint64_t w = 0;
        for (; w + 8 <= len; w += 8)
            if (memcmp(src + w, sh + w, 8)) { memcpy(dst + w, src + w, 8); changed++; }
        for (; w < len; w++)
            if (src[w] != sh[w]) { dst[w] = src[w]; changed++; }
        span_invalidate(HEAP_BASE + g_cgwb[i].lo, (uint32_t)len);
    }
    g_cs_store++;
    if (g_cs_store <= 8 || g_cs_store == 64)
        LOG("[mln] cs store#%u (sync) code=%llx ranges=%d %u KB changed=%u words\n", g_cs_store, (unsigned long long)cp->code,
            g_cgwb_n, g_cgfast_bytes >> 10, changed);
}

// Compute descriptor set (set 0): the single-stage twin of vk_desc_bind above, against MlnShaderCompute's reflection.
static VkDescriptorSet cs_desc_bind(const MlnVkCPipe *p, const MlnShaderCompute *cp, const MlnLowerState *st, uint32_t gx,
                                    uint32_t gy, uint32_t gz) {
    uint32_t max_ubo = g_vk.props.limits.maxUniformBufferRange ? g_vk.props.limits.maxUniformBufferRange : 65536;
    uint32_t max_ssbo = g_vk.props.limits.maxStorageBufferRange ? g_vk.props.limits.maxStorageBufferRange : 134217728;
    int nb = cp->nbinds < MLN_SHADER_MAX_BINDS ? cp->nbinds : MLN_SHADER_MAX_BINDS;
    if (!nb) return VK_NULL_HANDLE;
    VkDescriptorSet ds = vk_alloc_set(p->set);
    if (!ds) { MISS(MS_DESC_ALLOC); return VK_NULL_HANDLE; }
    VkDescriptorBufferInfo binfo[MLN_SHADER_MAX_BINDS];
    VkDescriptorImageInfo iinfo[MLN_SHADER_MAX_BINDS];
    VkWriteDescriptorSet wr[MLN_SHADER_MAX_BINDS];
    memset(wr, 0, sizeof wr);
    memset(binfo, 0, sizeof binfo);
    memset(iinfo, 0, sizeof iinfo);
    int nw = 0;
    const int slot = 5;
    for (int i = 0; i < nb; i++) {
        uint32_t b = cp->binds[i].binding;
        VkDescriptorType ty = (VkDescriptorType)cp->binds[i].type;
        if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            VkSpan spn = {0};
            uint32_t range = 0;
            if (b == 18) {
                spn = rscale_identity_span();
                range = 66 * 16;
            } else if (b == 19) {
                spn = zero_span(0);
                range = 32;
            } else if (b == 23) {
                spn = zero_span(0);
                range = 16 + 64 * 16;
            } else if (b == 20 && g_cgmap.buf) {
                spn = g_cgmap;
                range = (uint32_t)sizeof g_cgmap_tab;
            } else if (b == 1) {
                uint32_t sz = cp->const_size;
                if (sz < cp->cbuf_size[1]) sz = cp->cbuf_size[1];
                if (!sz) sz = 16;
                if (cp->const_addr && sz <= (1u << 20)) { spn = span_copy(cp->const_addr, sz, 256); range = sz; }
            } else if (b == 0) {  // driver constant block, compute layout (legacy cbuf_info stage 5)
                uint32_t sz = cp->cbuf_size[0] ? cp->cbuf_size[0] : 256;
                if (sz < 0x500) sz = 0x500;
                if (sz > 0x800) sz = 0x800;
                VkSpan sp = vk_transient(sz, 256);
                if (sp.buf && sp.ptr) {
                    memset(sp.ptr, 0, sz);
                    uint32_t *d = (uint32_t *)sp.ptr;
                    d[0x200 / 4] = gx; d[0x204 / 4] = gy; d[0x208 / 4] = gz;
                    for (int q = 0; q < 16; q++) {
                        uint32_t *u = &d[(0x210 + 16 * q) / 4];
                        const MlnLowerBufBind *ub = &st->uni[slot][q];
                        uint64_t ua = ub->valid ? ub->addr : 0;
                        u[0] = (uint32_t)ua; u[1] = (uint32_t)(ua >> 32); u[2] = ub->valid ? ub->size : 0;
                        uint32_t *e = &d[(0x310 + 16 * q) / 4];
                        const MlnLowerBufBind *sb2 = &st->ssbo[slot][q];
                        uint64_t sa = sb2->valid ? sb2->addr : 0;
                        e[0] = (uint32_t)sa; e[1] = (uint32_t)(sa >> 32); e[2] = sb2->valid ? sb2->size : 0;
                    }
                    spn = sp; range = sz;
                }
            } else if (b >= 3 && b < 3 + MLN_LOWER_UNI_SLOTS) {
                const MlnLowerBufBind *ub = &st->uni[slot][b - 3];
                uint32_t sz = cp->cbuf_size[b] ? cp->cbuf_size[b] : 256;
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
                    if (g_desc_fix <= 6) LOG("[mln] cs desc: unbound UBO binding=%u -> zeros %u\n", b, range);
                }
            } else {
                uint32_t sz = (b < 18 && cp->cbuf_size[b]) ? cp->cbuf_size[b] : 256;
                if (sz > (64u << 10)) sz = 64u << 10;
                spn = zero_span(1);
                range = sz < 16 ? 16 : sz;
                g_desc_fix++;
                if (g_desc_fix <= 6) LOG("[mln] cs desc: zero UBO binding=%u\n", b);
            }
            if (!spn.buf) { spn = zero_span(1); range = range ? range : 64; if (range < 16) range = 16; }
            if (range > max_ubo) range = max_ubo;
            desc_write_buf(&wr[nw], ds, b, ty, &binfo[nw], spn.buf, spn.off, range ? range : 16);
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
            VkSpan spn = {0};
            uint32_t range = 0;
            if (b == 21 && g_cgfast.buf) {
                spn = g_cgfast;
                range = g_cgfast_bytes;
            } else if (b == 17 || b == 21 || b == 22 || b == 20) {
                spn = zero_span(1);
                range = (b == 22) ? 4096 : (b == 20 ? (uint32_t)((GMAP_MAX + 1) * 16) : (64u << 10));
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
                if (g_desc_fix <= 6) LOG("[mln] cs desc: dummy SSBO binding=%u\n", b);
            }
            desc_write_buf(&wr[nw], ds, b, ty, &binfo[nw], spn.buf, spn.off, range ? range : 16);
            nw++;
        } else if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                   ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            uint32_t ti = b >= 32 ? b - 32 : b;
            const MlnShaderTexSrc *tx = (b >= 32 && ti < MLN_SHADER_MAX_TEX) ? &cp->tex[ti] : NULL;
            const MlnLowerTexBind *tb = NULL;
            if (tx && tx->bindless) {
                g_desc_bindless++;
                if (g_desc_bindless <= 6)
                    LOG("[mln] cs desc: bindless image binding=%u cbuf=%u off=%#x (not resolved yet)\n", b, tx->cbuf, tx->off);
            } else {
                int tslot = (tx && tx->slot != 0xffff) ? (int)tx->slot : (int)ti;
                tb = (tslot >= 0 && tslot < MLN_LOWER_TEX_SLOTS) ? &st->tex[slot][tslot] : NULL;
            }
            MlnVkTex *vt = (tb && tb->texture) ? vk_tex_get(tb->texture) : NULL;
            if (!vt) {
                g_desc_miss++;
                if (g_desc_miss <= 6)
                    LOG("[mln] cs desc: MISSING image binding=%u ti=%u tslot=%d valid=%d tex=%p\n", b, ti,
                        tx ? (int)tx->slot : -1, tb ? (int)tb->valid : -1, tb ? (void *)tb->texture : NULL);
                iinfo[nw].sampler = vk_smp_for(tb ? tb->sampler : NULL);
                iinfo[nw].imageView = vk_dummy_view(1);
                iinfo[nw].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                memset(&wr[nw], 0, sizeof wr[nw]);
                wr[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wr[nw].dstSet = ds; wr[nw].dstBinding = b; wr[nw].descriptorCount = 1;
                wr[nw].descriptorType = ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                                               : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                wr[nw].pImageInfo = &iinfo[nw];
                nw++;
                continue;
            }
            if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) iinfo[nw].sampler = VK_NULL_HANDLE;
            else iinfo[nw].sampler = vk_smp_for(tb ? tb->sampler : NULL);
            if (tx && tx->type == TEXTYPE_3D && !vt->is3d) {
                iinfo[nw].imageView = vk_tex_arr_view(vt, tb);
            } else if (vt->is3d && !(tx && tx->type == TEXTYPE_3D)) {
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
    if (nw) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)nw, wr, 0, NULL);
    return ds;
}

static void vk_dispatch(void *u, uint64_t program, uint32_t gx, uint32_t gy, uint32_t gz, const MlnLowerState *st) {
    (void)u;
    if (g_scope_close_pending) vk_scope_close_flush();
    g_hook_dispatch++;
    g_guest_bar_pending = 0;  // the dispatch's own full barrier below covers any deferred guest barrier
    g_bar_pending = 0;
    ring_push(6, gx, gy, gz, program);
    nvn_probe_cnt("dispatch");
    nvn_probe_ev("mln.dispatch", program, gx, gy, gz);
    if (!vk_on() || !have_device() || !st || !st->program) { MISS(MS_DISPATCH); g_cs_noprog++; return; }
    {   // b183 (diagnostic): LARECOMP_MLN_CS_NODISP=1 drops every dispatch (fps baseline: how much do the dispatches cost?)
        static int nodisp_i = -1;
        if (nodisp_i < 0) { const char *e = getenv("LARECOMP_MLN_CS_NODISP"); nodisp_i = (e && *e && *e != '0'); }
        if (nodisp_i) { g_cs_skipped++; return; }
    }
    cswb_drain();  // (earlier submissions' stores land before this dispatch snapshots the heap)
    const MlnProgram *pr = st->program;
    const MlnShaderStage *cs = &pr->stages[5];
    if (!cs->code_addr) {
        g_cs_noprog++;
        if (g_cs_noprog <= 8)
            LOG("[mln] cs dispatch: no compute stage (program mask=%x grid=%ux%ux%u)\n", pr->stage_mask, gx, gy, gz);
        MISS(MS_DISPATCH);
        return;
    }
    const MlnShaderCompute *cp = shader_compute_for(cs);
    if (!cp || cp->state != 1) {
        g_cs_fail++;
        if (g_cs_fail <= 8)
            LOG("[mln] cs dispatch: shader failed code=%llx (state=%d)\n", (unsigned long long)cs->code_addr, cp ? cp->state : -1);
        MISS(MS_DISPATCH);
        return;
    }
    MlnVkCPipe *p = cpipe_get(cp);
    if (!p || p->state != 1) { g_cs_fail++; MISS(MS_DISPATCH); return; }
    if (!gx || !gy || !gz) return;  // empty grid: nothing to dispatch
    // b176: bisect a hanging dispatch without rebuilding: LARECOMP_MLN_CS_KEEP=<n> dispatches only the first n
    // compute programs (creation order, see [mln] shader cs #idx), LARECOMP_MLN_CS_SKIP=<hex>[,<hex>...] skips codes.
    {
        static int keep = -2, nskip;
        static uint64_t skip[16];
        if (keep == -2) {
            const char *e = getenv("LARECOMP_MLN_CS_KEEP");
            keep = (e && *e) ? atoi(e) : 0;
            const char *s = getenv("LARECOMP_MLN_CS_SKIP");
            if (s) {
                char buf[512];
                snprintf(buf, sizeof buf, "%s", s);
                for (char *t = strtok(buf, ", "); t && nskip < 16; t = strtok(NULL, ", ")) skip[nskip++] = strtoull(t, NULL, 16);
            }
        }
        int why = 0;
        if (keep > 0 && (int)cp->idx > keep) why = 1;
        for (int i = 0; i < nskip; i++)
            if (skip[i] == cp->code) why = 2;
        if (why) {
            if (cp->idx <= 64 && !(g_cs_seen[cp->idx >> 5] & (1u << (cp->idx & 31)))) {
                g_cs_seen[cp->idx >> 5] |= 1u << (cp->idx & 31);
                LOG("[mln] cs skip #%u code=%llx (%s)\n", cp->idx, (unsigned long long)cp->code, why == 1 ? "KEEP" : "SKIP");
            }
            g_cs_skipped++;
            return;
        }
    }
    uint64_t ct0 = cs_now_ns();
    if (g_mln_cc_capture && g_mln_cc_cur) {
        cswb_drain();
        VkCommandBuffer cb = vk_cmd();
        if (vk_rendering_active()) { vk_end_rendering(cb); g_rb_valid = 0; vk_full_barrier(cb); mln_wb_queue_scope(cb); g_cs_inpass++; }
        {
            static int nobar_i = -1;
            if (nobar_i < 0) { const char *e = getenv("LARECOMP_MLN_CS_NOBAR"); nobar_i = (e && *e && *e != '0'); }
            if (!nobar_i) vk_full_barrier(cb);
        }
        mln_cc_event_compute(program, gx, gy, gz, st);
        return;
    }
    VkCommandBuffer cb = vk_cmd();
    if (vk_rendering_active()) { vk_end_rendering(cb); g_rb_valid = 0; vk_full_barrier(cb); mln_wb_queue_scope(cb); g_cs_inpass++; }  // (the lowerer closed the scope already)
    {   // b183 (diagnostic): LARECOMP_MLN_CS_NOBAR=1 drops the pre-dispatch full barrier (the b182 path has no GPU-side
        // data dependency on earlier commands: the shader's inputs were copied by the CPU into its slot)
        static int nobar_i = -1;
        if (nobar_i < 0) { const char *e = getenv("LARECOMP_MLN_CS_NOBAR"); nobar_i = (e && *e && *e != '0'); }
        if (!nobar_i) vk_full_barrier(cb);
    }
    cgmem_prepare(st, cp);
    uint64_t ct1 = cs_now_ns();
    VkDescriptorSet ds = cs_desc_bind(p, cp, st, gx, gy, gz);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    if (ds) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, gx, gy, gz);
    int first = 0;
    if (cp->idx <= 64 && !(g_cs_seen[cp->idx >> 5] & (1u << (cp->idx & 31)))) {
        g_cs_seen[cp->idx >> 5] |= 1u << (cp->idx & 31);
        first = 1;
    }
    if (first || g_cs_ok < 16 || (g_cs_ok & 1023) == 0)
        LOG("[mln] cs dispatch#%u code=%llx idx=%u grid=%ux%ux%u local=%ux%ux%u gmem=%x fast=%uKB ranges=%d\n", g_cs_ok + 1,
            (unsigned long long)cp->code, cp->idx, gx, gy, gz, cp->local[0], cp->local[1], cp->local[2], cp->gmemf,
            g_cgfast_bytes >> 10, g_cgr_n);
    if (first) {  // b179: diagnose changed=0 -- 10fe96e5's entry reads (cb0[40]:cb0[41])+0x24 = ubuf[5][7]+0x24 as the count
                  // and breaks when count <= work index: print the compute bind table, that count, and the gmap entries.
        LOG("[mln] cs bind#%u code=%llx uni:", cp->idx, (unsigned long long)cp->code);
        for (int q = 0; q < 16; q++)
            if (st->uni[5][q].valid) LOG(" u%d=%llx+%x", q, (unsigned long long)st->uni[5][q].addr, st->uni[5][q].size);
        LOG(" | ssbo:");
        for (int q = 0; q < 16; q++)
            if (st->ssbo[5][q].valid) LOG(" s%d=%llx+%x", q, (unsigned long long)st->ssbo[5][q].addr, st->ssbo[5][q].size);
        LOG(" | gmap=%d:", g_cgr_n);
        for (int k = 0; k < g_cgr_n && k < 4; k++)
            LOG(" [%llx+%llx@%x]", (unsigned long long)g_cgr[k].lo, (unsigned long long)(g_cgr[k].hi - g_cgr[k].lo),
                (unsigned)g_cgr[k].off);
        const MlnLowerBufBind *u7 = &st->uni[5][7];
        if (u7->valid && u7->addr >= HEAP_BASE && u7->addr - HEAP_BASE + 0x40 < HEAP_MAX) {
            const uint32_t *p = (const uint32_t *)(uintptr_t)(u7->addr + 0x20);
            LOG(" | u7+20..2c=%08x %08x %08x %08x", p[0], p[1], p[2], p[3]);
        } else LOG(" | u7 unbound/invalid");
        LOG("\n");
    }
    if (g_cg_direct) {
        // b182: the shader wrote straight into its cswb slot; no GPU copy and no post-dispatch barrier (only the CPU
        // reads the results, in cswb_drain once the submission has completed).
    } else if ((cp->gmemf & 2) && g_cgwb_n) cgmem_finish(cb, cp);
    else vk_full_barrier(cb);
    g_cs_ok++;
    {
        uint64_t ct2 = cs_now_ns();
        g_cs_ns_prep += ct1 - ct0;
        g_cs_ns_fin += ct2 - ct1;
        g_cs_ns_all += ct2 - ct0;
    }
}

// ================================================================ b94: pass-image dump (passdump frame only)
// Writes the open pass's primary colour target to <passdump dir>/p<pass id>.png (RGBA8) right after the pass ends, so
// the MLN passdump has the same per-pass images an NVN debug frame has (and they are comparable pass by pass).
extern void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
void renderer_flush(void);
static VkBuffer g_pd_buf;
static VmaAllocation g_pd_alloc;
static VkDeviceSize g_pd_buf_size;
// b272 experiments on the b271 "armed frame with p78 dumped is correct" finding:
//   LARECOMP_MLN_PDUMODE=copy | copyflush | att<N> : what an armed passdump does at the selected passes.
//     copy     = vk_full_barrier + vkCmdCopyImageToBuffer per attachment, NO renderer_flush, no map, no png
//     copyflush= the same copies followed by one renderer_flush()
//     att<N>   = the normal dump (copy+flush+map+png) of attachment N only
//   LARECOMP_MLN_PRESDUMP=<every N>[:<max>] : at the start of a present (all passes recorded, frame not submitted yet)
//     copy out the 1600x900 scene targets (nvn 0x3f s12 / 0x38 s14 / 0x25 s16,s15 / 0xa s17 / 0x5 s50) to
//     <root>/android/presdump/f<pres>_g<idx>_<nvnfmt>.png - the dry-frame contents for a pass-by-pass comparison.
static int g_pdmode = -1, g_pdatt = -1;
static const char *g_pd_outpath;

static float pd_ldexp(float x, int e) { while (e > 0) { x *= 2.0f; e--; } while (e < 0) { x *= 0.5f; e++; } return x; }
static uint8_t pd_f2b(float v) { return (uint8_t)(v <= 0.0f ? 0 : (v >= 1.0f ? 255 : (int)(v * 255.0f + 0.5f))); }
// b220 (review2-B): lv/ly/is3d = the level / layer (3D: depth slice) the open pass draws through - the copy used to
// read mip 0 layer 0 at the base extent, which is not the attachment's view once a slice view is in use.
static void mln_pass_img_dump_one(int id, VkImage img, VkFormat fmt, uint32_t w, uint32_t h, uint32_t lv, uint32_t ly, int is3d) {
    if (id < 0 || !img || !w || !h || !have_device()) return;
    int srgb6 = fmt == VK_FORMAT_R8G8B8A8_SRGB || fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_UNORM ||
                fmt == VK_FORMAT_B8G8R8A8_SRGB;
    int b10 = fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    int rg11 = fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    int r8 = fmt == VK_FORMAT_R8_UNORM;
    int f16 = fmt == VK_FORMAT_R16G16B16A16_SFLOAT;
    int f32 = fmt == VK_FORMAT_R32G32B32A32_SFLOAT || fmt == VK_FORMAT_R32_SFLOAT;
    if (!srgb6 && !b10 && !rg11 && !r8 && !f16 && !f32) {
        LOG("[mln] passpng p%03d: vkfmt %d %ux%u not dumped\n", id, (int)fmt, w, h);
        return;
    }
    // b222: R32_SFLOAT is 4 bytes per texel (esz 16 is only right for RGBA32F); the old 16 made a 1080p R32_SFLOAT
    // target (33 MB) exceed the 32 MB dump cap and silently skip the dump.
    uint32_t esz = f16 ? 8u : f32 ? (fmt == VK_FORMAT_R32_SFLOAT ? 4u : 16u) : 4u;
    VkDeviceSize bytes = (VkDeviceSize)w * h * esz;
    if (bytes > (32ull << 20)) {
        static uint32_t big_log;  // b223 (review3): say why a pass image was skipped instead of returning silently
        if (big_log++ < 8)
            LOG("[mln] passpng p%03d: %ux%u fmt=%d needs %llu bytes > 32 MiB cap - skipped\n", id, w, h, (int)fmt,
                (unsigned long long)bytes);
        return;
    }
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
    reg.imageSubresource.mipLevel = lv;
    reg.imageSubresource.baseArrayLayer = is3d ? 0 : ly;
    reg.imageSubresource.layerCount = 1;
    reg.imageOffset.z = is3d ? (int32_t)ly : 0;
    reg.imageExtent.width = w; reg.imageExtent.height = h; reg.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, g_pd_buf, 1, &reg);
    if (g_pdmode == 1) return;  // b272: copy only - no flush, no map, no png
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
    } else if (rg11) {
        for (size_t i = 0; i < npx; i++) {
            uint32_t v = src32[i];
            uint32_t r = v & 0x7FFu, g = (v >> 11) & 0x7FFu, b = (v >> 22) & 0x3FFu;
            float fr = ((r >> 6) & 31u) ? pd_ldexp(1.0f + (float)(r & 63u) / 64.0f, (int)((r >> 6) & 31u) - 15) : (float)(r & 63u) / 64.0f * (1.0f / 16384.0f);
            float fg = ((g >> 6) & 31u) ? pd_ldexp(1.0f + (float)(g & 63u) / 64.0f, (int)((g >> 6) & 31u) - 15) : (float)(g & 63u) / 64.0f * (1.0f / 16384.0f);
            float fb = ((b >> 5) & 31u) ? pd_ldexp(1.0f + (float)(b & 31u) / 32.0f, (int)((b >> 5) & 31u) - 15) : (float)(b & 31u) / 32.0f * (1.0f / 16384.0f);
            rgba[i * 4 + 0] = pd_f2b(fr); rgba[i * 4 + 1] = pd_f2b(fg); rgba[i * 4 + 2] = pd_f2b(fb); rgba[i * 4 + 3] = 255;
        }
    } else if (r8) {
        const uint8_t *s8 = (const uint8_t *)map;
        for (size_t i = 0; i < npx; i++) { rgba[i * 4 + 0] = s8[i]; rgba[i * 4 + 1] = s8[i]; rgba[i * 4 + 2] = s8[i]; rgba[i * 4 + 3] = 255; }
    } else if (f16) {
        const uint16_t *s16 = (const uint16_t *)map;
        for (size_t i = 0; i < npx; i++) {
            for (int c = 0; c < 4; c++) {
                uint16_t hv = s16[i * 4 + c];
                uint32_t e = (uint32_t)(hv >> 10) & 31u, m = (uint32_t)hv & 1023u;
                float v = (e == 0) ? (float)m * (1.0f / 16777216.0f) : (e == 31 ? 0.0f : pd_ldexp(1.0f + (float)m / 1024.0f, (int)e - 15));
                if (hv & 0x8000u) v = -v;  // b223 (review3): sign bit (0xb800 and 0x3800 are no longer the same preview)
                rgba[i * 4 + c] = pd_f2b(v);
            }
        }
    } else if (f32) {
        const float *sf = (const float *)map;
        int one = fmt == VK_FORMAT_R32_SFLOAT;
        for (size_t i = 0; i < npx; i++) {
            if (one) { uint8_t v = pd_f2b(sf[i]); rgba[i * 4 + 0] = v; rgba[i * 4 + 1] = v; rgba[i * 4 + 2] = v; rgba[i * 4 + 3] = 255; }
            else for (int c = 0; c < 4; c++) rgba[i * 4 + c] = pd_f2b(sf[i * 4 + c]);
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
    if (g_pd_outpath) { vk_save_png(g_pd_outpath, rgba, w, h); return; }  // b272 presdump: explicit output path
    char dir[1400], path[1500];
    int gotd = passdbg_dump_dir(dir, sizeof dir) != NULL;
    if (!gotd) {  // b257: DB10T dumps do not need an armed passdbg frame -> fixed dir <root>/android/passdump_fixed
        static int fx = -1;
        if (fx < 0) { const char *e = getenv("LARECOMP_MLN_DB10T"); fx = e && *e && strcmp(e, "0") != 0; }
        const char *root = fx ? rt_data_root() : NULL;
        if (root && *root) {
            snprintf(dir, sizeof dir, "%s/android/passdump_fixed", root);
            mkdir(dir, 0755);
            gotd = 1;
        }
    }
    if (gotd) {
        if (g_pd_suffix < 0) snprintf(path, sizeof path, "%s/p%03d.png", dir, id);
        else snprintf(path, sizeof path, "%s/p%03d_c%d.png", dir, id, g_pd_suffix);
        vk_save_png(path, rgba, w, h);
    }
}

// b262: LARECOMP_MLN_AWATCH=<hexaddr>[+<hexaddr>...][,max][@free]: after every pass that writes one of these 0x3d
// targets, log its 2-bit alpha histogram (A0/A1/A2/A3 = counts of alpha 0/85/170/255) and mean 10-bit RGB, no PNG.
// Only frames armed through passdbg (passdbg_cli.py req_next) unless @free is given (chain targets written once per
// transition can be watched without an armed frame).
static uint64_t g_aw_sa[8];
static int g_aw_init, g_aw_nsa, g_aw_max = 80, g_aw_n, g_aw_pend, g_aw_free;
static VkImage g_aw_img;
static uint32_t g_aw_w, g_aw_h;
static uint64_t g_aw_cur_sa;
static uint64_t g_awp_sa;
static int g_awp_init, g_awp_on, g_awp_pend, g_awp_n, g_awp_chg;
static VkImage g_awp_img;
static uint32_t g_awp_w, g_awp_h, g_awp_x = 960, g_awp_y = 540;
static uint32_t g_awp_last = 0xFFFFFFFFu;
static VkBuffer g_awp_buf;
static VmaAllocation g_awp_alloc;
// b265: LARECOMP_MLN_AWPIX=<hexaddr>[:x,y]: sample ONE pixel of that 0x3d target after every pass that writes it and
// log only when the value changes (alpha bucket 0..3 + 10-bit RGB).  A 4-byte readback, so it can run all the time
// (used to watch the save-list composite 3d32aee00 through the transition frame: does its alpha drop to 0, and when).
static void awatch_begin(const MlnTexture *mt, MlnVkTex *vt) {
    if (!g_awp_init) {
        g_awp_init = 1;
        const char *e = getenv("LARECOMP_MLN_AWPIX");
        if (e && *e) {
            g_awp_sa = strtoull(e, NULL, 16);
            const char *c = strchr(e, ':');
            if (c) { unsigned xx = 0, yy = 0; if (sscanf(c + 1, "%u,%u", &xx, &yy) == 2) { g_awp_x = xx; g_awp_y = yy; } }
            g_awp_on = 1;
            LOG("[mln] awpix watching sa=%llx at (%u,%u)\n", (unsigned long long)g_awp_sa, g_awp_x, g_awp_y);
        }
    }
    if (g_awp_on && mt && vt && vt->img && mt->format == 0x3d && (uint64_t)mt->storage_addr == g_awp_sa) {
        g_awp_img = vt->img; g_awp_w = vt->w; g_awp_h = vt->h; g_awp_pend = 1;
    }
    if (!g_aw_init) {
        g_aw_init = 1;
        const char *e = getenv("LARECOMP_MLN_AWATCH");
        if (e && *e) {
            char buf[256];
            snprintf(buf, sizeof buf, "%s", e);
            if (strstr(buf, "@free")) g_aw_free = 1;
            char *maxp = strchr(buf, ',');
            if (maxp) { *maxp = 0; int v = atoi(maxp + 1); if (v > 0) g_aw_max = v; }
            char *p = buf;
            while (*p && g_aw_nsa < 8) {
                char *q = strchr(p, '+');
                if (q) *q = 0;
                g_aw_sa[g_aw_nsa++] = strtoull(p, NULL, 16);
                if (!q) break;
                p = q + 1;
            }
        }
    }
    g_aw_pend = 0;
    if (!g_aw_nsa || !mt || !vt || !vt->img || mt->format != 0x3d) return;
    if (!g_aw_free && !passdbg_armed()) return;  // b262: only in an armed passdbg frame (passdbg_cli.py req_next)
    uint64_t sa = (uint64_t)mt->storage_addr;
    int hit = 0;
    for (int i = 0; i < g_aw_nsa; i++) if (g_aw_sa[i] == sa) { hit = 1; break; }
    if (!hit) return;
    g_aw_cur_sa = sa;
    g_aw_img = vt->img; g_aw_w = vt->w; g_aw_h = vt->h; g_aw_pend = 1;
}
static void awatch_flush(void) {
    if (!g_aw_pend) return;
    g_aw_pend = 0;
    if (g_aw_n >= g_aw_max || !g_aw_img || !g_aw_w || !g_aw_h || !have_device()) return;
    VkDeviceSize bytes = (VkDeviceSize)g_aw_w * g_aw_h * 4u;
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
        if (vmaCreateBuffer(g_vk.vma, &bci, &ai, &g_pd_buf, &g_pd_alloc, NULL) != VK_SUCCESS) { g_pd_buf = VK_NULL_HANDLE; g_pd_alloc = NULL; return; }
        g_pd_buf_size = bytes;
    }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy reg;
    memset(&reg, 0, sizeof reg);
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageExtent.width = g_aw_w; reg.imageExtent.height = g_aw_h; reg.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cb, g_aw_img, VK_IMAGE_LAYOUT_GENERAL, g_pd_buf, 1, &reg);
    renderer_flush();
    void *map = NULL;
    if (vmaMapMemory(g_vk.vma, g_pd_alloc, &map) != VK_SUCCESS || !map) return;
    const uint32_t *s32 = (const uint32_t *)map;
    uint64_t n = (uint64_t)g_aw_w * g_aw_h, ca[4] = {0, 0, 0, 0}, sr = 0, sg = 0, sb = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint32_t v = s32[i];
        ca[(v >> 30) & 3u]++;
        sr += v & 0x3FFu; sg += (v >> 10) & 0x3FFu; sb += (v >> 20) & 0x3FFu;
    }
    vmaUnmapMemory(g_vk.vma, g_pd_alloc);
    g_aw_n++;
    LOG("[mln] awatch #%d sa=%llx %ux%u A=%llu/%llu/%llu/%llu RGBmean=%u/%u/%u\n", g_aw_n,
        (unsigned long long)g_aw_cur_sa, g_aw_w, g_aw_h,
        (unsigned long long)ca[0], (unsigned long long)ca[1], (unsigned long long)ca[2], (unsigned long long)ca[3],
        (unsigned)(sr / n), (unsigned)(sg / n), (unsigned)(sb / n));
}

static void awpix_flush(void) {
    if (!g_awp_pend) return;
    g_awp_pend = 0;
    if (!g_awp_img || !g_awp_w || !g_awp_h || !have_device()) return;
    if (!g_awp_buf) {
        VkBufferCreateInfo bci;
        memset(&bci, 0, sizeof bci);
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = 16;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo ai;
        memset(&ai, 0, sizeof ai);
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        if (vmaCreateBuffer(g_vk.vma, &bci, &ai, &g_awp_buf, &g_awp_alloc, NULL) != VK_SUCCESS) { g_awp_buf = VK_NULL_HANDLE; return; }
    }
    uint32_t x = g_awp_x < g_awp_w ? g_awp_x : g_awp_w - 1, y = g_awp_y < g_awp_h ? g_awp_y : g_awp_h - 1;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy reg;
    memset(&reg, 0, sizeof reg);
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageOffset.x = (int32_t)x; reg.imageOffset.y = (int32_t)y;
    reg.imageExtent.width = 1; reg.imageExtent.height = 1; reg.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cb, g_awp_img, VK_IMAGE_LAYOUT_GENERAL, g_awp_buf, 1, &reg);
    renderer_flush();
    void *map = NULL;
    if (vmaMapMemory(g_vk.vma, g_awp_alloc, &map) != VK_SUCCESS || !map) return;
    uint32_t v = *(const uint32_t *)map;
    vmaUnmapMemory(g_vk.vma, g_awp_alloc);
    g_awp_n++;
    if (v != g_awp_last) {
        g_awp_last = v; g_awp_chg++;
        LOG("[mln] awpix #%d(chg %d) sa=%llx %ux%u (%u,%u) A=%u RGB=%u/%u/%u raw=%08x\n", g_awp_n, g_awp_chg,
            (unsigned long long)g_awp_sa, g_awp_w, g_awp_h, x, y, (v >> 30) & 3u, v & 0x3FFu, (v >> 10) & 0x3FFu,
            (v >> 20) & 0x3FFu, v);
    }
}

static void mln_pass_img_dump(void) {
    int id = g_pd_id;
    g_pd_id = -1;
    VkImage img = g_pd_img;
    VkFormat fmt = g_pd_fmt;
    uint32_t w = g_pd_w, h = g_pd_h, lv = g_pd_lv, ly = g_pd_ly;
    int i3 = g_pd_i3_c0;
    VkImage imgs[8]; VkFormat fmts2[8]; uint32_t ws[8], hs[8], lvs[8], lys[8]; uint8_t i3s[8]; int natt = g_pd_natt;
    memcpy(imgs, g_pd_imgs, sizeof imgs); memcpy(fmts2, g_pd_fmts, sizeof fmts2);
    memcpy(ws, g_pd_ws, sizeof ws); memcpy(hs, g_pd_hs, sizeof hs);
    memcpy(lvs, g_pd_lvs, sizeof lvs); memcpy(lys, g_pd_lys, sizeof lys); memcpy(i3s, g_pd_i3, sizeof i3s);
    g_pd_natt = 0;
    g_pd_img = VK_NULL_HANDLE;
    if (id < 0) return;
    static int off = -1;
    if (off < 0) off = env_flag("LARECOMP_MLN_NOPASSPNG");
    if (off) return;
    static int pdm_init;
    if (!pdm_init) {
        pdm_init = 1;
        const char *e = getenv("LARECOMP_MLN_PDUMODE");
        g_pdmode = 0;
        if (e && *e) {
            if (!strcmp(e, "copy")) g_pdmode = 1;
            else if (!strcmp(e, "copyflush")) g_pdmode = 2;
            else if (!strncmp(e, "att", 3)) { g_pdmode = 3; g_pdatt = atoi(e + 3); }
        }
    }
    static int sel_init;
    static int sel[16], nsel;
    if (!sel_init) {
        sel_init = 1;
        const char *e = getenv("LARECOMP_MLN_PDPNG_PASSES");
        if (e && *e) {
            while (*e && nsel < 16) {
                while (*e == ' ' || *e == ',') e++;
                if (!*e) break;
                sel[nsel++] = atoi(e);
                while (*e && *e != ',') e++;
            }
        }
    }
    // b274: selection = pass ordinal list (PDPNG_PASSES) and/or pass content (PDPNG_FS, a draw's fs key8 in this pass)
    int sel_active = (nsel > 0) || g_pdfsel_on;
    if (sel_active) {
        int hit = g_pdfsel_on && g_curpass_pdfsel_hit;
        for (int i = 0; i < nsel; i++) if (sel[i] == id) hit = 1;
        if (!hit) { g_pd_suffix = -1; return; }
    }
    if (g_pdmode == 1 || g_pdmode == 2 || g_pdmode == 3) {
        if (natt < 1) natt = 1;
        for (int i = 0; i < natt && i < 8; i++) {
            if (g_pdmode == 3 && i != g_pdatt) continue;
            g_pd_suffix = i;
            mln_pass_img_dump_one(id, i < 8 && imgs[i] ? imgs[i] : (i == 0 ? img : VK_NULL_HANDLE), i < 8 ? fmts2[i] : fmt,
                                  i < 8 ? ws[i] : w, i < 8 ? hs[i] : h, i < 8 ? lvs[i] : lv, i < 8 ? lys[i] : ly,
                                  i < 8 ? (int)i3s[i] : i3);
        }
        g_pd_suffix = -1;
        if (g_pdmode == 2) renderer_flush();  // one flush after all copies
        return;
    }
    if (sel_active) {
        if (natt < 1) natt = 1;
        for (int i = 0; i < natt && i < 8; i++) {
            g_pd_suffix = i;
            mln_pass_img_dump_one(id, i < 8 && imgs[i] ? imgs[i] : (i == 0 ? img : VK_NULL_HANDLE), i < 8 ? fmts2[i] : fmt,
                                  i < 8 ? ws[i] : w, i < 8 ? hs[i] : h, i < 8 ? lvs[i] : lv, i < 8 ? lys[i] : ly,
                                  i < 8 ? (int)i3s[i] : i3);
        }
        g_pd_suffix = -1;
        return;
    }
    g_pd_suffix = -1;
    mln_pass_img_dump_one(id, img, fmt, w, h, lv, ly, i3);
}

// b271 experiment: LARECOMP_MLN_FLUSHPASS=1 (all) | "3,37,78" (per-frame pass ordinals, 0-based like index.txt):
// renderer_flush() (submit + wait) at the end of those passes. The passdump-armed frame does exactly this after every
// pass (mln_pass_img_dump -> renderer_flush) and its pass images show the water / clear sky that normal frames lack.
static int g_fp_mode = -1, g_fp_passes[32], g_fp_npass, g_fp_cur = -1;
static void fp_flush_check(void) {
    if (g_fp_mode < 0) {
        const char *e = getenv("LARECOMP_MLN_FLUSHPASS");
        g_fp_mode = 0;
        if (e && *e) {
            if (!strcmp(e, "1") || !strcmp(e, "all")) g_fp_mode = 1;
            else {
                const char *p = e;
                while (*p && g_fp_npass < 32) {
                    while (*p == ',' || *p == ' ') p++;
                    if (!*p) break;
                    g_fp_passes[g_fp_npass++] = atoi(p);
                    while (*p && *p != ',') p++;
                }
                if (g_fp_npass) g_fp_mode = 2;
            }
        }
    }
    if (g_fp_mode == 1) { renderer_flush(); return; }
    if (g_fp_mode == 2) {
        for (int i = 0; i < g_fp_npass; i++)
            if (g_fp_passes[i] == g_fp_cur) { renderer_flush(); return; }
    }
}

// ================================================================ other hooks
static void vk_scope_close_flush(void) {
    extern void vk_pass_barrier_export(VkCommandBuffer cb);
    g_scope_close_pending = 0;
    g_scope_merge_flushes++;
    if (vk_rendering_active()) {
        VkCommandBuffer cb = vk_cmd();
        vk_end_rendering(cb);
        g_bar_pending = 0;
        g_rb_valid = 0;
        VDBG("end_render end_rendering ok\n");
        vk_pass_barrier_export(cb);  // b423: scoped via LARECOMP_VK_BARRIER=scoped, else full barrier as before
        if (g_gpuprof_frame) vk_gp_note(cb, "mln close");
        g_bar_pending = 1;    // b285: a guest barrier right after this exact duplicate has no GPU work between
        g_guest_bar_pending = 0;  // b299: any deferred guest barrier is subsumed by this full pass barrier
        uint32_t wbn = g_wb_nscope;
        mln_wb_queue_scope(cb);  // b199: copy eligible colour targets out for the CPU (before passdbg dump/present)
        if (wbn) g_bar_pending = 0;  // write-back queued its own barrier + copy
        VDBG("end_render barrier ok\n");
    } else {
        mln_wb_scope_reset();
    }
    g_rb_acnt = 0; g_fb_n = 0; g_fb_pass_n = 0;
    g_rb_valid = 0;
    draw_state_reset();
    if (g_pd_id >= 0) mln_pass_img_dump();  // b94: armed-frame pass image -> passdump/f<frame>/p<id>.png
    if (g_db10n) db10_flush();             // b253: DUMPB10 queued 0x3d textures (pass is closed here, copy is legal)
    db10t_flush();                         // b255: DUMPB10T queued 0x3d render targets
    awatch_flush();                        // b262: LARECOMP_MLN_AWATCH alpha/RGB histogram per pass
    awpix_flush();                         // b265: LARECOMP_MLN_AWPIX one-pixel value watcher (change-only log)
    uint32_t up_before = g_tex_uploads;
    vk_tex_flush_pending();
    if (g_tex_uploads != up_before) g_bar_pending = 0;  // texture upload commands happened after the pass barrier
    g_fp_cur++;        // b271 experiment: 0-based per-frame pass ordinal (like index.txt)
    fp_flush_check();  // b271 experiment: LARECOMP_MLN_FLUSHPASS submit+wait at the end of selected passes
    if (g_ffs_on && g_ffs_hit) {  // b275/b276: LARECOMP_MLN_FLUSHFS - submit(+wait) after the matched pass; b277: cb split
        void renderer_submit(void);
        void renderer_cb_split(void);
        if (g_ffs_split) renderer_cb_split();
        else if (g_ffs_nowait) renderer_submit();
        else renderer_flush();
    }
}
static void vk_end_render_inner(void *u, uint32_t scope_id) {
    (void)u; (void)scope_id;
    g_hook_end++;
    int pd_armed0 = passdbg_armed();
    passdbg_pass_end();  // (pass debugger: close the passdump pass; no-op unless armed)
    if (!vk_on() || !have_device()) return;
    ring_push(4, 0, 0, 0, 0);
    VDBG("end_render active=%d\n", (int)vk_rendering_active());
    if (g_scope_close_pending) { vk_scope_close_flush(); return; }
    if (vk_rendering_active() && scope_merge_enabled() && g_rb_valid && !wb_scope_has_eligible() && !pd_armed0 &&
        !(g_ffs_on && g_ffs_hit) && g_fp_mode == 0 && !vk_tex_any_pending()) {
        // b416: keep the pass open; front-end of the next scope either adopts this pass (same attachments) or flushes.
        g_scope_close_pending = 1;
        g_scope_merge_tries++;
        g_fb_n = 0; g_fb_pass_n = 0;
        draw_state_reset();
        return;
    }
    vk_scope_close_flush();
}
static void vk_end_render(void *u, uint32_t scope_id) {
    int pfo = pf_on();
    uint64_t t0 = pfo ? pf_now() : 0;
    vk_end_render_inner(u, scope_id);
    if (pfo) pf_end_ns += pf_now() - t0;
}

static void vk_update_uniform(void *u, uint64_t dst_addr, uint32_t size, const void *src) {
    (void)u;
    g_hook_uniform++;
    // b285: CPU memcpy only (no GPU command): a pending barrier stays the last GPU op
    if (!vk_on() || !dst_addr || !src || !size) return;
    int pfo = pf_on();
    uint64_t pft = pfo ? pf_now() : 0;
    memcpy((void *)(uintptr_t)dst_addr, src, size);  // MLN address identity: the guest address is the host storage
    span_invalidate(dst_addr, size);                 // earlier snapshots of this range stay valid for earlier draws
    if (g_mln_cc_capture) mln_cc_event_update(dst_addr, src, size);
    if (pfo) pf_uniform_ns += pf_now() - pft;
}

// b115: NVN ReportCounter parity (exec.c CMD_REPORT_COUNTER): out[0] = counter value, out[1] = GPU timestamp
// (ns * 384/625 ticks). The old stub wrote out[0] = 0 for every type: type 1 is SAMPLES_PASSED, the game's occlusion
// test - a zero told it everything it tested was hidden, and what it thinks hidden it stops animating; the timestamp
// word was never written. Frozen: one value per presented frame (the game's dynamic resolution stays put, as NVN).
static void vk_report_counter(void *u, uint32_t type, uint64_t addr) {
    (void)u;
    g_hook_counter++;
    if (g_mln_cc_capture) { mln_cc_event_report(type, addr); return; }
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
    if (g_scope_close_pending) vk_scope_close_flush();
    // b299: inside a render pass, the pass-end full barrier (vk_end_render) covers ordering; a full barrier here
    // splits the classic render pass / costs ~85us on Maleoon.  Legacy ignores CMD_BARRIER too; color-feedback
    // dependencies inside a pass are handled by vk_feedback_prepare snapshots.
    if (vk_rendering_active()) { g_bar_inpass_skip++; return; }
    if (g_bar_pending) { pf_barskip++; return; }  // b281: same barrier again with no GPU work between
    static int nobar = -1;
    if (nobar < 0) { const char *e = getenv("LARECOMP_MLN_NOBARRIER"); nobar = e && *e && atoi(e) != 0; }
    if (nobar) { pf_barskip++; return; }  // A/B: are the guest's barriers already implied by our pass/dispatch barriers?
    // b299: defer until the next GPU op / pass boundary (many barriers are followed by no GPU work).
    g_guest_bar_pending = 1;
}

static const MlnLowerHooks g_hooks = {
    .user = NULL,
    .begin_render = vk_begin_render,
    .end_render = vk_end_render,
    .clear_color = vk_clear_color,
    .clear_depth_stencil = vk_clear_depth_stencil,
    .clear_texture = vk_clear_texture,
    .copy_buffer_to_texture = vk_copy_buffer_to_texture,
    .draw = vk_draw,
    .dispatch = vk_dispatch,
    .update_uniform = vk_update_uniform,
    .report_counter = vk_report_counter,
    .barrier = vk_barrier,
};

// b680: mln mode's Vulkan lowering runs as a debug shadow frame next to the direct Maleoon renderer, and can be
// switched off/limited from the outside: mln_vk_shadow_level() (LARECOMP_MLN_VK_SHADOW, see mln.h / mln_backend.c).
//   1 = full Vulkan lowering (default)      0 = off (direct only)      2 = compute only (graphics hooks are no-ops)
// Only mln mode has a shadow frame; in the vulkan backend this is always 1 (its Vulkan lowering is the real renderer).
// Legacy alias kept in mln_vk_shadow_level(): LARECOMP_MLN_DIRECT_ONLY=1 -> off, =2 -> compute only.
static int mlnDirectOnlyMode(void) { return mln_vk_shadow_level(); }
static void cs_begin_render(void *u, const MlnRenderTargets *rt, uint32_t id) { (void)u; (void)rt; (void)id; }
static void cs_end_render(void *u, uint32_t id) { (void)u; (void)id; }
static void cs_clear_color(void *u, uint32_t index, const float color[4], uint32_t mask, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    (void)u; (void)index; (void)color; (void)mask; (void)sx; (void)sy; (void)sw; (void)sh;
}
static void cs_clear_depth(void *u, uint32_t depth_enable, float depth, uint32_t stencil, uint32_t stencil_mask,
                           int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    (void)u; (void)depth_enable; (void)depth; (void)stencil; (void)stencil_mask; (void)sx; (void)sy; (void)sw; (void)sh;
}
static void cs_clear_texture(void *u, MlnTexture *t, const MlnTextureView *v, bool has_view, const int32_t region[6],
                             const float color[4], uint32_t mask) {
    (void)u; (void)t; (void)v; (void)has_view; (void)region; (void)color; (void)mask;
}
static void cs_copy_buf_tex(void *u, uint64_t src, MlnTexture *t, const MlnTextureView *v, bool has_view,
                            const int32_t region[6], uint64_t row_stride, uint64_t image_stride) {
    (void)u; (void)src; (void)t; (void)v; (void)has_view; (void)region; (void)row_stride; (void)image_stride;
}
static void cs_draw(void *u, const MlnLowerDraw *d, const MlnLowerState *st) { (void)u; (void)d; (void)st; }
static const MlnLowerHooks g_hooks_cs = {
    .user = NULL,
    .begin_render = cs_begin_render,
    .end_render = cs_end_render,
    .clear_color = cs_clear_color,
    .clear_depth_stencil = cs_clear_depth,
    .clear_texture = cs_clear_texture,
    .copy_buffer_to_texture = cs_copy_buf_tex,
    .draw = cs_draw,
    .dispatch = vk_dispatch,
    .update_uniform = vk_update_uniform,
    .report_counter = vk_report_counter,
    .barrier = vk_barrier,
};
static MlnLowerer g_low_cs;
static int g_low_cs_init;

// Lower a finalized MLN command buffer through the Vulkan hooks.
uint32_t mlnVkLower(MlnCmdBuffer *cb) {
    int pfo = pf_on();
    uint64_t ctt0 = ct_on() ? pf_now() : 0;
    {
        static long gp_at = -2;
        if (gp_at == -2) { const char *e = getenv("LARECOMP_MLN_GPUPROF_AT"); gp_at = (e && *e) ? atol(e) : -1; }
        if (gp_at >= 0 && (long)g_frames >= gp_at && g_prev_frame_scopes >= 80) g_gpuprof_frame = true;  // b427: first steady gameplay frame >= target (load frames have ~30 scopes)
    }
    if (g_scope_close_pending) vk_scope_close_flush();
    if (pfo) pf_note_gap(0);
    g_mln_low_prof = pfo;
    uint64_t pfl0 = pfo ? pf_now() : 0, pft;
    g_guest_bar_pending = 0;
    g_dp_call++;
    g_dp_idx = 0;
    if (!g_low_init) {
        mlnLowererInit(&g_low, &g_hooks);
        g_low_init = 1;
    }
    VDBG("lower enter cb=%p\n", (void *)cb);
    if (!cb) return 0;
    {   // b59 guard: only walk buffers we created (a corrupt handle crashed apply_op on op->hdr.code)
        // b371: QueueSubmit now lowers with the shim lock released; take it briefly for the frozen-LRU lookup.
        extern bool mlnShimCmdRegistered(const MlnCmdBuffer *);
        extern void mlnShimCmdLock(void), mlnShimCmdUnlock(void);
        mlnShimCmdLock();
        int known = mlnShimCmdRegistered(cb);
        mlnShimCmdUnlock();
        if (!known) { LOG("[mln] lower: cb %p is not one of ours, skipped\n", (void *)cb); return 0; }
    }
    if (cb->op_count > cb->op_cap || (cb->op_count && !cb->ops)) {
        LOG("[mln] lower: bad cb %p ops=%p n=%u cap=%u\n", (void *)cb, (void *)cb->ops, cb->op_count, cb->op_cap);
        return 0;
    }
    if (mlnDirectOnlyMode() == 0) {  // b680: vk shadow off (LARECOMP_MLN_VK_SHADOW=0): only the direct bridge consumes the command buffer
        if (mlnDirectShadowEnabled()) mlnDirectShadowRun(g_frames, cb);
        if (ctt0) ct_lower_ns += pf_now() - ctt0;
        return 0;
    }
    pft = pfo ? pf_now() : 0;
    g_bar_pending = 0;
    draw_state_reset();
    if (!g_mln_cc_skip_dyn) vk_tex_refresh_dyn();  // b96: re-upload CPU-rewritten (linear) textures whose guest bytes changed
    if (pfo) { pf_dyn_ns += pf_now() - pft; pft = pf_now(); }
    mln_wb_drain(vk_completed_seq());  // b199: land finished texture write-backs (frees slots too)
    if (pfo) { pf_wb_ns += pf_now() - pft; pft = pf_now(); }
    la_submit_begin();     // b120: LARECOMP_MLN_DLOGALL per-submission draw log
    MlnLowerer *low_use = &g_low;
    if (mlnDirectOnlyMode() == 2) {  // b680: vk shadow compute-only (LARECOMP_MLN_VK_SHADOW=compute)
        if (!g_low_cs_init) { mlnLowererInit(&g_low_cs, &g_hooks_cs); g_low_cs_init = 1; }
        low_use = &g_low_cs;
    }
    uint32_t r = mlnLowerSubmit(low_use, cb);
    if (pfo) { pf_lowersubmit_ns += pf_now() - pft; pft = pf_now(); }
    // b478: optional shadow lowering to native Maleoon API on one selected frame (direct backend bring-up)
    if (mlnDirectShadowEnabled()) {
        mlnDirectShadowRun(g_frames, cb);
        if (pfo) { pf_lowersubmit_ns += pf_now() - pft; pft = pf_now(); }
    }
    // b246: diagnostic - scopes that dropped a sampled depth attachment (Vulkan feedback-loop avoidance).
    if (g_low.feedback_depth_drops) {
        static uint32_t fb_logs;
        if (fb_logs < 8) { fb_logs++; LOG("[mln] depth-feedback drop scopes=%u\n", g_low.feedback_depth_drops); }
    }
    la_submit_end();
    if (pfo) { pf_lower_ns += pf_now() - pfl0; pf_last_hook_end = pf_now(); }
    VDBG("lower done r=%u\n", r);
    if (ctt0) ct_lower_ns += pf_now() - ctt0;
    return r;
}

// ---- frame submit / present (S11)
static uint32_t g_presents, g_presfail;  // g_frames is declared above (shared with draw_dump_state)
void mlnVkSubmitFrame(void) {
    if (!vk_on() || !have_device()) return;
    if (mlnDirectOnlyMode() == 0) {  // b680: vk shadow off -> no Vulkan lowering ran this frame -> only direct frame-end + frame bookkeeping
        uint64_t cd0 = ct_on() ? pf_now() : 0;  // b750: count the direct frame submit (SG/QueueSubmit) as submit, not other
        if (mlnDirectShadowEnabled()) mlnDirectShadowFrameEnd();
        if (cd0) ct_sub_ns += pf_now() - cd0;
        g_frames++;
        g_prev_frame_scopes = g_frame_scopes;
        g_frame_scopes = 0;
        g_fp_cur = -1;
        return;
    }
    int pfo = pf_on();
    uint64_t ctt0 = ct_on() ? pf_now() : 0;
    if (g_scope_close_pending) vk_scope_close_flush();
    if (pfo) pf_note_gap(1);
    uint64_t pft = pfo ? pf_now() : 0;
    g_bar_pending = 0;
    g_guest_bar_pending = 0;
    if (g_cswb_npend) cswb_drain();
    mln_wb_drain(vk_completed_seq());
    VDBG("submit_frame active=%d\n", (int)vk_rendering_active());
    ring_push(4, 0, 0, 0, 0);
    if (vk_rendering_active()) {
        VkCommandBuffer cb = vk_cmd();
        vk_end_rendering(cb);
        g_rb_valid = 0;
        vk_full_barrier(cb);
        g_guest_bar_pending = 0;
        mln_wb_queue_scope(cb);
    } else {
        mln_wb_scope_reset();
    }
    plan_flush_cached();
    if (mlnDirectShadowEnabled()) mlnDirectShadowFrameEnd();  // b509: submit the DIRECT frame's pass batch (one SG)
    g_frames++;
    g_prev_frame_scopes = g_frame_scopes;
    g_frame_scopes = 0;
    g_fp_cur = -1;  // b271 experiment: next frame restarts the pass ordinal
    {
        // b464 experiment: hand the lowered game command buffer to the Vulkan submit worker now instead of leaving
        // it in the present submission; the worker can process the big vkQueueSubmit2 while the guest proceeds to
        // its present call (where only the small window pass submission remains).
        static int early_sub = -1;
        if (early_sub < 0) { const char *e = getenv("LARECOMP_MLN_EARLY_SUBMIT"); early_sub = e && *e && atoi(e) != 0; }
        if (early_sub && !g_mln_cc_capture && !g_mln_cc_skip_dyn) { extern void renderer_submit(void); renderer_submit(); }
    }
    VDBG("submit_frame ok frames=%u\n", g_frames);
    if (pfo) { pf_submitframe_ns += pf_now() - pft; pf_last_hook_end = pf_now(); }
    if (ctt0) ct_sub_ns += pf_now() - ctt0;
}
// b465: MLN frame command cache (see declarations near the top).
#define MLN_CC_MAX 6
enum { CC_EV_UPDATE = 1, CC_EV_SPAN, CC_EV_SNAP, CC_EV_PLAN, CC_EV_REPORT, CC_EV_COMPUTE };
typedef struct CcCompute {
    uint64_t program;
    uint32_t gx, gy, gz;
    MlnLowerState st;
} CcCompute;
typedef struct CcEvent {
    uint8_t kind;
    uint8_t _pad[3];
    uint32_t size;
    uint64_t a, b, c, d;
    void *ptr;
} CcEvent;
typedef struct CmdCacheEntry {
    uint64_t key;
    int var;
    int ready;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkBuffer arena_buf;
    VmaAllocation arena_alloc;
    uint8_t *arena_ptr;
    uint64_t arena_size, arena_used;
    CcEvent *ev;
    uint32_t nev, cev;
    uint32_t *wb;
    uint32_t nwb, cwb;
    uint64_t uses;
} CmdCacheEntry;
static CmdCacheEntry *g_cc_entries[MLN_CC_MAX];
static int g_cc_n;
static int g_cc_need_inval;
static uint64_t g_cc_hits, g_cc_misses, g_cc_fail, g_cc_replays, g_cc_caps, g_cc_evtotal, g_cc_spanbytes, g_cc_snapbytes;

static int mln_cc_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_MLN_CMDCACHE");
        on = e && *e && atoi(e) != 0;
        if (on) LOG("[mln] cmdcache: enabled (b465 experimental)\n");
    }
    return on;
}

static uint64_t cc_arena_mb(void) {
    static uint64_t mb;
    if (!mb) {
        const char *e = getenv("LARECOMP_MLN_CMDCACHE_MB");
        mb = (e && *e) ? strtoull(e, NULL, 0) : 64;
        if (mb < 8) mb = 8;
        if (mb > 256) mb = 256;
    }
    return mb;
}

static void cc_free_event_payload(CcEvent *ev) {
    if (!ev->ptr) return;
    if (ev->kind == CC_EV_UPDATE || ev->kind == CC_EV_SNAP || ev->kind == CC_EV_COMPUTE) free(ev->ptr);
    ev->ptr = NULL;
}
static void cc_entry_destroy(CmdCacheEntry *e) {
    if (!e) return;
    for (uint32_t i = 0; i < e->nev; i++) cc_free_event_payload(&e->ev[i]);
    free(e->ev);
    free(e->wb);
    if (g_vk.dev) {
        if (e->pool) vkDestroyCommandPool(g_vk.dev, e->pool, NULL);
        if (e->arena_buf) vmaDestroyBuffer(g_vk.vma, e->arena_buf, e->arena_alloc);
    }
    free(e);
}
void mlnCmdCacheInvalidateAll(const char *why) {
    if (g_mln_cc_capture) { CC_FAIL(5); g_cc_need_inval = 1; return; }
    if (!g_cc_n) return;
    uint64_t last = vk_pending_seq();
    if (last > 1 && g_vk.dev) vk_wait_seq(last - 1);
    int n = g_cc_n;
    for (int i = 0; i < g_cc_n; i++) cc_entry_destroy(g_cc_entries[i]);
    g_cc_n = 0;
    g_cc_need_inval = 0;
    LOG("[mln] cmdcache: invalidated %d entries (%s)\n", n, why ? why : "?");
}

static CcEvent *cc_push(CmdCacheEntry *e, int kind, uint32_t size) {
    if (!e) return NULL;
    if (e->nev >= e->cev) {
        uint32_t nc = e->cev ? e->cev * 2 : 1024;
        if (nc > (1u << 21)) { CC_FAIL(6); return NULL; }
        CcEvent *nv = (CcEvent *)realloc(e->ev, (size_t)nc * sizeof *nv);
        if (!nv) { CC_FAIL(7); return NULL; }
        e->ev = nv; e->cev = nc;
    }
    CcEvent *ev = &e->ev[e->nev++];
    memset(ev, 0, sizeof *ev);
    ev->kind = (uint8_t)kind;
    ev->size = size;
    return ev;
}
static int cc_arena_off(CmdCacheEntry *e, uint64_t size, uint64_t align, uint64_t *off) {
    if (align < 16) align = 16;
    uint64_t o = (e->arena_used + align - 1) & ~(align - 1);
    if (o + size > e->arena_size) return 0;
    e->arena_used = o + size;
    *off = o;
    return 1;
}
static VkSpan mln_cc_transient_alloc(uint64_t size, uint64_t align, const void *copy_src, int is_copy) {
    CmdCacheEntry *e = (CmdCacheEntry *)g_mln_cc_cur;
    if (!e) return (VkSpan){0};
    if (size < 16) size = 16;
    uint64_t off = 0;
    if (!cc_arena_off(e, size, align, &off)) { CC_FAIL(8); return (VkSpan){0}; }
    VkSpan sp = {e->arena_buf, off, e->arena_ptr + off};
    if (is_copy) {
        CcEvent *ev = cc_push(e, CC_EV_SPAN, (uint32_t)size);
        if (!ev) return (VkSpan){0};
        ev->a = (uint64_t)(uintptr_t)copy_src;
        ev->b = off;
        if (copy_src && size) memcpy(sp.ptr, copy_src, (size_t)size);
        g_cc_spanbytes += size;
    } else {
        CcEvent *ev = cc_push(e, CC_EV_SNAP, (uint32_t)size);
        if (!ev) return (VkSpan){0};
        ev->a = off;
        g_cc_snapbytes += size;
    }
    return sp;
}
static void mln_cc_event_plan(void *pl) {
    CmdCacheEntry *e = (CmdCacheEntry *)g_mln_cc_cur;
    if (!e) return;
    CcEvent *ev = cc_push(e, CC_EV_PLAN, 0);
    if (ev) ev->a = (uint64_t)(uintptr_t)pl;
}
static void mln_cc_event_update(uint64_t dst, const void *src, uint32_t size) {
    CmdCacheEntry *e = (CmdCacheEntry *)g_mln_cc_cur;
    if (!e || !size) return;
    CcEvent *ev = cc_push(e, CC_EV_UPDATE, size);
    if (!ev) return;
    void *snap = malloc(size);
    if (!snap) { CC_FAIL(9); return; }
    if (src) memcpy(snap, src, size);
    else memset(snap, 0, size);
    ev->a = dst; ev->b = size; ev->ptr = snap;
}
static void mln_cc_event_report(uint32_t type, uint64_t addr) {
    CmdCacheEntry *e = (CmdCacheEntry *)g_mln_cc_cur;
    if (!e) return;
    CcEvent *ev = cc_push(e, CC_EV_REPORT, 0);
    if (ev) { ev->a = type; ev->b = addr; }
}
static void mln_cc_event_compute(uint64_t program, uint32_t gx, uint32_t gy, uint32_t gz, const MlnLowerState *st) {
    CmdCacheEntry *e = (CmdCacheEntry *)g_mln_cc_cur;
    if (!e || !st) return;
    CcEvent *ev = cc_push(e, CC_EV_COMPUTE, 0);
    if (!ev) return;
    CcCompute *c = (CcCompute *)malloc(sizeof *c);
    if (!c) { CC_FAIL(10); return; }
    memset(c, 0, sizeof *c);
    c->program = program; c->gx = gx; c->gy = gy; c->gz = gz;
    memcpy(&c->st, st, sizeof c->st);
    ev->a = program; ev->b = gx; ev->c = gy; ev->d = gz; ev->ptr = c;
}
static void mln_cc_wb_add(uint32_t idx) {
    CmdCacheEntry *e = (CmdCacheEntry *)g_mln_cc_cur;
    if (!e) return;
    if (e->nwb >= e->cwb) {
        uint32_t nc = e->cwb ? e->cwb * 2 : 16;
        if (nc > 4096) { CC_FAIL(11); return; }
        uint32_t *nv = (uint32_t *)realloc(e->wb, (size_t)nc * sizeof *nv);
        if (!nv) { CC_FAIL(12); return; }
        e->wb = nv; e->cwb = nc;
    }
    e->wb[e->nwb++] = idx;
}
static int cc_capture_snapshots(CmdCacheEntry *e) {
    for (uint32_t i = 0; i < e->nev; i++) {
        CcEvent *ev = &e->ev[i];
        if (ev->kind != CC_EV_SNAP || ev->ptr || !ev->size) continue;
        uint8_t *s = (uint8_t *)malloc(ev->size);
        if (!s) { CC_FAIL(13); return 0; }
        memcpy(s, e->arena_ptr + ev->a, ev->size);
        ev->ptr = s;
    }
    return 1;
}
// Execute the recorded per-frame recipe.  capture_frame=1 skips the CPU side effects already done by the capture walk
// (update/span/snapshot/plan), only replaying the deferred compute dispatches and report-counter writes.
static int cc_run_events(CmdCacheEntry *e, int capture_frame, int var) {
    for (uint32_t i = 0; i < e->nev; i++) {
        CcEvent *ev = &e->ev[i];
        switch (ev->kind) {
            case CC_EV_UPDATE:
                if (!capture_frame) {
                    if (ev->ptr && ev->size) memcpy((void *)(uintptr_t)ev->a, ev->ptr, ev->size);
                    span_invalidate(ev->a, ev->size);
                }
                break;
            case CC_EV_SPAN:
                if (!capture_frame && ev->size) {
                    memcpy(e->arena_ptr + ev->b, (const void *)(uintptr_t)ev->a, ev->size);
                }
                break;
            case CC_EV_SNAP:
                if (!capture_frame && ev->ptr && ev->size) memcpy(e->arena_ptr + ev->a, ev->ptr, ev->size);
                break;
            case CC_EV_PLAN:
                if (!capture_frame) {
                    MlnPlan *pl = (MlnPlan *)(uintptr_t)ev->a;
                    if (!pl) return 0;
                    if (!pl->var[var].ready) {
                        if (pl->bytes) {
                            if (!plan_store_alloc(pl->bytes, &pl->var[var])) return 0;
                        } else {
                            pl->var[var] = g_plan_novar;
                        }
                    }
                    if (pl->has_dyn && !plan_update_data_rec(pl, pl->var[var].ptr, var)) return 0;
                    if (pl->has_dyn && g_plan_pending) pl->upd_seq[var] = g_plan_pending;
                }
                break;
            case CC_EV_REPORT:
                vk_report_counter(NULL, (uint32_t)ev->a, ev->b);
                break;
            case CC_EV_COMPUTE: {
                CcCompute *c = (CcCompute *)ev->ptr;
                if (c) vk_dispatch(NULL, c->program, c->gx, c->gy, c->gz, &c->st);
                break;
            }
            default: break;
        }
    }
    return 1;
}
static int cc_new_entry(CmdCacheEntry *e, uint64_t key, int var) {
    memset(e, 0, sizeof *e);
    e->key = key; e->var = var;
    e->arena_size = cc_arena_mb() << 20;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             .size = e->arena_size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    memset(&info, 0, sizeof info);
    VkResult r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->arena_buf, &e->arena_alloc, &info);
    if (r != VK_SUCCESS || !info.pMappedData) {
        LOG("[mln] cmdcache: arena alloc failed (%d, %llu MB)\n", (int)r, (unsigned long long)(e->arena_size >> 20));
        if (r == VK_SUCCESS) vmaDestroyBuffer(g_vk.vma, e->arena_buf, e->arena_alloc);
        e->arena_buf = VK_NULL_HANDLE; e->arena_alloc = VK_NULL_HANDLE;
        return 0;
    }
    e->arena_ptr = (uint8_t *)info.pMappedData;
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g_vk.qfam};
    if (vkCreateCommandPool(g_vk.dev, &pi, NULL, &e->pool) != VK_SUCCESS) { e->pool = VK_NULL_HANDLE; return 0; }
    VkCommandBufferAllocateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = e->pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vkAllocateCommandBuffers(g_vk.dev, &ci, &e->cb) != VK_SUCCESS) { e->cb = VK_NULL_HANDLE; return 0; }
    VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = 0};
    if (vkBeginCommandBuffer(e->cb, &cbi) != VK_SUCCESS) return 0;
    return 1;
}
static CmdCacheEntry *cc_lookup(uint64_t key, int var) {
    for (int i = 0; i < g_cc_n; i++) {
        CmdCacheEntry *e = g_cc_entries[i];
        if (e->ready && e->key == key && e->var == var) return e;
    }
    return NULL;
}
static uint64_t cc_min_draws(void) {
    static uint64_t v;
    if (!v) {
        const char *e = getenv("LARECOMP_MLN_CMDCACHE_MIN_OPS");
        v = (e && *e) ? strtoull(e, NULL, 0) : 5000;
        if (v == 0) v = 5000;
        LOG("[mln] cmdcache: min ops/frame=%llu\n", (unsigned long long)v);
    }
    return v;
}
static uint64_t cc_mix_cb(uint64_t h, const MlnCmdBuffer *cb, int depth) {
    if (!cb || depth > 16) return h;
#define CCMIX(v) do { h ^= (uint64_t)(v); h *= 1099511628211ull; } while (0)
    uint32_t n = cb->op_count;
    CCMIX(n);
    if (cb->ops) {
        for (uint32_t i = 0; i < n; i++) {
            const MlnOp *op = &cb->ops[i];
            uint32_t sz = op->hdr.size ? op->hdr.size : (uint32_t)sizeof(MlnOp);
            if (sz > sizeof(MlnOp)) sz = (uint32_t)sizeof(MlnOp);
            if (op->hdr.code == MLN_OP_CALL) {
                CCMIX(op->hdr.code);
                h = cc_mix_cb(h, op->call.sub, depth + 1);
            } else {
                const uint8_t *p = (const uint8_t *)op;
                for (uint32_t k = 0; k < sz; k++) { h ^= p[k]; h *= 1099511628211ull; }
            }
        }
    }
#undef CCMIX
    return h;
}
static uint64_t cc_cb_ops(const MlnCmdBuffer *cb, int depth) {
    if (!cb || depth > 16) return 0;
    uint64_t t = cb->op_count;
    if (cb->ops) for (uint32_t i = 0; i < cb->op_count; i++)
        if (cb->ops[i].hdr.code == MLN_OP_CALL) t += cc_cb_ops(cb->ops[i].call.sub, depth + 1);
    return t;
}
static uint64_t cc_frame_key(MlnCmdBuffer **cbs, uint32_t n, int var) {
    uint64_t h = 1469598103934665603ull;
#define CCMIX(v) do { h ^= (uint64_t)(v); h *= 1099511628211ull; } while (0)
    CCMIX(n); CCMIX(var);
    for (uint32_t i = 0; i < n; i++) h = cc_mix_cb(h, cbs[i], 0);
#undef CCMIX
    return h ? h : 1;
}
// Refresh CPU-rewritten textures into the upload CB (submitted ahead of the cached graphics CB).
static void cc_refresh_into_upload(void) {
    VkCommandBuffer ucb = vk_upload_cmd();
    vk_set_cmd_override(ucb);
    vk_tex_refresh_dyn();
    vk_set_cmd_override(NULL);
}
static void cc_frame_tail_only(void) {
    g_bar_pending = 0;
    g_guest_bar_pending = 0;
    if (vk_rendering_active()) {
        VkCommandBuffer cb = vk_cmd();
        vk_end_rendering(cb);
        g_rb_valid = 0;
        vk_full_barrier(cb);
        g_guest_bar_pending = 0;
        mln_wb_queue_scope(cb);
    } else {
        mln_wb_scope_reset();
    }
    plan_flush_cached();
}
static void cc_attach_to_submit(CmdCacheEntry *e, int capture_frame) {
    int var = e->var;
    int ok = cc_run_events(e, capture_frame, var);
    if (!ok) {
        LOG("[mln] cmdcache: event replay failed (plan data) - frame may be incomplete\n");
    }
    VkCommandBuffer live = vk_cmd();
    for (uint32_t i = 0; i < e->nwb; i++) {
        uint32_t idx = e->wb[i];
        if (idx < g_ntex) mln_wb_queue_one(&g_tex[idx], live);
    }
    vk_set_pre_cb(e->cb);
    e->uses++;
}
// Replay a cached frame: refresh plans/VB/IB/UD updates and deferred compute into the live main CB, then hand the
// cached graphics CB to vk_submit_extra as the pre-main command buffer.
static int cc_frame_replay(CmdCacheEntry *e) {
    uint64_t t0 = ct_on() ? pf_now() : 0;
    int var = e->var;
    if (var != g_plan_var) {
        LOG("[mln] cmdcache: variant mismatch entry=%d plan=%d\n", var, g_plan_var);
        return 0;
    }
    g_mln_cc_skip_dyn = 1;
    mln_wb_drain(vk_completed_seq());
    int ok = cc_run_events(e, 0, var);
    if (!ok) { g_mln_cc_skip_dyn = 0; return 0; }
    VkCommandBuffer live = vk_cmd();
    for (uint32_t i = 0; i < e->nwb; i++) {
        uint32_t idx = e->wb[i];
        if (idx < g_ntex) mln_wb_queue_one(&g_tex[idx], live);
    }
    vk_set_pre_cb(e->cb);
    g_mln_cc_skip_dyn = 0;
    g_cc_hits++; g_cc_replays++;
    if (ct_on() && t0) ct_lower_ns += pf_now() - t0;
    return 1;
}

// Entry point from nvnQueueSubmitCommands (replaces the per-CB lowering loop + mlnVkSubmitFrame).
void mlnVkSubmitFrameCBs(MlnCmdBuffer **cbs, uint32_t n) {
    if (mlnDirectOnlyMode() == 0) {  // b680: vk shadow off -> skip the Vulkan lowering + cmdcache; walk each cb through the direct bridge only
        for (uint32_t i = 0; i < n; i++) mlnVkLower(cbs[i]);
        mlnVkSubmitFrame();
        return;
    }
    static int cc_probe_n;
    uint64_t tot_ops = 0, tot_draws = 0;
    for (uint32_t i = 0; i < n; i++) if (cbs[i]) { tot_ops += cc_cb_ops(cbs[i], 0); tot_draws += cbs[i]->draw_count; }
    if (mln_cc_enabled() && cc_probe_n < 8 && tot_ops > 1000) {
        cc_probe_n++;
        LOG("[mln] cmdcache: probe#%d n=%u ops=%llu draws=%llu", cc_probe_n, n,
            (unsigned long long)tot_ops, (unsigned long long)tot_draws);
        for (uint32_t i = 0; i < n && i < 3; i++)
            LOG(" cb%u=%p ops=%u draws=%u passes=%u sealed=%u", i, cbs[i] ? (void *)cbs[i] : NULL,
                cbs[i] ? cbs[i]->op_count : 0u, cbs[i] ? cbs[i]->draw_count : 0u,
                cbs[i] ? cbs[i]->pass_count : 0u, cbs[i] ? cbs[i]->sealed_op_count : 0u);
        LOG("\n");
    }
    int cc_on = mln_cc_enabled() && n > 0 && n <= 256;
    if (cc_on) {
        if (tot_ops < cc_min_draws()) cc_on = 0;
    }
    if (!cc_on) {
        for (uint32_t i = 0; i < n; i++) mlnVkLower(cbs[i]);
        mlnVkSubmitFrame();
        return;
    }
    // plan_frame_sync may reset the plan cache (which invalidates cached entries) and waits for the plan variant.
    plan_frame_sync();
    int var = g_plan_var;
    if (var < 0 || var >= MLN_PLAN_VARIANTS) var = 0;
    uint64_t key = cc_frame_key(cbs, n, var);
    CmdCacheEntry *hit = cc_lookup(key, var);
    if (hit) {
        cc_refresh_into_upload();
        if (cc_frame_replay(hit)) {
            mlnVkSubmitFrame();
            mln_cc_log_stats();
            return;
        }
        // replay prep failed (e.g. allocation): fall through to regular lowering this frame
        g_cc_fail++;
        LOG("[mln] cmdcache: replay prep failed, falling back\n");
    }
    // miss: capture into a new persistent CB
    cc_refresh_into_upload();
    g_cc_misses++;
    if (g_cc_misses <= 4 || (g_cc_misses & 127) == 0) {
        uint64_t td = 0;
        for (uint32_t i = 0; i < n; i++) if (cbs[i]) td += cbs[i]->draw_count;
        LOG("[mln] cmdcache: miss#%llu key=%llx var=%d n=%u draws=%llu\n",
            (unsigned long long)g_cc_misses, (unsigned long long)key, var, n, (unsigned long long)td);
    }
    if (g_cc_n >= MLN_CC_MAX) {
        mlnCmdCacheInvalidateAll("entry limit");
    }
    CmdCacheEntry *e = (CmdCacheEntry *)calloc(1, sizeof *e);
    if (!e || !cc_new_entry(e, key, var)) {
        if (e) cc_entry_destroy(e);
        LOG("[mln] cmdcache: entry alloc failed, regular lowering\n");
        g_mln_cc_skip_dyn = 1;
        for (uint32_t i = 0; i < n; i++) mlnVkLower(cbs[i]);
        mlnVkSubmitFrame();
        g_mln_cc_skip_dyn = 0;
        return;
    }
    g_mln_cc_capture = 1;
    g_mln_cc_cur = e;
    g_mln_cc_fail = 0;
    g_cc_why = 0;
    g_mln_cc_skip_dyn = 1;
    vk_set_cmd_override(e->cb);
    extern VkSpan (*g_vk_transient_hook)(uint64_t, uint64_t, const void *, int);
    g_vk_transient_hook = mln_cc_transient_alloc;
    for (uint32_t i = 0; i < n; i++) mlnVkLower(cbs[i]);
    mlnVkSubmitFrame();  // ends rendering/barrier/wb-queue inside the cached CB and advances frame bookkeeping once
    vk_set_cmd_override(NULL);
    g_vk_transient_hook = NULL;
    g_mln_cc_capture = 0;
    g_mln_cc_cur = NULL;
    g_mln_cc_skip_dyn = 0;
    VkResult er = vkEndCommandBuffer(e->cb);
    if (er != VK_SUCCESS) CC_FAIL(14);
    if (g_mln_cc_fail || g_cc_need_inval) {
        g_cc_fail++;
        LOG("[mln] cmdcache: capture rejected (fail=%d why=%d inval=%d) - re-lowering normally\n", g_mln_cc_fail, g_cc_why, g_cc_need_inval);
        cc_entry_destroy(e);
        if (g_cc_need_inval) mlnCmdCacheInvalidateAll("deferred");
        g_mln_cc_skip_dyn = 1;
        for (uint32_t i = 0; i < n; i++) mlnVkLower(cbs[i]);
        cc_frame_tail_only();  // mlnVkSubmitFrame already did the once-per-frame bookkeeping in capture
        g_mln_cc_skip_dyn = 0;
        mln_cc_log_stats();
        return;
    }
    if (!cc_capture_snapshots(e)) {
        cc_entry_destroy(e);
        g_cc_fail++;
        g_mln_cc_skip_dyn = 1;
        for (uint32_t i = 0; i < n; i++) mlnVkLower(cbs[i]);
        cc_frame_tail_only();
        g_mln_cc_skip_dyn = 0;
        mln_cc_log_stats();
        return;
    }
    e->ready = 1;
    g_cc_entries[g_cc_n++] = e;
    g_cc_caps++;
    g_cc_evtotal += e->nev;
    LOG("[mln] cmdcache: captured key=%llx var=%d cb=%p events=%u wb=%u arena=%lluKB/%lluMB (total entries=%d)\n",
        (unsigned long long)key, var, (void *)e->cb, e->nev, e->nwb,
        (unsigned long long)(e->arena_used >> 10), (unsigned long long)cc_arena_mb(), g_cc_n);
    // the capture frame itself also runs its deferred compute/report + writeback copies + cached CB
    cc_attach_to_submit(e, 1);
    mln_cc_log_stats();
}

static void mln_cc_log_stats(void) {
    static uint64_t last_present;
    extern uint64_t renderer_present_count(void);
    uint64_t pr = renderer_present_count();
    if (last_present && pr < last_present + 64) return;
    last_present = pr;
    if (g_cc_hits || g_cc_misses || g_cc_fail)
        LOG("[mln] cmdcache: hits=%llu misses=%llu caps=%llu fails=%llu replays=%llu entries=%d ev/frame~%llu\n",
            (unsigned long long)g_cc_hits, (unsigned long long)g_cc_misses,
            (unsigned long long)g_cc_caps, (unsigned long long)g_cc_fail,
            (unsigned long long)g_cc_replays, g_cc_n,
            (unsigned long long)(g_cc_caps ? g_cc_evtotal / g_cc_caps : 0));
}

// b272: LARECOMP_MLN_PRESDUMP=<every N>[:<max>]: dry-frame contents of the 1600x900 scene targets at present start.
static void presdump_at_present(void) {
    static int every = -1, maxd, nd;
    if (every < 0) {
        every = 0; maxd = 4;
        const char *e = getenv("LARECOMP_MLN_PRESDUMP");
        if (e && *e) {
            every = atoi(e);
            const char *c = strchr(e, ':');
            if (c) maxd = atoi(c + 1);
            if (every < 1) every = 0;
        }
    }
    if (!every || nd >= maxd || !g_tex || (g_presents % (uint32_t)every) != 0) return;
    const char *root = rt_data_root();
    if (!root || !*root) return;
    char dir[1300], path[1500], req[1300];
    snprintf(req, sizeof req, "%s/android/presdump_req", root);  // trigger file: hdc send .../presdump_req
    {
        FILE *f = fopen(req, "rb");
        if (!f) return;
        fclose(f);
        remove(req);
    }
    snprintf(dir, sizeof dir, "%s/android/presdump", root);
    mkdir(dir, 0755);
    // b608: LARECOMP_MLN_PRESDUMP_EX=1 also dumps the 800x450 lighting-input targets (any colour format), so the
    // direct backend's half-res G-buffer / LUT / fog targets can be compared against the Vulkan reference.
    static int dpex = -1;
    if (dpex < 0) { const char *e = getenv("LARECOMP_MLN_PRESDUMP_EX"); dpex = (e && *e && atoi(e)) ? 1 : 0; }
    int n = 0;
    for (uint32_t i = 0; i < g_ntex; i++) {
        MlnVkTex *e = &g_tex[i];
        if (!e->img || !e->src || !e->has_content || e->levels != 1 || e->layers != 1 || e->is3d || e->depth || e->stencil)
            continue;
        uint32_t nf = e->src->format;
        int ismain = (e->w == 1600 && e->h == 900) && (nf == 0x3f || nf == 0x38 || nf == 0x25 || nf == 0x0a || nf == 0x05);
        // b610: EX now also covers the small LUT / probe chain targets (<= 800x450, any colour format), so the
        // sky/atmosphere LUT outputs can be diffed against the direct backend's dumps.
        int ishalf = dpex && e->w <= 800 && e->h <= 450;
        if (!ismain && !ishalf) continue;
        snprintf(path, sizeof path, "%s/f%u_g%u_%ux%u_%x.png", dir, g_presents, i, e->w, e->h, nf);
        g_pd_outpath = path;
        mln_pass_img_dump_one(900000 + (int)i, e->img, e->fmt, e->w, e->h, 0, 0, 0);
        g_pd_outpath = NULL;
        n++;
    }
    nd++;
    LOG("[mln] presdump #%d pres=%u files=%d\n", nd, g_presents, n);
}

// b456: LARECOMP_MLN_FRAMEDUMP=<every N>[:<max>] dumps the final presented MLN texture (the frame the window is
// about to show) to <root>/android/framedump/f<pres>_<w>x<h>.png, independent of the scene targets' format/size.
// This is the Vulkan-lowering reference image the direct Maleoon lowering will later compare against.
static void framedump_at_present(MlnVkTex *vt) {
    static int every = -1, maxd = 8, nd;
    if (every < 0) {
        every = 0;
        const char *e = getenv("LARECOMP_MLN_FRAMEDUMP");
        if (e && *e) {
            every = atoi(e);
            const char *c = strchr(e, ':');
            if (c) maxd = atoi(c + 1);
            if (maxd < 1) maxd = 1;
            if (every < 1) every = 0;
        }
    }
    if (nd >= maxd || !vt || !vt->img) return;
    const char *root = rt_data_root();
    if (!root || !*root) return;
    // disabled: only poll the trigger file every 8th present, so the debug hook adds no per-frame syscall in benchmarks
    if (!every && (g_presents & 7u) != 0) return;
    char dir[1300], path[1600], req[1300];
    snprintf(req, sizeof req, "%s/android/framedump_req", root);
    int trig = 0;
    FILE *rf = fopen(req, "rb");
    if (rf) { fclose(rf); remove(req); trig = 1; }
    if (!trig && (!every || (g_presents % (uint32_t)every) != 0)) return;
    snprintf(dir, sizeof dir, "%s/android/framedump", root);
    mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/f%u_%ux%u.png", dir, g_presents, vt->w, vt->h);
    g_pd_outpath = path;
    mln_pass_img_dump_one(950000 + nd, vt->img, vt->fmt, vt->w, vt->h, 0, 0, 0);
    g_pd_outpath = NULL;
    nd++;
    LOG("[mln] framedump #%d pres=%u %ux%u vkfmt=%d trigger=%d -> %s\n", nd, g_presents, vt->w, vt->h, (int)vt->fmt, trig, path);
}

void mlnVkPresent(uint64_t guest_tex_handle) {
    if (!vk_on() || !have_device() || !guest_tex_handle) return;
    int pfo = pf_on();
    uint64_t ctt0 = ct_on() ? pf_now() : 0;
    if (g_scope_close_pending) vk_scope_close_flush();
    if (pfo) pf_note_gap(2);
    uint64_t pfw0 = pfo ? pf_now() : 0;
    g_fp_cur = -1;  // b271 experiment: next frame restarts the pass ordinal
    g_bar_pending = 0;
    if (g_cswb_npend) cswb_drain();
    mln_wb_drain(vk_completed_seq());
    VDBG("present enter tex=0x%llx active=%d\n", (unsigned long long)guest_tex_handle, (int)vk_rendering_active());
    if (vk_rendering_active()) {
        VkCommandBuffer cb = vk_cmd();
        vk_end_rendering(cb);
        g_rb_valid = 0;
        vk_full_barrier(cb);
        mln_wb_queue_scope(cb);
    } else {
        mln_wb_scope_reset();
    }
    {   // b49 experiment: count the presented frame (loading overlay lifts, clicks reach the game) without Vulkan present
        static int novk = -1;
        extern void vk_mln_count_frame(void);
        if (novk < 0) { const char *e = getenv("LARECOMP_MLN_NOPRESENT_VK"); novk = e && *e && strcmp(e, "0") != 0; }
        if (novk) { vk_mln_count_frame(); g_presents++; return; }
    }
    MlnTexture *mt = mlnShimTextureOf(guest_tex_handle);
    MlnVkTex *vt = mt ? vk_tex_get(mt) : NULL;
    // b541: direct present: in mln mode the screen shows the MLN direct renderer's image of the window texture;
    // Vulkan lowering keeps running as the shadow frame (dumps above still describe it).  No direct RT yet (first
    // frames) or LARECOMP_MLN_DIRECT_PRESENT=0 -> the Vulkan image is presented as before.
    int dp_on = mlnDirectPresentEnabled();
    const unsigned char *dpx = NULL;
    uint32_t dpw = 0, dph = 0;
    uint64_t ctq0 = (ctt0) ? pf_now() : 0;
    // b748: the rectangle of the presented window texture to show (nvnWindowSetCrop): full texture unless the game
    // crops it (BOTW handheld renders 1280x720 in the top-left of a 1920x1080 window texture and crops to 1280x720).
    extern int g_mln_win_crop[4];
    uint32_t dpsx = 0, dpsy = 0, dpsw = 0, dpsh = 0;
    // b726: fused present: direct readback (maleoon) -> convert straight into the Vulkan staging buffer -> upload/XEG/present.
    uint8_t *dpdst = NULL;
    int dpkind = 0;
    {
        extern int mlnDirectPresentReadback(void *mln_texture, const unsigned char **raw, uint32_t *w, uint32_t *h, int *kind);
        extern int mlnDirectPresentPipelined(void *mln_texture, const unsigned char **raw, uint32_t *w, uint32_t *h, int *kind);
        extern void mlnDirectPresentNoteTex(void *mln_texture);
        extern uint8_t *vk_mln_present_stage(uint32_t w, uint32_t h);
        if (dp_on && mt) {
            // b736 test knobs: PIPE_TEST_SLEEP=ms idles between this frame's submit and the poll wait (does the GPU
            // progress while the CPU sleeps?); PIPE_SKIP_PRESENT=1 keeps the poll wait but skips the Vulkan present.
            { static int t_sl = -1;
              if (t_sl < 0) { const char *e = getenv("LARECOMP_MLN_PIPE_TEST_SLEEP"); t_sl = e ? atoi(e) : 0; }
              if (t_sl > 0) usleep((useconds_t)t_sl * 1000); }
            // b731: pipeline ON -> show the PREVIOUS frame (its readback copy already ran in its own scheduling graph);
            // empty queue / key mismatch falls back to the synchronous readback of the current frame.
            if (mlnDirectPresentPipelined((void *)mt, &dpx, &dpw, &dph, &dpkind) ||
                mlnDirectPresentReadback((void *)mt, &dpx, &dpw, &dph, &dpkind)) {
                dpsx = 0; dpsy = 0; dpsw = dpw; dpsh = dph;
                int cx = g_mln_win_crop[0], cy = g_mln_win_crop[1], cw = g_mln_win_crop[2], ch = g_mln_win_crop[3];
                if (cw > 0 && ch > 0 && cx >= 0 && cy >= 0 && (uint32_t)cx + (uint32_t)cw <= dpw && (uint32_t)cy + (uint32_t)ch <= dph &&
                    ((uint32_t)cw != dpw || (uint32_t)ch != dph)) {
                    dpsx = (uint32_t)cx; dpsy = (uint32_t)cy; dpsw = (uint32_t)cw; dpsh = (uint32_t)ch;
                }
                dpdst = vk_mln_present_stage(dpsw, dpsh);
            }
            mlnDirectPresentNoteTex((void *)mt);
        }
    }
    int dpres = dpdst != NULL;
    static int t_skippres = -1;
    if (t_skippres < 0) { const char *e = getenv("LARECOMP_MLN_PIPE_SKIP_PRESENT"); t_skippres = e && *e && strcmp(e, "0") != 0; }
    if (dpres && t_skippres) dpres = 2;  // timed only: poll wait done, no convert/upload/Vulkan present
    uint64_t ctq1 = (ctt0) ? pf_now() : 0;
    if (ctq0) ct_p_dp_ns += ctq1 - ctq0;
    if (!vt && !dpres) {
        g_presfail++;
        if ((g_presfail & 63) == 1) LOG("[mln] present: no image for tex=0x%llx (frames=%u pres=%u fail=%u)\n",
                                        (unsigned long long)guest_tex_handle, g_frames, g_presents, g_presfail);
        return;
    }
    presdump_at_present();  // b272: LARECOMP_MLN_PRESDUMP (no-op unless set)
    framedump_at_present(vt);  // b456: LARECOMP_MLN_FRAMEDUMP final presented texture
    // all MLN images live in GENERAL; device.c's vk_mln_present_image barriers GENERAL -> SHADER_READ_ONLY and blits
    uint64_t pfvt = pfo ? pf_now() : 0;
    int pfpres = 0;
    if (dpres == 1) {
        extern void mlnDirectPresentConvert(int kind, const unsigned char *src, unsigned char *dst, uint32_t src_w,
                                            uint32_t sx, uint32_t sy, uint32_t w, uint32_t h);
        extern bool vk_mln_present_rgba_go(uint32_t w, uint32_t h);
        mlnDirectPresentConvert(dpkind, dpx, dpdst, dpw, dpsx, dpsy, dpsw, dpsh);
        {   static uint32_t lw, lh; static int lastc = -1; int crop = (dpsw != dpw || dpsh != dph);
            if (crop != lastc || dpsw != lw || dpsh != lh) {
                LOG("[mln] present: source %ux%u at (%u,%u) of %ux%u%s\n", dpsw, dpsh, dpsx, dpsy, dpw, dph,
                    crop ? " (window crop)" : "");
                lastc = crop; lw = dpsw; lh = dpsh;
            }
        }
        {   // b739 debug: LARECOMP_MLN_PIPE_SIG=<start frame> logs a 24x14 luminance signature of the presented image for 1200 frames
            static long sig_from = -2;
            if (sig_from == -2) { const char *e = getenv("LARECOMP_MLN_PIPE_SIG"); sig_from = (e && *e) ? atol(e) : -1; }
            if (sig_from >= 0 && (long)g_frames >= sig_from && (long)g_frames < sig_from + 4000) {
                char hx[24 * 14 * 2 + 2];
                int hp = 0;
                for (int gy = 0; gy < 14; gy++)
                    for (int gx = 0; gx < 24; gx++) {
                        uint32_t x = (uint32_t)((gx + 0.5) * dpsw / 24), y = (uint32_t)((gy + 0.5) * dpsh / 14);
                        const unsigned char *p = dpdst + ((size_t)y * dpsw + x) * 4;
                        unsigned lum = (p[0] * 54 + p[1] * 183 + p[2] * 19) >> 8;
                        hp += snprintf(hx + hp, sizeof hx - (size_t)hp, "%02x", lum > 255 ? 255 : lum);
                    }
                LOG("[mln] sig %u kind=%d %s\n", g_frames, dpkind, hx);
            }
        }
        pfpres = vk_mln_present_rgba_go(dpsw, dpsh) ? 1 : 0;
    }
    if (!pfpres && vt && dpres != 2)
        pfpres = vk_mln_present_image(vt->img, vt->view, (int)VK_IMAGE_LAYOUT_GENERAL, (int)vt->w, (int)vt->h);
    if (pfo) pf_presentvulkan_ns += pf_now() - pfvt;
    if (ctq0) {
        uint64_t now2 = pf_now();
        ct_p_rgba_ns += now2 - ctq1; ct_p_pre_ns += ctq0 - ctt0;
        ctq1 = now2;  // start of post-present section
    }
    {
        static uint32_t dp_ok, dp_fb, dp_n;
        if (dpres) dp_ok++;
        else if (dp_on) dp_fb++;
        if (dp_on && (++dp_n & 127) == 1)
            LOG("[mln] direct present: ok=%u fallback=%u shown=%s\n", dp_ok, dp_fb, dpres ? "mln-direct" : "vulkan");
    }
    {
        extern uint64_t g_presbrk_begin_ns, g_presbrk_record_ns, g_presbrk_end_ns, g_presbrk_submit_ns, g_presbrk_presentkhr_ns;
        static uint64_t acc_b, acc_r, acc_e, acc_s, acc_q; static uint32_t acc_n;
        acc_b += g_presbrk_begin_ns; acc_r += g_presbrk_record_ns; acc_e += g_presbrk_end_ns;
        acc_s += g_presbrk_submit_ns; acc_q += g_presbrk_presentkhr_ns;
        if (++acc_n == 16) {
            if (ct_on()) LOG("[mln] presbrk begin=%.2fms record=%.2fms end=%.2fms(submit=%.2fms qpresent=%.2fms)\n",
                acc_b / 16.0 / 1e6, acc_r / 16.0 / 1e6, acc_e / 16.0 / 1e6, acc_s / 16.0 / 1e6, acc_q / 16.0 / 1e6);
            acc_b = acc_r = acc_e = acc_s = acc_q = 0; acc_n = 0;
        }
    }
    if (pfpres) {
        g_presents++;
        ring_push(7, vt ? vt->w : dpw, vt ? vt->h : dph, (uint64_t)g_frames, 0);
        extern uint64_t renderer_present_count(void);
        passdbg_frame_flush(renderer_present_count());      // pass debugger: write the armed frame's passdump
        passdbg_frame_arm_check(renderer_present_count());  // ... and arm the next frame on request
    } else {
        g_presfail++;
    }
    mln_wb_drain(vk_completed_seq());  // b199: the frame's submission completed -> swizzle its write-backs into the heap
    if (ctq0) ct_p_post_ns += pf_now() - ctq1;
    if ((g_presents & 15) == 1) {
        int pend = 0;
        for (int wi = 0; wi < MLN_WB_SLOTS; wi++) if (g_wb_ent[wi].busy) pend++;
        LOG("[mln] wbstats queued=%llu applied=%llu dropped=%llu bytes=%llu pending=%d biasDraws=%u seq=%llu/%llu\n",
            (unsigned long long)g_wb_stat, (unsigned long long)g_wb_applied, (unsigned long long)g_wb_dropped,
            (unsigned long long)g_wb_bytes, pend, g_bias_draws, (unsigned long long)vk_completed_seq(),
            (unsigned long long)vk_pending_seq());
    }
    if ((g_presents & 15) == 1)
        LOG("[mln] present#%u %ux%u frames=%u fail=%u texup=%u texskip=%u/%u/%u pipes=%u shaders=%u/%u "
            "hooks{b=%u e=%u d=%u dr=%u c=%u u=%u} miss=%u descmiss=%u bdl=%u dumm=%u tb=%u td=%u low{draw=%u idraw=%u scope=%u clr=%u disp=%u call=%u unsup=%u} clrsub=%u gmd=%u rss=%uMB texnew=%u"
            " ms={brctx=%u brnoimg=%u brnodep=%u brnosz=%u brbeg=%u clrnr=%u clrds=%u clrtex=%u cptex=%u descalloc=%u dctx=%u dnr=%u dnoshr=%u dpair=%u dpipe=%u dib=%u disp=%u} ctok=%u"
            " cs{vk=%u/%u fail=%u noprog=%u pipe=%u store=%u kb=%u pend=%d sync=%u wbfail=%u words=%u skip=%u dir=%u}"
            " csT{all=%lums prep=%lums fin=%lums drain=%lums endr=%u}\n",
            g_presents, vt ? vt->w : dpw, vt ? vt->h : dph, g_frames, g_presfail, g_tex_uploads, g_tex_skip_comp, g_tex_skip_fmt, g_tex_skip_size,
            g_npipes, mlnShaderPairCount(), mlnShaderFailCount(), g_hook_begin, g_hook_end, g_hook_draw, g_hook_dispatch,
            g_hook_clear, g_hook_uniform, g_missing, g_desc_miss, g_desc_bindless, g_desc_fix, g_low.stats.texbinds,
            g_low.stats.texdeferred, g_low.stats.draws, g_low.stats.indexed_draws, g_low.stats.scopes, g_low.stats.clears,
            g_low.stats.dispatches, g_low.stats.calls, g_low.stats.unsupported, g_clr_sub, g_gmem_draws, mln_rss_mb(), g_tex_new,
            g_miss_src[MS_BR_CTX], g_miss_src[MS_BR_NOIMG], g_miss_src[MS_BR_NODEPTH], g_miss_src[MS_BR_NOSIZE],
            g_miss_src[MS_BR_BEGIN], g_miss_src[MS_CLR_NOREND], g_miss_src[MS_CLR_DS], g_miss_src[MS_CLRTEX], g_miss_src[MS_CPYTEX],
            g_miss_src[MS_DESC_ALLOC], g_miss_src[MS_DRAW_CTX], g_miss_src[MS_DRAW_NOREND], g_miss_src[MS_DRAW_NOSHD],
            g_miss_src[MS_DRAW_NOPAIR], g_miss_src[MS_DRAW_NOPIPE], g_miss_src[MS_DRAW_IB], g_miss_src[MS_DISPATCH],
            g_clrtex_done, mlnShaderComputeCount(), mlnShaderComputeFailCount(), g_cs_fail, g_cs_noprog, g_cs_pipefail,
            g_cs_store, g_cs_kb, g_cswb_npend, g_cs_wb_sync, g_cs_wb_fail, g_cswb_words, g_cs_skipped, g_cs_direct,
            (unsigned long)(g_cs_ns_all / 1000000ull), (unsigned long)(g_cs_ns_prep / 1000000ull),
            (unsigned long)(g_cs_ns_fin / 1000000ull), (unsigned long)(g_cs_ns_drain / 1000000ull), g_cs_inpass);
    if ((g_presents & 15) == 1)
        LOG("[mln] passdbg skipdraws=%u attdraws=%u\n", g_pd_skipdraws, g_pd_attdraws);  // b218: skipfs/attctl fire counter
    if ((g_presents & 15) == 1)
        LOG("[mln] scopemerge merged=%u tries=%u flushes=%u on=%d\n", g_scope_merges, g_scope_merge_tries,
            g_scope_merge_flushes, scope_merge_enabled());
    if ((g_presents & 15) == 1)
        LOG("[mln] rtfb calls=%llu copies=%llu hits=%llu reuse=%d passcache=%u breaks=%u dc_hits=%u dc_miss=%u dp_hits=%u dp_alloc=%u smp=%u drain_wait=%llu drain_skip=%llu plan{hit=%u miss=%u upd=%u skip=%u ds=%u fail=%u afail=%u admitfail=%u wait=%u bytes=%.1fMB n=%u reset=%u}\n",
            (unsigned long long)g_rtfb_calls, (unsigned long long)g_rtfb_copies, (unsigned long long)g_rtfb_hits,
            g_rtfb_reuse, g_fb_pass_n, g_rb_breaks, g_dc_hits, g_dc_miss, g_dp_hits, g_dp_allocs, g_nsmp,
            (unsigned long long)g_drain_waits, (unsigned long long)g_drain_skips,
            g_plan_hits, g_plan_miss, g_plan_upd, g_plan_skip, g_plan_ds_alloc, g_plan_fail, g_plan_allocfail,
            g_plan_admit_fail, g_plan_waits, (double)g_plan_bytes / (1024.0 * 1024.0), g_plans_n, g_plan_resets);
    if ((g_presents & 15) == 1) {
        extern void mlnShimFrozenStats(uint64_t *, uint64_t *, uint64_t *, uint64_t *, uint32_t *, uint32_t *);
        uint64_t fu = 0, fe = 0, fr = 0, fh = 0; uint32_t fn = 0, fc = 0;
        mlnShimFrozenStats(&fu, &fe, &fr, &fh, &fn, &fc);
        LOG("[mln] cbmap frozen=%u/%u unresolved=%llu evict=%llu recent=%llu hits=%llu\n", fn, fc,
            (unsigned long long)fu, (unsigned long long)fe, (unsigned long long)fr, (unsigned long long)fh);
    }
    if ((g_presents & 15) == 1)
        LOG("[mln] rtstats calls=%u arrColorSlots=%u layerView=%u(layerNZ=%u) lvlView=%u dupPass=%u depthArr=%u depthLayer=%u depthLvl=%u txbindView=%u arrtex=%u rtslice=%u\n",
            g_prt_calls, g_prt_arr, g_prt_layer, g_prt_layernz, g_prt_lvl, g_prt_dup, g_prt_darr, g_prt_dlayer, g_prt_dlvl, g_prt_txbv, g_arrtex_n, g_rtslice_views);
    if ((g_presents & 15) == 1)
        LOG("[mln] probe2 dupPasses=%u dupDraws=%u (both=%u pri=%u sec=%u none=%u) svPasses=%u svDraws=%u (both=%u pri=%u sec=%u none=%u) txv_nz=%u (lrest=%u vrest=%u) txtype=%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            g_dup_passes, g_dup_draws, g_dup_d_both, g_dup_d_pri, g_dup_d_sec, g_dup_d_none,
            g_sv_passes, g_sv_draws, g_sv_both, g_sv_pri, g_sv_sec, g_sv_none, g_txv_nz, g_txv_lrest, g_txv_vrest,
            g_txv_type[0], g_txv_type[1], g_txv_type[2], g_txv_type[3], g_txv_type[4], g_txv_type[5], g_txv_type[6], g_txv_type[7], g_txv_type[8]);
    if ((g_presents & 15) == 1) {   // b192/193: WATCH_FK phase B counters (shim-level binds / binds left / draws while bound
        // + positive control: total binds, binds of FS programs, binds of a wkprog pointer, finalize counts)
        extern void mlnShimWatchStats(uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *);
        extern uint32_t mlnShimWatchFin(uint32_t *, uint32_t *);
        uint32_t wb_ = 0, wu_ = 0, wd_ = 0, wc_ = 0, wf_ = 0, wp_ = 0, fc_ = 0, fw_ = 0;
        mlnShimWatchStats(&wb_, &wu_, &wd_, &wc_, &wf_, &wp_);
        uint32_t wkn_ = mlnShimWatchFin(&fc_, &fw_);
        LOG("[mln] watchfk wbind=%u wunbind=%u wdraw=%u bind_calls=%u bind_fs=%u bind_wkptr=%u fin_calls=%u fin_wk=%u wkptrs=%u\n",
            wb_, wu_, wd_, wc_, wf_, wp_, fc_, fw_, wkn_);
    }
    nvn_probe_flush("mln", g_frames);  // (LARECOMP_PROBE=1: per-16-present counter line, same tags as the NVN path)
    if (pfo) {
        static uint32_t pf_n;
        pf_present_total_ns += pf_now() - pfw0;
        pf_last_hook_end = pf_now();
        if (pf_wall_last_ns) { pf_wall_acc_ns += pfw0 - pf_wall_last_ns; pf_n++; }
        pf_wall_last_ns = pfw0;
        if ((g_presents & 15) == 1 && pf_n) {
            double n = (double)pf_n, u = 1e6;
            LOG("[mln] perf#%u n=%u wall=%.1fms(%.2ffps) lower=%.1f dyn=%.1f[scan=%.1f q=%.1f h=%.1f,c=%.1f nt=%.0f qn=%.0f hn=%.0f] wb=%.1f lsub=%.1f | draw=%.1f preup=%.1f pair=%.1f pipe=%.1f gmem=%.1f desc=%.1f[vget=%.1f smp=%.1f alloc=%.1f upd=%.1f bind=%.1f] bindc=%.1f state=%.1f vb=%.1f ib=%.1f cmd=%.1f hd=%.1f mid=%.1f mid2=%.1f dmp=%.1f | br=%.1f[flush=%.1f tget=%.1f load=%.1f api=%.1f act=%.1f sv=%.1f] end=%.1f pres=%.1f | uni=%.1f clr=%.1f bar=%.1f(%.1f,%.1f) sync=%.1f(%.1f) subf=%.1f | rp=%.1f,%.1f,%.1f,%.1f | draws=%.0f sets=%.0f sig=%.0f/%.0f alloc=%.0f upd=%.0f wr=%.0f spannew=%.0f spanhit=%.0f spanMB=%.1f poolskip=%.0f poolupd=%.0f poolalloc=%.0f poolunav=%.0f\n",
                ++pf_print_n, pf_n, pf_wall_acc_ns / n / u, 1e9 / (pf_wall_acc_ns / n),
                pf_lower_ns / n / u, pf_dyn_ns / n / u, pf_dyn_scan_ns / n / u, pf_dyn_query_ns / n / u,
                pf_dyn_hash_ns / n / u, pf_dyn_calls / n, pf_dyn_ntex / n, pf_dyn_q / n, pf_dyn_h / n,
                pf_wb_ns / n / u, pf_lowersubmit_ns / n / u,
                pf_draw_ns / n / u, pf_preup_ns / n / u, pf_pair_ns / n / u, pf_pipe_ns / n / u, pf_gmem_ns / n / u,
                pf_desc_ns / n / u, pf_texget_ns / n / u, pf_smp_ns / n / u, pf_desc_alloc_ns / n / u,
                pf_desc_upd_ns / n / u, pf_desc_bind_ns / n / u, pf_bind_ns / n / u, pf_state_ns / n / u,
                pf_vb_ns / n / u, pf_ib_ns / n / u, pf_cmd_ns / n / u,
                pf_head_ns / n / u, pf_mid_ns / n / u, pf_mid2_ns / n / u, pf_dump_ns / n / u,
                pf_begin_ns / n / u, pf_brflush_ns / n / u, pf_brtexget_ns / n / u, pf_brload_ns / n / u, pf_brbeginapi_ns / n / u,
                pf_br_active_ns / n / u, pf_br_slice_ns / n / u,
                pf_end_ns / n / u, pf_presentvulkan_ns / n / u,
                pf_uniform_ns / n / u, pf_clear_ns / n / u, pf_barrier_ns / n / u, pf_barrier_calls / n, pf_barskip / n + g_bar_inpass_skip / n,
                pf_sync_ns / n / u, pf_sync_calls / n,
                pf_submitframe_ns / n / u,
                (double)(vk_rp_prof[0] - pf_rp_last[0]) / n / u, (double)(vk_rp_prof[1] - pf_rp_last[1]) / n / u,
                (double)(vk_rp_prof[2] - pf_rp_last[2]) / n / u, (double)(vk_rp_prof[3] - pf_rp_last[3]) / n / u,
                pf_draws / n, pf_descsets / n, pf_descsig_total / n, pf_descsig_dup / n, pf_descalloc / n, pf_descupd / n, pf_descwrites / n,
                pf_spannew / n, pf_spanhit / n, pf_spanbytes / n / 1048576.0,
                (double)g_dp_skip / n, (double)g_dp_upd / n, (double)g_dp_alloc / n, (double)g_dp_unavail / n);
            LOG("[mln] perfsk pipe=%.0f state=%.0f vb=%.0f ib=%.0f desc=%.0f bias=%.0f\n",
                g_dsc_skips[0] / n, g_dsc_skips[1] / n, g_dsc_skips[2] / n, g_dsc_skips[3] / n, g_dsc_skips[4] / n, g_dsc_skips[5] / n);
            LOG("[mln] perf2 plan{key=%.1f build=%.1f data=%.1f bindloop=%.1f wait=%.1f} olddesc=%.1f presT=%.1f gap=%.1f spc=%u/%u\n",
                pf_plan_key_ns / n / u, pf_plan_build_ns / n / u, pf_plan_data_ns / n / u, pf_plan_bindloop_ns / n / u,
                pf_plan_wait_ns / n / u, pf_desc_old_ns / n / u, pf_present_total_ns / n / u, (pf_wall_acc_ns - pf_present_total_ns) / n / u,
                g_spc_hits, g_spc_misses);
            LOG("[mln] perf2b pkey memo hit=%u miss=%u bad=%u head_skip=%.2fMB head_copy=%.2fMB shim=%.1fms shimcalls=%.0f wall=%.1fms phc=%u/%u uf(h=%u c=%u f=%u used=%u/%u/%u)\n", g_pk_hits, g_pk_misses,
                g_pk_bad, g_head_skip_bytes / 1048576.0, g_head_copy_bytes / 1048576.0, g_shim_ns / n / u,
                (double)g_shim_calls / n, pf_wall_acc_ns / n / u, g_phc_hit, g_phc_miss,
                g_uf_hits, g_uf_copies, g_uf_fail, g_uf_used[0], g_uf_used[1], g_uf_used[2]);
            g_phc_hit = g_phc_miss = 0; g_uf_hits = g_uf_copies = g_uf_fail = 0;
            g_pk_hits = g_pk_misses = g_pk_bad = 0; g_head_skip_bytes = g_head_copy_bytes = 0;
            g_shim_ns = 0; g_shim_calls = 0;
            LOG("[mln] perf3 low{walk=%.1f emit=%.1f pkey=%.1f pintern=%.1f applyrest=%.1f emitrest=%.1f}\n",
                g_low_walk_ns / n / u, g_low_emit_ns / n / u, g_low_pipekey_ns / n / u, g_low_pipeintern_ns / n / u,
                (g_low_walk_ns > g_low_emit_ns ? (g_low_walk_ns - g_low_emit_ns) : 0) / n / u,
                (g_low_emit_ns > pf_draw_ns ? (g_low_emit_ns - pf_draw_ns) : 0) / n / u);
            LOG("[mln] perf4 gaps low=%.1f submit=%.1f present=%.1f plan dataMB=%.2f skipMB=%.2f uniqtot=%.0f/%.2fMB uniq=%.0f/%.2fMB bypass{push=%.0f fb=%.0f gmap=%.0f gfast=%.0f desc=%.0f occ=%.0f build=%.0f}\n",
                pf_gap_ns[0] / n / u, pf_gap_ns[1] / n / u, pf_gap_ns[2] / n / u,
                (double)g_plan_copy_bytes / n / 1048576.0, (double)g_plan_skip_bytes / n / 1048576.0,
                (double)g_ud_n_total / n, (double)g_ud_bytes_total / n / 1048576.0,
                (double)g_ud_n_uniq / n, (double)g_ud_bytes_uniq / n / 1048576.0,
                (double)g_plan_bypass_push / n, (double)g_plan_bypass_fb / n, (double)g_plan_bypass_gmap / n,
                (double)g_plan_bypass_gfast / n, (double)g_plan_bypass_desc / n, (double)g_plan_bypass_occ / n,
                (double)g_plan_bypass_build / n);
            g_ud_n_total = g_ud_n_uniq = 0; g_ud_bytes_total = g_ud_bytes_uniq = 0;
            g_plan_copy_bytes = 0;
            g_plan_skip_bytes = 0;
            g_plan_bypass_push = g_plan_bypass_fb = g_plan_bypass_gmap = g_plan_bypass_gfast = 0;
            g_plan_bypass_desc = g_plan_bypass_occ = g_plan_bypass_build = 0;
            LOG("[mln] pfd fail{data=%u alloc=%u bad=%u pool=%u doff=%u} upool{req=%.0f hit=%.0f copy=%.0f copyMB=%.2f used=%u/%u ovf=%u slots=%u}\n",
                g_pf_data, g_pf_alloc, g_pf_bad, g_pf_pool, g_pf_doff,
                (double)g_upool_req / n, (double)g_upool_hits / n, (double)g_upool_copies / n,
                (double)g_upool_bytes / n / 1048576.0, g_upool_used, g_upool_cap, g_upool_overflow, g_upool_slots);
            g_upool_req = g_upool_hits = g_upool_bytes = g_upool_overflow = 0;
            g_upool_copies = g_upool_slots = 0;
        LOG("[mln] perfdata const=%.2f(hash%.2f copy%.2f %.2fMB n%.0f) uboslot=%.2f(n%.0f) smhash=%.2f smcopy=%.2f(%.2fMB n%.0f) big=%.2f ssbo=%.2f drv=%.2f\n",
                pf_data_kind_ns[3] / n / u, pf_const_hash_ns / n / u, pf_const_copy_ns / n / u,
                (double)pf_const_copy_bytes / n / 1048576.0, (double)pf_data_kind_n[3] / n,
                pf_data_kind_ns[5] / n / u, (double)pf_data_kind_n[5] / n,
                pf_sm_hash_ns / n / u, pf_sm_copy_ns / n / u, (double)pf_sm_copy_bytes / n / 1048576.0,
                (double)pf_sm_copy_n / n, pf_data_kind_ns[6] / n / u, pf_data_kind_ns[7] / n / u,
                pf_data_kind_ns[4] / n / u);
            pf_const_hash_ns = pf_const_copy_ns = pf_const_copy_bytes = pf_sm_hash_ns = pf_sm_copy_ns = pf_sm_copy_bytes = pf_sm_copy_n = 0;
            for (int z = 0; z < 10; z++) { pf_data_kind_ns[z] = 0; pf_data_kind_n[z] = 0; }
            LOG("[mln] perf5 kindMB const=%.2f uboslot=%.2f(n=%.0f avg=%.0f zsz=%.2f) ssbo=%.2f drv=%.2f sameplanskip=%.0f\n",
                (double)g_plan_kind_bytes[0] / n / 1048576.0, (double)g_plan_kind_bytes[2] / n / 1048576.0,
                (double)g_plan_kind_bytes[4] / n,
                (double)g_plan_kind_bytes[2] / (g_plan_kind_bytes[4] ? g_plan_kind_bytes[4] : 1),
                (double)g_plan_kind_bytes[5] / n / 1048576.0, (double)g_plan_kind_bytes[1] / n / 1048576.0,
                (double)g_plan_kind_bytes[3] / n / 1048576.0, (double)g_plan_same_skips / n);
            for (int z = 0; z < 6; z++) g_plan_kind_bytes[z] = 0;
            g_plan_same_skips = 0;
            LOG("[mln] perf6 ubhist MB<=256=%.2f <=512=%.2f <=1k=%.2f <=2k=%.2f >2k=%.2f n>2k=%.0f same=%.0f\n",
                g_ub_hist_b[0] / n / 1048576.0, g_ub_hist_b[1] / n / 1048576.0, g_ub_hist_b[2] / n / 1048576.0,
                g_ub_hist_b[3] / n / 1048576.0, g_ub_hist_b[4] / n / 1048576.0, (double)g_ub_hist_n[4] / n,
                (double)g_ub_big_same / n);
            for (int z = 0; z < 5; z++) g_ub_hist_b[z] = g_ub_hist_n[z] = 0;
            g_ub_big_last = 0; g_ub_big_same = 0;
            if (g_big_max) LOG("[mln] perf7 bigmax=%u\n", g_big_max);
            for (int pass = 0; pass < 6; pass++) {
                int bs = -1, bb = -1; uint64_t bv = 0;
                for (int s = 0; s < 2; s++) for (int b = 0; b < 64; b++)
                    if (g_big_grp_b[s][b] > bv) { bv = g_big_grp_b[s][b]; bs = s; bb = b; }
                if (bs < 0) break;
                LOG("[mln] perf7#%d stg=%d b=%d MB=%.2f n=%.0f\n", pass, bs, bb,
                    g_big_grp_b[bs][bb] / n / 1048576.0, (double)g_big_grp_n[bs][bb] / n);
                g_big_grp_b[bs][bb] = 0; g_big_grp_n[bs][bb] = 0;
            }
            for (int pass = 0; pass < 30; pass++) {
                int bs = -1, bb = -1; uint64_t bv = 0;
                for (int s = 0; s < 2; s++) for (int b = 3; b < 18; b++)
                    if (g_ub_bind_b[s][b] > bv) { bv = g_ub_bind_b[s][b]; bs = s; bb = b; }
                if (bs < 0) break;
                LOG("[mln] perf9#%d stg=%d b=%d MB=%.2f copyMB=%.2f n=%.0f\n", pass, bs, bb,
                    g_ub_bind_b[bs][bb] / n / 1048576.0, g_ub_bind_c[bs][bb] / n / 1048576.0,
                    (double)g_ub_bind_n[bs][bb] / n);
                g_ub_bind_b[bs][bb] = g_ub_bind_c[bs][bb] = 0; g_ub_bind_n[bs][bb] = 0;
            }
            if (g_tail_skip_bytes || g_tail_copy_bytes || g_sm_skip_bytes)
                LOG("[mln] perf8 tail skipMB=%.2f copyMB=%.2f smskipMB=%.2f frz add=%.0f res=%.0f cloneOps=%.0f cloneMB=%.2f cloneSets=%.0f spcpc=%u/%u/%u/%u\n", g_tail_skip_bytes / n / 1048576.0,
                    g_tail_copy_bytes / n / 1048576.0, g_sm_skip_bytes / n / 1048576.0, (double)g_frozen_adds / n, (double)g_frozen_resolves / n,
                    (double)g_freeze_ops / n, (double)g_freeze_bytes / n / 1048576.0, (double)g_freeze_calls / n,
                    g_psc_hits, g_psc_new, g_psc_dyn_hits, g_psc_fallback);
            g_tail_skip_bytes = g_tail_copy_bytes = g_sm_skip_bytes = 0;
            g_spc_hits = g_spc_misses = 0;
            g_psc_hits = g_psc_new = g_psc_dyn_hits = g_psc_fallback = 0;
            g_frozen_adds = g_frozen_resolves = 0;
            g_freeze_ops = g_freeze_bytes = g_freeze_calls = 0;
            {   // b356: op histogram (PERF only), top 12 opcodes per frame
                uint32_t cp[64];
                memcpy(cp, g_low_op_hist, sizeof cp);
                memset(g_low_op_hist, 0, sizeof cp);
                for (int pass = 0; pass < 12; pass++) {
                    int bi = 0; uint32_t bv = 0;
                    for (int c = 1; c < MLN_OP_COUNT && c < 64; c++) if (cp[c] > bv) { bv = cp[c]; bi = c; }
                    if (!bv) break;
                    LOG("[mln] opmix#%d %s=%.0f\n", pass, mlnOpName((uint32_t)bi), (double)bv / n);
                    cp[bi] = 0;
                }
            }
            for (int s = 0; s < 2; s++) for (int b = 0; b < 64; b++) g_big_grp_b[s][b] = 0, g_big_grp_n[s][b] = 0;
            g_big_max = 0;
            memcpy(pf_rp_last, vk_rp_prof, sizeof pf_rp_last);
            pf_plan_key_ns = pf_plan_build_ns = pf_plan_data_ns = pf_plan_bindloop_ns = pf_present_total_ns = pf_plan_wait_ns = 0;
            pf_desc_old_ns = 0; g_low_walk_ns = g_low_emit_ns = g_low_pipekey_ns = g_low_pipeintern_ns = 0;
            pf_gap_ns[0] = pf_gap_ns[1] = pf_gap_ns[2] = 0; pf_last_hook_end = 0;
            pf_n = 0; pf_wall_acc_ns = 0;
            pf_lower_ns = pf_dyn_ns = pf_wb_ns = pf_lowersubmit_ns = 0;
            pf_dyn_scan_ns = pf_dyn_query_ns = pf_dyn_hash_ns = 0;
            pf_draw_ns = pf_preup_ns = pf_pair_ns = pf_pipe_ns = pf_gmem_ns = pf_desc_ns = pf_vb_ns = pf_ib_ns = pf_cmd_ns = 0;
            pf_head_ns = pf_mid_ns = pf_mid2_ns = pf_dump_ns = 0;
            pf_bind_ns = pf_state_ns = 0;
            pf_desc_resolve_ns = pf_desc_alloc_ns = pf_desc_upd_ns = pf_desc_bind_ns = 0;
            pf_begin_ns = pf_end_ns = pf_presentvulkan_ns = pf_texget_ns = pf_smp_ns = pf_span_ns = 0;
            pf_uniform_ns = pf_clear_ns = pf_barrier_ns = pf_sync_ns = pf_submitframe_ns = 0;
            pf_brflush_ns = pf_brtexget_ns = pf_brload_ns = pf_brbeginapi_ns = pf_br_active_ns = pf_br_slice_ns = 0;
            memset(g_dsc_skips, 0, sizeof g_dsc_skips);
            pf_draws = pf_descsets = pf_descalloc = pf_descupd = pf_descwrites = pf_spannew = pf_spanhit = 0;
            pf_descsig_total = pf_descsig_dup = pf_sync_calls = pf_barrier_calls = pf_desc_cache_hit = 0;
            pf_barskip = 0;
            g_dp_skip = g_dp_upd = g_dp_alloc = g_dp_unavail = 0;
            pf_dyn_ntex = pf_dyn_q = pf_dyn_h = pf_dyn_calls = 0;
            pf_spanbytes = 0;
        }
    }
    if (g_gpuprof_frame) {
        g_gpuprof_frame = false;
        extern void vk_gpuprof_report(void);
        vk_gpuprof_report();
    }
    if (ctt0) {
        uint64_t now = pf_now();
        ct_pres_ns += now - ctt0;
        if (ct_frame_last) ct_frame_acc_ns += now - ct_frame_last;
        ct_frame_last = now;
        ct_n++;
        if (ct_n >= 16) {
            static uint32_t ct_print_n;
            double n = (double)ct_n, u = 1e6;
            double frame_ms = ct_frame_acc_ns / n / u;
            LOG("[mln] cputime#%u n=%u frame=%.2fms(%.2ffps) lower=%.2f submit=%.2f present=%.2f other=%.2f | pres{pre=%.2f dp=%.2f rgba=%.2f post=%.2f}\n",
                ++ct_print_n, ct_n, frame_ms, frame_ms > 0 ? 1000.0 / frame_ms : 0.0,
                ct_lower_ns / n / u, ct_sub_ns / n / u, ct_pres_ns / n / u,
                (double)ct_frame_acc_ns / n / u - (ct_lower_ns + ct_sub_ns + ct_pres_ns) / n / u,
                ct_p_pre_ns / n / u, ct_p_dp_ns / n / u, ct_p_rgba_ns / n / u, ct_p_post_ns / n / u);
            ct_lower_ns = ct_sub_ns = ct_pres_ns = 0;
            ct_p_pre_ns = ct_p_dp_ns = ct_p_rgba_ns = ct_p_post_ns = 0;
            ct_frame_acc_ns = 0; ct_n = 0;
            {   // b725/b731: breakdown of direct present (dp), submit_objects and the async frame pipeline for the CPUTIME line above
                extern void mlnDirectPresentBrk(double *out);
                extern int mlnDirectPipeOn(void);
                double b[20];
                mlnDirectPresentBrk(b);
                LOG("[mln] dpbrk#%u dp{og=%.2f oop=%.2f conv=%.2f n=%.0f} so{create=%.2f qs=%.2f wt=%.2f des=%.2f n=%.0f}"
                    " pip{on=%d q=%.0f pres=%.0f drop=%.0f pw=%.2fms(%.0f) rw=%.2fms(%.0f) to=%.0f poll=%.2f inv=%.2f n=%.0f}\n",
                    ct_print_n, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8],
                    mlnDirectPipeOn(), b[14], b[10], b[11], b[9], b[10], b[12], b[15], b[13],
                    b[16], b[17], b[18]);
            }
        }
    }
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