// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#if defined(__ANDROID__) || defined(__OHOS__)
#include <malloc.h>
#endif
#include <SDL3/SDL_timer.h>
#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#if defined(__ANDROID__) || defined(__OHOS__)
#include <sys/resource.h>
#endif
#include <unistd.h>
#if defined(__ANDROID__) || defined(__OHOS__)
#include <sys/mman.h>
#endif

#include "../../benchmark_perf.h"
#include "job_queue.h"
#include "../../hle.h"
#include "../../kernel.h"
#include "shaders.h"
#include "glsl_input_att.h"
#include "panvk_cs_hangs.h"
#include "shader_meta_cache.h"
#include "vk.h"
#include "passdbg.h"  // (pass debugger: passdump / skipfs / attctl; passdbg.c, shared with the MLN path)
#include "nvn_probe.h"  // (LARECOMP_PROBE=1: game-visible event probe, shared with the MLN path)
#include "zihao_step1.h"  // (Zihao Step 1: read-only frame record, off unless LARECOMP_ZIHAO_ANALYZE=1)
#include "../../ohos_hdr.h"
#include "../../ohos_fg.h"
#include "../../perf_trace.h"
#include "../../ohos_xeg_upscale.h"
#include "../../ohos_lut.h"
#include "../../ohos_rt.h"
#include "../../ohos_rt_render.h"
#define RT_CAP_BUF_BINDING 30
#define RT_CAP_PARAM_BINDING 31
static VkSpan g_rt_cap_ubo;
#include "gp_attachments.h"
#if defined(__ANDROID__) || defined(__OHOS__)
#include "bc_astc_policy.h"
#endif
#define CBWIN_SPAN_TYPE
typedef VkSpan CbwinSpan;
#include "cbwin_snap.h"
#if defined(__has_include)
#if __has_include("benchmark_commit.h")
#include "benchmark_commit.h"
#endif
#endif
#ifndef BENCHMARK_COMMIT
#define BENCHMARK_COMMIT "standalone"
#endif
#ifndef MW_TRANSLATOR_ID
#define MW_TRANSLATOR_ID "unknown"
#endif
#define MW_META_BUILD_ID BENCHMARK_COMMIT ":" MW_TRANSLATOR_ID
#include "buffer_copy.h"
#if defined(__ANDROID__) || defined(__OHOS__)
#include "device_compat.h"
#endif
#include "timing_trace.h"
#include "object_cache.h"
#include "dyn_vi.h"
#include "effects.h"
#include "warm_cache_fastpath.h"
#if defined(__ANDROID__) || defined(__OHOS__)
#include "device_compat.h"
#endif
#include "../renderer.h"
#include "../../settings.h"
#include "../../paths.h"

// LARECOMP_AB (vk_ab, below): AB() costs no call while it is not set - it is asked per constant buffer and per pass
static int ab_n = -1;  // (LARECOMP_AB's frame count; 0: no A/B)
int vk_ab(const char *what);
#define AB(what) (ab_n == 0 ? -1 : vk_ab(what))
static uint64_t hash_words(uint64_t h, const void *p, size_t n);

static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_dchained;  // (dispatches with no barrier before them: dchain)
static uint64_t stat_feedback_reads;  // (attachments sampled as they are: only read, resolve_feedback)
static uint64_t stat_inplace_breaks;  // (passes ended so a draw reads a target the pass wrote: resolve_feedback)
static uint64_t stat_upload_bytes;
static uint64_t stat_cb_bytes[2], stat_cb_n[2], stat_cb_copied, stat_cbwin;  // (LARECOMP_LOG_CBUF_BYTES: game constant buffers bound,
                                                                 // fixed [0] / dynamically indexed [1], and bytes copied)
static uint64_t stat_pipe_binds, stat_set_binds;  // (graphics draws: pipelines / descriptor sets bound)
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_dsw, prof_cbuf, prof_set_hits, prof_set_miss;  // (sets: driver writes, cbuf copies, set cache)
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
// CPU 提交路径二级细分（LARECOMP_VK_PROF=1，仅计时，不改变执行路径）。
static uint64_t prof_pre_prog, prof_pre_fshash, prof_pre_early, prof_pre_rt, prof_pre_fb, prof_pre_pass, prof_pre_tail;
static uint64_t prof_set_loop, prof_set_v, prof_set_f, prof_set_bind, prof_set_alloc, prof_set_upd;
static uint64_t prof_tex_pre, prof_tex_refix, prof_idx, prof_vcopy;
// (CPU-2 prof3: inside begin_pass / vk_end_pass, LARECOMP_VK_PROF=1)
static uint64_t prof3_end, prof3_bar, prof3_att, prof3_begin, prof3_post, prof3_eend, prof3_efg;
static uint64_t prof3_chunk, prof3_bc, prof3_cmd;  // begin_pass split: chunk submit, bc resolve, vk_cmd (incl. ring wait)
static uint64_t prof3_subpre, prof3_qsub, prof3_subpost, prof3_collect, prof3_ringret, prof3_evict;  // vk_submit_extra split
static uint64_t prof3_batch_used;  // (sets actually handed out; allocated - used = wasted batch remainder)
static uint64_t prof_alloc_calls, prof_alloc_sets;  // (driver vkAllocateDescriptorSets calls / sets allocated, all modes)
static _Atomic uint64_t prof_bar_all_calls, prof_bar_all_ns;  // (every vk_full_barrier / scoped pass barrier call)
static uint64_t prof_pass_bar_emitted, prof_pass_bar_skipped;
static void pending_upd_flush(void);
static void pending_upd_reset(void);
static void pending_upd_drain(void);
static uint64_t prof_set_calls[2], prof_set_hits_st[2], prof_set_miss_st[2];
// (Phase A/B/C, 2026-12-24) LARECOMP_CPU_PROBE=1: read-only counters, logged in renderer_stats as [cpup].
static int cpu_probe_env = -1;
static struct {
    uint64_t set_calls[2], set_hits[2], set_miss[2], set_loop_ns[2], set_raw_checked[2], set_raw_same[2];
    uint64_t set_kind_calls[2][3], set_kind_ns[2][3];
    uint64_t raw_last[2];
    uint64_t tex_calls, tex_tc_hits, tex_tc_miss, tex_memo_hits, tex_memo_miss;
    uint64_t cbuf_calls[3], cbuf_ns[3], cbuf_bytes[3];
    uint64_t cbuf_k0_hit, cbuf_k0_miss, cbuf_k1_hit, cbuf_k1_miss, cbuf_zero, cbuf_upfix, cbuf_ubo_direct;
    uint64_t cbuf_cbwin_ok, cbuf_cbwin_fail, cbuf_guest_copy, cbuf_guest_bytes;
    uint64_t gcopy_hits, gcopy_misses;
    uint64_t cbuf_memo_hits, cbuf_memo_misses;
    uint64_t cbwin_bind_calls, cbwin_bind_ok, cbwin_bind_fail, cbwin_patch_same, cbwin_patch_changed;
    uint64_t cbwin_fail_reason[8];
    uint64_t inline_updates, inline_update_bytes;
    uint64_t cbpatch_cache_hits, cbpatch_lookup, cbpatch_commit, cbpatch_lookup_hits;
    uint64_t vkcmd_calls, sub_waits, sub_wait_ns, submit_calls, submit_ns, submit_present;
    uint64_t submit_work_calls, submit_work_ns, submit_pres_calls, submit_pres_ns;
    uint64_t jobs_done_last;
    uint64_t tex_pre_calls, tex_pre_ns;
    uint64_t raw_memo_hits[2], raw_memo_misses[2], raw_verify_bad;
} cp;
static int cpu_probe_on(void) {
    if (cpu_probe_env < 0) {
        const char *e = getenv("LARECOMP_CPU_PROBE");
        cpu_probe_env = e && *e && atoi(e) != 0;
        if (cpu_probe_env) LOG("[vk] CPU probe on: LARECOMP_CPU_PROBE (Phase A counters)\n");
    }
    return cpu_probe_env;
}
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
#if defined(__ANDROID__) || defined(__OHOS__)
uint64_t vk_cum_wait_ns(void) { return cum_wait; }  // (the performance overlay: time spent waiting on the GPU)
static bool mali_tile_stats, mali_tile_split;
static bool mali_mrt_pass, mali_pass_feedback;
static struct {
    _Atomic unsigned mrt_passes, mrt_color_loads, timed_splits, mrt_splits, deferrals;
} mali_tiles;
#endif
static uint32_t prof_dirty[4];  // (LARECOMP_VK_PROF) passes restarted: in-place read, feedback copy, unbound slot, other targets
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
uint64_t prof_up_cum;  // (the same, never reset)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;

// Background shader/compile threads snapshot (defined near vk_bg_compile_busy): active jobs running, jobs queued,
// and the age of the longest running job (watchdog job marks). A driver pipeline compile can run 10-40 s before a
// single build finishes; stat_compiles only counts completions, so this is what tells that compile work is alive.
void vk_bg_compile_info(int *active, int *queued, int *max_age_ms);
static _Atomic int live_programs, live_gpipes, live_cpipes;  // (made so far: the memory mappings log, vk_live_counts)
#if defined(__ANDROID__) || defined(__OHOS__)
// Compute programs made ahead (compute_warm below): how each first dispatch found its program.
static _Atomic unsigned cw_stat_hit;   // ready at the first dispatch (made ahead)
static _Atomic unsigned cw_stat_late;  // made ahead but still being made at the first dispatch (it was skipped)
static _Atomic unsigned cw_stat_cold;  // made at the first dispatch (not ahead)
static void warm_report(const char *where);
static void cw_reset(void);
static void prewarm_report(const char *where);
#endif
static void pipe_evict(void);  // (graphics pipelines: below)
static void prog_evict(void);  // (their programs: below)
static uint32_t g_exec_s;  // seconds, updated at each submission (Prog.used_s, Pipe.used_s: no clock read per draw)

// What the process's malloc grew by during each kind of Vulkan object creation (the memory mappings log): on a Mali
// malloc kept growing ~37 MB a minute with the pipelines capped and the textures flat, its large blocks one memory
// mapping each - the app closed at Android's limit after ~35 minutes (#360 #368 #350 #316). Other threads allocate at
// the same time, so a share is noise; over a session it names the one that grows. vk_mnow / vk_mgrow_add: shaders.c,
// textures.c too.
enum { MG_MODULE, MG_GPIPE, MG_CPIPE, MG_IMAGE, MG_N };
static _Atomic long long g_mgrow[MG_N];
long long vk_mnow(void) {
#if defined(__ANDROID__) && !defined(__OHOS__)
    struct mallinfo m = mallinfo();
    return (long long)m.uordblks;
#else
    return 0;  // OHOS: mallinfo() in our libc crashes (NULL call inside libc); telemetry only
#endif
}
void vk_mgrow_add(int what, long long since) { atomic_fetch_add(&g_mgrow[what], vk_mnow() - since); }
static _Atomic uint64_t stat_skipped_building;  // (never zeroed; hle/benchmark.c) draws skipped: their pipeline is still compiling
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[8192];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#if defined(__ANDROID__) || defined(__OHOS__)
#define SUBS 64  // (C3: capacity; the active ring size is LARECOMP_VK_SUBS, default 16)
#else
#define SUBS 8
#endif
#define SET_BATCH 16
#define SET_BATCH_SLOTS 256  // (first 128 kept for legacy hash mode; new probe mode uses all 256)
typedef struct { VkDescriptorSetLayout layout; VkDescriptorSet sets[SET_BATCH]; uint8_t n, next; } SetBatch;
typedef struct {
    VkCommandBuffer main, upload;
    VkCommandPool cpool;  // (their own pool, reset whole when the slot is reused - begin_cb)
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    uint64_t seq;
    VkDescriptorPool pools[16];
    int npools, cur_pool, cur_pool_sets;
    SetBatch sb[SET_BATCH_SLOTS];  // (CPU-2: descriptor sets allocated in batches per layout)
    VkCommandBuffer chain[8];      // b277 experiment: closed command buffers of this submission (renderer_cb_split)
    uint8_t nchain;
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static int subs_n = -1;
// C3: how many submission slots the ring cycles through (LARECOMP_VK_SUBS, 2..SUBS, default 16).
static int subs_count(void) {
    if (subs_n < 0) {
        const char *e = getenv("LARECOMP_VK_SUBS");
        int n = e && *e ? atoi(e) : 16;
        if (n < 2 || n > SUBS) n = 16;
        subs_n = n;
        LOG("[vk] submission ring slots: %d (LARECOMP_VK_SUBS)\n", n);
    }
    return subs_n;
}
static void ss_forget(void);
static uint64_t submit_seq;  // last submitted
// b465: MLN command-cache hooks.  While an override CB is set, every vk_cmd() call records into it instead of the
// current submission slot's main buffer; the cached CB is then submitted ahead of the live main buffer (which carries
// compute replay, write-back copies and the window pass).  A transient hook lets the cache keep VB/IB/UBO snapshots
// in a persistent per-entry buffer instead of the per-submission transient arena.
VkCommandBuffer g_vk_cmd_override_cb;
VkCommandBuffer g_vk_pre_cb;
VkSpan (*g_vk_transient_hook)(uint64_t size, uint64_t align, const void *copy_src, int is_copy);
extern void mlnCmdCacheInvalidateAll(const char *why);
void vk_set_cmd_override(VkCommandBuffer cb) { g_vk_cmd_override_cb = cb; if (cb) ss_forget(); }
void vk_set_pre_cb(VkCommandBuffer cb) { g_vk_pre_cb = cb; }
static uint32_t ds_obj_epoch = 1;  // bumped when a transient chunk or heap buffer a descriptor may point at is destroyed
extern uint32_t vk_view_gen;  // (textures.c: bumped whenever a cached image view may be destroyed)
static int set_batch_mode_get(void);  // (defined with the descriptor set allocator)
#if defined(__ANDROID__) || defined(__OHOS__)
// The last submission with the game's commands in it (backend_execute's), and whether some are not submitted yet.
// The game's fences (nvnQueueFenceSync) right after its submission went to the next one - the window's present,
// which waits for a window image: its waits followed the compositor (SyncWait 8-17 ms a frame) rather than its own
// GPU work, all of which is ahead of the present in the queue. LARECOMP_FENCE_PRESENT=1: as before.
static uint64_t work_seq;
static bool game_pending;
static uint64_t last_submit_ns;  // (begin_pass: LARECOMP_VK_CHUNK_US)
// LARECOMP_VK_FIRST_PART: the draws recorded since the last present, and whether a submission already went out in this
// frame (any: the first part is then no longer the one the GPU waits for)
static unsigned frame_draws;
static bool frame_part_done;
#endif
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
static uint32_t pass_written;  // Attachments written by clears or draws in this pass (depth and stencil share bit 8).
static uint32_t pass_att_used;  // (LARECOMP_FEEDBACK_INPUT_ATT: colour targets this pass's draws read as input attachments)
static VkImageView pass_cview_vk[8];  // (the open pass's colour views as its framebuffer has them, NULL where none)
static uint64_t stat_inplace_bars, stat_inplace_atts;
static bool inplace_bar_due, inplace_att_due;
static uint32_t pass_dup_null;  // (color slots left unbound: their image is bound in another slot - begin_pass)
static const void *g_cur_rec;   // (exec_list: the record being run)
static struct { const void *rec; uint32_t aspects; } lclear[16];  // (clears the pass's load operations did: begin_pass)
static int nlclear;
static int naliases;

// The last submission the GPU finished. With the waiter thread (seq_thread_on, below) it is read from what that
// thread saw; else asked of the driver, at most every LARECOMP_SEQ_CACHE_US (default 0: every time) - the value in
// between is the last one read: it only grows, and a lower one only makes a caller free or reuse a little later.
// Turnip on KGSL (Galaxy Tab A9+, Adreno 619, v26.0.0 R8) emulates the timeline with a binary sync per submission,
// and reading its value waits in the kernel: asked at every submission (vk_collect_dead, the ring, the caches), it
// was 73% of the render thread's time there (2026-11-13).
static _Atomic uint64_t done_cached, done_asked;  // (vk_completed_seq's last answer, and when it asked)
static void done_note(uint64_t v) {
    uint64_t c = atomic_load_explicit(&done_cached, memory_order_relaxed);
    while (v > c && !atomic_compare_exchange_weak(&done_cached, &c, v)) {}
}
// A thread of its own waits on the GPU, submission after submission, and keeps done_cached: what the GPU finished is
// then read without asking the driver. On Turnip over KGSL (Galaxy Tab A9+) reading the timeline's value waited in
// the kernel until the GPU had finished what was submitted - the render thread stopped after every submission until
// the GPU caught up, so the two never worked at the same time (half of its time; 2026-11-13). Default: on with Turnip
// (any phone: its timeline is emulated over KGSL), on low RAM (exec.c vk_low_ram) and on Mali (device.c
// vk_driver_is_mali: the same stall there, below); LARECOMP_SEQ_THREAD=1 / 0.
// It waits on a fence per submission (SEQ_FENCES of them, reused in turn), not on the timeline: Mesa emulates the
// timeline there (vk_sync_timeline) behind one mutex, and its waits held it - every vkQueueSubmit2 (which signals the
// timeline) stopped on that mutex until the GPU had finished, ~13% of the render thread's time and ~15 ms of an idle
// GPU inside each world frame (simpleperf --trace-offcpu, 2026-11-14). The others' waits (vk_wait_seq) go by what it
// found (done_cv), so no thread but the submitting one touches the timeline. LARECOMP_SEQ_FENCES=0: the timeline, as
// before.
// Mali (ARM's own driver, not Mesa): the timeline is the driver's, but reading its value blocks in the kernel until
// the GPU has caught up with everything submitted - the same stall the Turnip-on-KGSL case above was made for, and
// the waiter thread with its per-submission fences is the same fix. Without it, on a Helio G95's Mali-G76 (Redmi Note
// 9 Pro, 8 GB) every read of vk_completed_seq - vk_collect_dead, the ring, the caches, once a submission or more -
// stopped the render thread until the GPU finished: the render thread spent half of each world frame waiting
// (simpleperf --trace-offcpu, 2026-11-15), where it is a few percent on Turnip with the fences. On with the fences:
// nothing else reads the timeline, so it isn't signalled (LARECOMP_SEQ_NO_TIMELINE, above), and the others' waits go
// by what the waiter saw.
#define SEQ_FENCES 64
static int seq_thread = -1;
static bool seq_thread_broken, seq_fences_on;
static VkFence seq_fence[SEQ_FENCES];
static pthread_mutex_t sw_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sw_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done_cv = PTHREAD_COND_INITIALIZER;  // (sw_m: done_cached grew, or the thread broke)
static _Atomic uint64_t sw_submitted;
static void *seq_waiter(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&sw_m);
        uint64_t done;
        while ((done = atomic_load(&done_cached)) >= atomic_load(&sw_submitted)) pthread_cond_wait(&sw_cv, &sw_m);
        pthread_mutex_unlock(&sw_m);
        uint64_t want = done + 1;
        VkResult r;
        if (seq_fences_on) r = vkWaitForFences(g_vk.dev, 1, &seq_fence[want % SEQ_FENCES], VK_TRUE, 1000000000ull);
        else {
            VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                      .pSemaphores = &g_vk.timeline, .pValues = &want};
            r = vkWaitSemaphores(g_vk.dev, &wi, 1000000000ull);
        }
        if (r == VK_SUCCESS) {
            pthread_mutex_lock(&sw_m);
            done_note(want);
            pthread_cond_broadcast(&done_cv);
            pthread_mutex_unlock(&sw_m);
        } else if (r != VK_TIMEOUT) {  // (device lost: the callers' own waits report it)
            pthread_mutex_lock(&sw_m);
            seq_thread_broken = true;
            pthread_cond_broadcast(&done_cv);
            pthread_mutex_unlock(&sw_m);
            return NULL;
        }
    }
}
static bool seq_thread_on(void) {
    if (seq_thread < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_SEQ_THREAD");
        extern bool vk_driver_is_turnip(void);  // (device.c: Mesa's emulated timeline, KGSL - every Turnip phone)
        extern bool vk_driver_is_mali(void);    // (device.c: its timeline value read blocks in the kernel - same stall)
        seq_thread = e ? atoi(e) != 0 : vk_low_ram() || vk_driver_is_turnip() || vk_driver_is_mali();
        if (seq_thread) {
            const char *f = getenv("LARECOMP_SEQ_FENCES");
            seq_fences_on = !f || atoi(f) != 0;
            VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            for (int i = 0; i < SEQ_FENCES && seq_fences_on; i++)
                if (vkCreateFence(g_vk.dev, &fi, NULL, &seq_fence[i]) != VK_SUCCESS) seq_fences_on = false;
            pthread_t th;
            if (pthread_create(&th, NULL, seq_waiter, NULL)) seq_thread = 0;
            else pthread_detach(th);
            LOG("[vk] GPU progress: %s\n", !seq_thread ? "asked of the driver"
                                           : seq_fences_on ? "a thread of its own waits on a fence per submission"
                                                           : "a thread of its own waits on the timeline");
        }
    }
    return seq_thread && !seq_thread_broken;
}
static void seq_submitted(uint64_t s) {
    if (!seq_thread_on()) return;
    pthread_mutex_lock(&sw_m);
    atomic_store(&sw_submitted, s);
    pthread_cond_signal(&sw_cv);
    pthread_mutex_unlock(&sw_m);
}
// The waiter thread has seen submission seq finish (false: it broke - device lost - or 10 s went by)
static bool seq_wait_done(uint64_t seq) {
#if defined(__ANDROID__) || defined(__OHOS__)
    WdMark wm = vk_wd_enter(WD_R_SEQ_WAIT, seq);  // (freeze watchdog)
#endif
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10;
    pthread_mutex_lock(&sw_m);
    int r = 0;
    while (atomic_load(&done_cached) < seq && !seq_thread_broken && r != ETIMEDOUT) r = pthread_cond_timedwait(&done_cv, &sw_m, &until);
    bool ok = atomic_load(&done_cached) >= seq;
    pthread_mutex_unlock(&sw_m);
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_wd_leave(wm);
#endif
    return ok;
}
// The fence for submission seq, unsignalled: its slot's last user (seq - SEQ_FENCES) finished first
static VkFence seq_fence_for(uint64_t seq) {
    if (!seq_thread_on() || !seq_fences_on) return VK_NULL_HANDLE;
    if (seq > SEQ_FENCES && !seq_wait_done(seq - SEQ_FENCES)) return VK_NULL_HANDLE;
    VkFence f = seq_fence[seq % SEQ_FENCES];
    vkResetFences(g_vk.dev, 1, &f);
    return f;
}

static int ring_skip_wait_on(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("LARECOMP_RING_SKIP_WAIT"); m = e && *e && atoi(e) != 0; }
    return m;
}
uint64_t vk_completed_seq(void) {
    if (seq_thread_on()) return atomic_load_explicit(&done_cached, memory_order_acquire);
    static int64_t every = -1;
    if (every < 0) {
        const char *e = getenv("LARECOMP_SEQ_CACHE_US");
        every = (e ? atoll(e) : (ring_skip_wait_on() ? 200000 : 0)) * 1000;
    }
    uint64_t now = 0;
    if (every) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        uint64_t at = atomic_load_explicit(&done_asked, memory_order_relaxed);
        if (at && now - at < (uint64_t)every) return atomic_load_explicit(&done_cached, memory_order_acquire);
    }
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    if (every) {
        done_note(v);
        atomic_store_explicit(&done_asked, now, memory_order_relaxed);
        uint64_t c = atomic_load_explicit(&done_cached, memory_order_acquire);
        if (v < c) v = c;
    }
    return v;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);
static void wb_apply(uint64_t done);

#if defined(__ANDROID__) || defined(__OHOS__)
static _Atomic bool gcopy_mode;   // (no heap import: global memory copied by the CPU, gcopy_prepare)
#if defined(__ANDROID__) || defined(__OHOS__)
static bool gwin_mode;    // (heap placed, larger than a storage buffer reaches: draws get a window of it, gwin_prepare)
#endif
static VkSpan gc_span;    // this draw's / dispatch's copy, gc_size bytes (0: none)
static uint64_t gc_size;
static void gcopy_retire(uint64_t done);
static void ga_flush_dirty(void);
static void ga_invalidate(const void *p, uint64_t len);
#endif

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
#if defined(__ANDROID__) || defined(__OHOS__)
    WdMark wd_mark = vk_wd_enter(WD_GPU_WAIT, seq);  // (freeze watchdog)
#endif
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    bool already_done = seq_thread_on() && atomic_load(&done_cached) >= seq;
    VkResult r = already_done ? VK_SUCCESS  // (finished already: no driver call)
                 : seq_thread_on() && seq_fences_on ? (seq_wait_done(seq) ? VK_SUCCESS  // (the waiter thread's word)
                                                       : seq_thread_broken ? VK_ERROR_DEVICE_LOST : VK_TIMEOUT)
                 : vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_wd_leave(wd_mark);
#endif
    uint64_t elapsed = SDL_GetTicksNS() - t0;
    if (bench_on() && !already_done) bench_record(BP_GPU_WAIT_NS, elapsed);
    stat_wait_ns += elapsed;
    cum_wait += SDL_GetTicksNS() - t0;
    wait_account(SDL_GetTicksNS() - t0);
#if defined(__ANDROID__) || defined(__OHOS__)
    if (vk_timing_trace_on()) vk_timing_trace_wait(VK_TIMING_TIMELINE, SDL_GetTicksNS() - t0);
#endif
    if (r == VK_TIMEOUT) LOG("[vk] GPU did not finish submission %llu within 10 s (device lost?)\n", (unsigned long long)seq);
    else if (r == VK_SUCCESS) done_note(seq), cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
#if defined(__ANDROID__) || defined(__OHOS__)
    if (r == VK_SUCCESS) gcopy_retire(seq);
#endif
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        { extern void mlnVkDumpOnLost(void); mlnVkDumpOnLost(); }
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }
#if defined(__ANDROID__) || defined(__OHOS__)
// The freeze watchdog's look at the GPU's numbers: plain reads, no lock (the render thread may be stuck holding
// seq_lock). submit_age_ns: since the last submission was made.
void vk_wd_gpu_info(uint64_t *submitted, uint64_t *done, uint64_t *submit_age_ns, bool *waiter) {
    *submitted = __atomic_load_n(&submit_seq, __ATOMIC_RELAXED);
    *done = atomic_load_explicit(&done_cached, memory_order_relaxed);
    uint64_t t = __atomic_load_n(&last_submit_ns, __ATOMIC_RELAXED), now = SDL_GetTicksNS();
    *submit_age_ns = t && now > t ? now - t : 0;
    *waiter = seq_thread > 0 && !seq_thread_broken;
}
// What the driver says the timeline is at - asked from the watchdog's own helper thread only (it may not return);
// not with the waiter thread on fences: that signals no timeline, and on Turnip the read waits in the kernel.
uint64_t vk_wd_timeline_value(void) {
    uint64_t v = 0;
    if (seq_thread > 0 && seq_fences_on) return 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}
#endif
// The submission holding the last draw or dispatch that stores to global memory - the game's own memory on the GPU
// (vk_heap_place): what the CPU may read after a fence (nvnSyncWait's sync lag waits for it). Render thread writes.
static _Atomic uint64_t g_gmem_store_seq;
uint64_t vk_last_gmem_store_seq(void) { return atomic_load(&g_gmem_store_seq); }
static void note_gmem_store(int stage);  // (below: it reads the bound storage buffers)

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
#if defined(__ANDROID__) || defined(__OHOS__)
// (Android) The game's pair of counters spans several of our submissions, and the GPU idles between them while the
// CPU translates the next: that idle counted as GPU time (copy mode outdoors: ~15 ms a pair, the game's 30 fps
// mode). So each submission's start and end are timestamped too (queries CQ_MAX, CQ_MAX + 1), and a pair's end
// counter gets its start's value plus the GPU's busy time in between - the time the Switch's GPU would show. Our
// own slowness is the pacer's business (vk_pace_frame: busy time per presented frame). LARECOMP_COUNTER_IDLE=1: as
// before.
#define CQ_QUERIES (CQ_MAX + 2)
static _Atomic uint64_t gpu_busy_total;  // (GPU ns working, all submissions so far: ADPF's GPU time per frame)
static double g_pace_gpu_ms;  // (the last presented frame's GPU busy time: LARECOMP_LOG_PACE)
#else
#define CQ_QUERIES CQ_MAX
#endif
typedef struct {
    VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; bool ts;
#if defined(__ANDROID__) || defined(__OHOS__)
    uint64_t frame[CQ_MAX], host_ns[CQ_MAX];  // opt-in diagnostics: identity at command execution, not query resolution
    bool presentation;
    uint64_t host_submit_ns;  // when the submission reached vkQueueSubmit2 (perf_trace)
    uint64_t perf_frame_id;   // renderer_present_count() when submitted (perf_trace)
#endif
} CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;

#if defined(__ANDROID__) || defined(__OHOS__)
// ---- LARECOMP_FRAME_TIMELINE=<frame>: four frames from that one, every step in time order - the game's lists, fences,
// waits and presents, the render thread's translation and submissions, the GPU's start and end of each submission (its
// clock moved onto the CPU's: cq_offset) - in ms from the first. Where a frame's time goes between the three.
uint64_t renderer_present_count(void);
typedef struct { int64_t t; const char *what; uint64_t a, b; } TlEv;
static TlEv tl_ev[8192];
static int tl_n;
static long tl_from = -2;
static pthread_mutex_t tl_lock = PTHREAD_MUTEX_INITIALIZER;
static int tl_cmp(const void *x, const void *y) {
    const TlEv *p = x, *q = y;
    return p->t < q->t ? -1 : p->t > q->t;
}
static void tl_add(int64_t t, const char *what, uint64_t a, uint64_t b) {
    if (tl_from == -2) tl_from = getenv("LARECOMP_FRAME_TIMELINE") ? atol(getenv("LARECOMP_FRAME_TIMELINE")) : -1;
    if (tl_from < 0) return;
    uint64_t f = renderer_present_count();
    if ((long)f < tl_from) return;
    pthread_mutex_lock(&tl_lock);
    if ((long)f >= tl_from + 6 && tl_n) {  // (two frames' margin for the GPU's late timestamps)
        qsort(tl_ev, tl_n, sizeof *tl_ev, tl_cmp);
        LOG("[timeline] frames %ld-%ld, %d events (ms from the first)\n", tl_from, tl_from + 3, tl_n);
        for (int i = 0; i < tl_n; i++)
            LOG("[timeline] %8.3f %s %llu %llu\n", (tl_ev[i].t - tl_ev[0].t) / 1e6, tl_ev[i].what,
                (unsigned long long)tl_ev[i].a, (unsigned long long)tl_ev[i].b);
        tl_n = 0;
        tl_from = -1;
    } else if ((long)f < tl_from + 4 && tl_n < 8192) {
        tl_ev[tl_n++] = (TlEv){t, what, a, b};
    }
    pthread_mutex_unlock(&tl_lock);
}
void vk_tl(const char *what, uint64_t a, uint64_t b) { tl_add((int64_t)plat_now_ns(), what, a, b); }
#endif
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing: the game's own 30 fps mode when we can't hold 60
// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks its mode from these counters (GPU time per frame), as on the Switch;
// but our frames can be slow for reasons its GPU time doesn't show (command translation, a slower CPU). So each
// presented frame's busy time is measured (present to present, minus the time the presenting thread was blocked in
// kernel waits and sleeps: idle - the game waits for vsync through its own threads); when
// frames don't fit 60 (12 of the last 60 over 16.2 ms), the counters report a frame of at least PACE_SLOW_NS: the game
// takes its 30 fps mode, at full speed. Back to the real times after 2 s with headroom (busy under 13 ms on average,
// at most 2 of the last 60 frames over). The game itself also tries 60 again now and then.
// LARECOMP_PACE=0: off.
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
// Written by the game's presenting thread, read while resolving GPU counters on the render thread.
static _Atomic bool pace_slow;
static uint64_t stat_pace_over;
static _Atomic int pace_on = -1;

// A frame's work in ms (the longest of the game's thread, the render thread and the GPU; smoothed), -1 unknown
static double g_work_ms;
double vk_frame_work_ms(void) { return g_work_ms > 0 ? g_work_ms : -1; }

// The last presented frame's GPU busy time in ms, -1 unknown (Video > Internal resolution > Dynamic: output_scale.c)
double vk_frame_gpu_ms(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    return g_pace_gpu_ms > 0 ? g_pace_gpu_ms : -1;
#else
    return -1;
#endif
}

void vk_pace_frame(void) {
    {   // (write-backs of passes the GPU has finished since: the game may read them this frame)
        uint64_t v = 0;
        if ((v = vk_completed_seq())) wb_apply(v);
    }
    if (pace_on < 0) { const char *e = getenv("LARECOMP_PACE"); pace_on = !e || atoi(e) != 0; }
    static uint64_t last, last_wait;
    static uint8_t over[60];
    static int idx, nover, calm;
    static double avg;  // busy ms, moving average (~20 frames)
#if defined(__ANDROID__) || defined(__OHOS__)
    static uint64_t slow_since, probe_at, probe_wait = 10000000000ull;
    static int last_mode = -1, last_resolution = -1;
    // A failed trial describes the old workload. Reconsider Auto immediately when the user changes resolution
    // or returns from a fixed FPS mode; otherwise its old exponential backoff can keep the new workload at 30
    // for up to 80 seconds. Keep ordinary hitches from restarting trials (and causing repeated oscillation).
    bool changed = last_mode != fps_mode_now() || last_resolution != g_settings.res_mode;
    last_mode = fps_mode_now();
    last_resolution = g_settings.res_mode;
    if (changed) {
        memset(over, 0, sizeof over);
        idx = nover = calm = 0;
        avg = 0;
        slow_since = probe_at = 0;
        probe_wait = 10000000000ull;
        pace_slow = pace_on && (fps_mode_now() == 1 || fps_mode_now() == 3);
        last = 0;  // discard the transition frame's timing, including menu time and resource reallocation
        LOG("[pace] settings changed: fresh %s pacing history\n", fps_mode_now() ? "fixed" : "auto");
    }
#endif
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
    bool first = !last;
    last = now, last_wait = w;
    extern bool g_benchmark;
    extern void benchmark_frame(double period, double busy, double game, double render, double gpu);
    if (g_benchmark && !first && p > 100000000ull) benchmark_frame(p / 1e6, (p > wt ? p - wt : 0) / 1e6, (p > wt ? p - wt : 0) / 1e6, -1, -1);  // (its window keeps these too)
    if (first || p > 100000000ull) return;  // (loading, a hitch: not a pace)
    double busy = (p > wt ? p - wt : 0) / 1e6;
    if (perf_trace_on()) perf_trace_note_game_pace(p, (uint64_t)(busy * 1e6), wt);
#if defined(__ANDROID__) || defined(__OHOS__)
    // LARECOMP_VK_ASYNC: the frame is two threads' work - the game's (busy) and the render thread's (its last frame)
    extern bool vk_async_on(void);
    extern uint64_t vk_async_frame_work_ns(void);
    double render_busy = vk_async_on() ? vk_async_frame_work_ns() / 1e6 : 0;
    double game_busy = busy;
    if (render_busy > busy) busy = render_busy;
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
    // (ADPF: clocks for 60 fps even in the 30 fps mode - with that mode's 33 ms as the target, a 21 ms frame looked
    // comfortable, the clocks stayed low and so did the mode)
    static int follow = -1;  // LARECOMP_ADPF_FOLLOW=1: the old target (the mode's own)
    if (follow < 0) follow = getenv("LARECOMP_ADPF_FOLLOW") != NULL;
    {   // LARECOMP_ADPF_GPU=1 (a test): the GPU's time too (API 35+), so its governor would raise its clock for 60 fps
        // as well. Accepted on the Snapdragon 8 Elite (2026-10-16) but nothing measurable changed: off by default.
        static int no_gpu = -1;
        if (no_gpu < 0) no_gpu = getenv("LARECOMP_ADPF_GPU") == NULL;
        static uint64_t last_busy;
        uint64_t total = gpu_busy_total, gpu = total - last_busy;
        last_busy = total;
        g_pace_gpu_ms = gpu / 1e6;
        // (per presented frame, against 60 fps's budget in either mode: a 30 fps frame renders one image too - its GPU
        // time is what a 60 fps frame would take, and halved it looked comfortable: the clock stayed low)
        // The render hint defaults to the established wall-time signal; CPU-only timing is opt-in.
        extern uint64_t vk_async_frame_cpu_ns(void);
        double hint_busy = game_busy;
        double render_cpu = vk_async_on() ? vk_async_frame_cpu_ns() / 1e6 : 0;
        if (render_cpu > hint_busy) hint_busy = render_cpu;
        // (Frame rate 30, fixed: no 60 fps trial to make room for - the budget is 30 fps's, so the governor stops
        // running the threads at clocks that would finish them in 13 ms of their 33. LARECOMP_AB=<n>:adpf30: the 60
        // fps budget on side B)
        // Three quarters of the frame, not all of it: the governor lowers the clocks until the work just fits its
        // target, and a phone whose frames weigh near 33 ms then went over it every few frames - each a vsync late, 50
        // ms: 17-20 fps at any quality where 0.2.6 held 30 (Mali-G925, #89; 0.2.9 brought the 33 ms budget)
        bool fixed30 = fps_mode_now() == 1 && AB("adpf30") != 1;
        uint64_t budget = fps_mode_now() == 3 ? 37500000ull  // (Frame rate 20: 20 fps's, three quarters)
                          : (follow && pace_slow) || fixed30 ? 25000000ull
                          : fps_mode_now() == 5 ? 8333333ull : 16666667ull;  // (Frame rate 120: 120 fps's)
        static double budget30 = -1;  // (LARECOMP_ADPF30_MS=<ms>, a test: the 30 fps budget instead of 25 ms)
        if (budget30 < 0) budget30 = getenv("LARECOMP_ADPF30_MS") ? atof(getenv("LARECOMP_ADPF30_MS")) : 0;
        if (budget30 > 0 && budget == 25000000ull) budget = (uint64_t)(budget30 * 1e6);
        plat_frame_work_gpu((uint64_t)(hint_busy * 1e6), no_gpu ? 0 : gpu, budget, (uint64_t)(game_busy * 1e6));
    }
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
    // Per world step: the game picks its present interval frame by frame (1: one step, 60 fps; 2: two steps, 30 fps),
    // and a 2-step frame's ~19 ms counted as a 60 fps frame over its budget - the pacer forced the 30 fps mode, which
    // made the game choose more 2-step frames, which kept it forced (2026-10-16, standing still in Mabe Village: left
    // alone the game kept 60 in 96% of its frames, forced 32% were at 30). Only a 1-step frame over 16.2 ms is slow
    // motion; the average is per step. LARECOMP_PACE_PER_FRAME=1: as before.
    extern int g_present_interval;
    static int per_frame = -1;
    if (per_frame < 0) per_frame = getenv("LARECOMP_PACE_PER_FRAME") != NULL;
    int steps = per_frame || g_present_interval < 1 ? 1 : g_present_interval;
    double step_busy = busy / steps;
    avg = avg ? avg + (step_busy - avg) * 0.05 : step_busy;
#else
    avg = avg ? avg + (busy - avg) * 0.05 : busy;
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
    if (g_benchmark) benchmark_frame(p / 1e6, busy, game_busy, render_busy, g_pace_gpu_ms);
    {   // (the frame's work - the game's thread, the render thread, the GPU, the longest - smoothed: framepace.c lets
        // a slow interval go once the work fits a faster one)
        double work = busy > g_pace_gpu_ms ? busy : g_pace_gpu_ms;
        g_work_ms = g_work_ms > 0 ? g_work_ms + (work - g_work_ms) * 0.1 : work;
    }
#endif
    static int log = -1;  // LARECOMP_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("LARECOMP_LOG_PACE") != NULL;
    if (log) {  // (with LARECOMP_VK_PROF also the frame's command translation and, of it, texture checks / uploads)
        static uint64_t le, lu;
#if defined(__ANDROID__) || defined(__OHOS__)
        extern int g_present_interval;
        extern int vk_ab(const char *what);
        LOG("[pace] period %.2f blocked %.2f busy %.2f ms exec %.2f tex %.2f interval %d slow %d game %.2f render %.2f gpu %.2f ab %d\n",
            p / 1e6, wt / 1e6, busy, (cum_exec - le) / 1e6, (prof_up_cum - lu) / 1e6, g_present_interval, pace_slow,
            game_busy, render_busy, g_pace_gpu_ms, vk_ab(NULL));
#else
        LOG("[pace] period %.2f blocked %.2f busy %.2f ms exec %.2f tex %.2f\n", p / 1e6, wt / 1e6, busy,
            (cum_exec - le) / 1e6, (prof_up_cum - lu) / 1e6);
#endif
        le = cum_exec, lu = prof_up_cum;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    // (or one that missed its vsync, whatever held it: with the render thread both halves can fit and the frame still
    // take two vsyncs - slow motion all the same)
    int o = steps == 1 && (busy > 16.2 || p > 20000000ull);
    // Low-volume diagnostics: distinguish real work from a late presentation without per-frame logcat traffic.
    // Deliberately independent of ADPF and of the decision below.
    static int trace = -1;
    if (trace < 0) { const char *e = getenv("LARECOMP_PACE_TRACE"); trace = e && atoi(e) != 0; }
    if (trace) {
        static uint64_t since;
        static int n, one, late_only, work_over, slow_n;
        static double game_sum, render_sum, period_sum, blocked_sum, busy_max;
        if (!since) since = now;
        n++; one += steps == 1; slow_n += pace_slow;
        late_only += steps == 1 && p > 20000000ull && busy <= 16.2;
        work_over += steps == 1 && busy > 16.2;
        game_sum += game_busy; render_sum += render_busy;
        period_sum += p / 1e6; blocked_sum += wt / 1e6;
        if (busy > busy_max) busy_max = busy;
        if (now - since >= 2000000000ull) {
            LOG("[pace-trace] n %d one %d late-only %d work-over %d forced30 %d period %.2f blocked %.2f game %.2f render %.2f max %.2f avg-step %.2f over %d retry %.0f\n",
                n, one, late_only, work_over, slow_n, period_sum / n, blocked_sum / n, game_sum / n,
                render_sum / n, busy_max, avg, nover, probe_wait / 1e9);
            since = now;
            n = one = late_only = work_over = slow_n = 0;
            game_sum = render_sum = period_sum = blocked_sum = busy_max = 0;
        }
    }
#else
    int o = busy > 16.2;
#endif
    stat_pace_over += o;
    nover += o - over[idx];
    over[idx] = (uint8_t)o;
    idx = (idx + 1) % 60;
    if (!pace_on) return;  // (measured and counted all the same: LARECOMP_LOG_PACE, the stats)
#if defined(__ANDROID__) || defined(__OHOS__)
    if (fps_mode_now()) {  // (Video: Frame rate 20 / 30 / 40-45 / 60 / 120) fixed: no measuring, no trials
        bool slow = fps_mode_now() == 1 || fps_mode_now() == 3;
        static int logged_fps;
        if (slow != pace_slow || fps_mode_fps() != logged_fps) LOG("[pace] frame rate set to %d fps\n", logged_fps = fps_mode_fps());
        pace_slow = slow;
        return;
    }
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
    // Trials: a 30 fps frame carries more of the game's CPU work than a 60 fps one, so the headroom test below rarely
    // passes there - one hitch (a pipeline compile) kept the overworld at 30 for good. Every probe_wait seconds at
    // 30 the game's own choice comes back for a trial; frames that don't fit within 3 s bring the 30 back (each
    // failed trial doubles the wait, up to 80 s; a trial that holds resets it).
    if (pace_slow && !slow_since) slow_since = now;
    if (probe_at && now - probe_at < 1000000000ull) nover = 0, memset(over, 0, sizeof over);  // (the game switching)
    if (probe_at && !pace_slow && now - probe_at >= 3000000000ull) probe_at = 0, probe_wait = 10000000000ull;
#endif
    if (!pace_slow && nover >= 12) {
        pace_slow = true, calm = 0;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy): the game's 30 fps mode\n", nover);
#if defined(__ANDROID__) || defined(__OHOS__)
        if (probe_at && now - probe_at < 3000000000ull && probe_wait < 80000000000ull) probe_wait *= 2;
        probe_at = 0;
        slow_since = now;
#endif
    } else if (pace_slow) {
        // headroom: busy well under a 60 fps frame on average, hardly a frame over (single spikes are normal play)
        calm = avg < 13.0 && nover <= 2 ? calm + 1 : 0;
#if defined(__ANDROID__) || defined(__OHOS__)
        // (headroom at 30 doesn't mean 60 fits: in the overworld this went back and forth every few seconds, slow
        // motion each time - it is a trial too, so a quick failure doubles the wait, and it waits a quarter of it)
        if (calm >= 120 && now - slow_since >= probe_wait / 4) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            probe_at = now;
            LOG("[pace] 120 frames with headroom: back to the game's own choice\n");
        }
#else
        if (calm >= 120) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            LOG("[pace] 2 s with headroom: back to the game's own choice\n");
        }
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
        else if (now - slow_since >= probe_wait) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            probe_at = now;
            LOG("[pace] trial: the game's own choice for a while (after %.0f s at 30 fps)\n", probe_wait / 1e9);
        }
        if (!pace_slow) slow_since = 0;
#endif
    }
}

// a pair's end counter (the 16 bytes after its start) is at least PACE_SLOW_NS after it while pace_slow
#if defined(__ANDROID__) || defined(__OHOS__)
// LARECOMP_FAST_COUNTERS=1 (a test): at most PACE_FAST_NS after it otherwise, so the game always tries its 60 fps
// mode and the pacer alone brings the 30 back. In the overworld its 60 fps frames averaged 10.5 ms busy, but 4.5%
// went over 16 ms in bursts: slow motion (the game steps its world once per frame), which the game's own threshold
// (it keeps 30 there at ~13-14 ms of GPU a frame) avoids. So by default the game chooses from the real times.
#define PACE_FAST_NS 8000000ull
#endif
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (!start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
#if defined(__ANDROID__) || defined(__OHOS__)
    static int fast = -1;
    if (fast < 0) fast = getenv("LARECOMP_FAST_COUNTERS") ? atoi(getenv("LARECOMP_FAST_COUNTERS")) : 0;
    // (Frame rate 45 as 60: the game in its 60 fps way)
    if ((!pace_slow && pace_on > 0 && (fast || fps_mode_now() == 2 || fps_mode_now() == 4 || fps_mode_now() == 5)) || fast == 2) {  // (2: with LARECOMP_PACE=0 too, a test)
        uint64_t max = start_entry[1] + ns_to_gpu_ticks(PACE_FAST_NS);
        return value > max ? max : value;
    }
#endif
    if (!pace_slow) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
#if defined(__ANDROID__) || defined(__OHOS__)
    static int keep_idle = -1;
    if (keep_idle < 0) keep_idle = getenv("LARECOMP_COUNTER_IDLE") != NULL;
    static int64_t last_end = -1, idle;  // (GPU ns: the previous submission's end; the idle between submissions so far)
    if (q->ts) {
        q->ts = false;
        uint64_t se[2];
        VkResult result = vkGetQueryPoolResults(g_vk.dev, q->pool, CQ_MAX, 2, sizeof se, se, 8, VK_QUERY_RESULT_64_BIT);
        if (result == VK_SUCCESS) {
            double per = g_vk.props.limits.timestampPeriod;
            int64_t s0 = (int64_t)((double)se[0] * per), s1 = (int64_t)((double)se[1] * per);
            if (last_end >= 0 && s0 > last_end) idle += s0 - last_end;
            if (cq_calibrated) {
                tl_add(s0 + cq_offset, "gpu: start of submission", q->seq, q->presentation);
                tl_add(s1 + cq_offset, "gpu: end of submission", q->seq, q->presentation);
            }
            {   // LARECOMP_LOG_GPU_IDLE=1: the GPU's idle between submissions, every ~2 s - after a frame's present (the
                // frame boundary) and inside a frame (the render thread's next chunk late), per frame and the largest
                static int on = -1;
                static bool prev_present;
                static int64_t gi_after, gi_within, gi_max, gi_t0;
                static int gi_frames, gi_big;
                if (on < 0) on = getenv("LARECOMP_LOG_GPU_IDLE") != NULL;
                if (on && last_end >= 0) {
                    int64_t gap = s0 > last_end ? s0 - last_end : 0;
                    if (prev_present) gi_after += gap, gi_frames++;
                    else gi_within += gap;
                    if (gap > gi_max) gi_max = gap;
                    gi_big += gap > 1000000;
                    if (!gi_t0) gi_t0 = s0;
                    if (s0 - gi_t0 > 2000000000 && gi_frames) {
                        LOG("[gpu-idle] per frame: %.2f ms after the present, %.2f ms within the frame (%d frames, %d gaps "
                            "over 1 ms, largest %.2f ms)\n", gi_after / 1e6 / gi_frames, gi_within / 1e6 / gi_frames, gi_frames,
                            gi_big, gi_max / 1e6);
                        gi_after = gi_within = gi_max = 0, gi_frames = gi_big = 0, gi_t0 = s0;
                    }
                }
                prev_present = q->presentation;
            }
            if (s1 > s0) {
                uint64_t ns = (uint64_t)(s1 - (s0 > last_end ? s0 : last_end > s1 ? s1 : last_end));
                gpu_busy_total += ns;
                vk_timing_trace_submission(ns, q->presentation);
            }
            if (s1 > last_end) last_end = s1;
            perf_trace_gpu_submit(s0, s1, q->presentation ? 1 : 0, q->seq, q->host_submit_ns, q->perf_frame_id,
                                  cq_offset, cq_calibrated ? 1 : 0);
        } else vk_timing_trace_query_failure(result, 0, q->seq);
    }
#endif
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    VkResult result = vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT);
    if (result == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            const uint64_t *start = k ? q->out[k - 1] : NULL;
#if defined(__ANDROID__) || defined(__OHOS__)
            bool idle_matched = false;
            {   // a pair's end (16 bytes after a start seen before): the start's value + the busy time in between
                static struct { uint64_t *out; uint64_t val; int64_t raw, idle; } seen[4];
                static int nseen;
                int64_t raw = (int64_t)((double)t[k] * per);
                for (int j = 0; j < 4 && !keep_idle; j++)
                    if (seen[j].out && seen[j].out + 2 == q->out[k]) {
                        int64_t busy = raw - seen[j].raw - (idle - seen[j].idle);
                        uint64_t v = seen[j].val + ns_to_gpu_ticks((uint64_t)(busy > 0 ? busy : 0));
                        if (v < gpu) gpu = v;
                        start = seen[j].out;
                        idle_matched = true;
                        break;
                    }
                seen[nseen & 3].out = q->out[k];
                seen[nseen & 3].val = gpu;
                seen[nseen & 3].raw = raw;
                seen[nseen & 3].idle = idle;
                nseen++;
            }
#endif
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            uint64_t delivered = pace_end_counter(start, q->out[k], gpu);
#if defined(__ANDROID__) || defined(__OHOS__)
            if (vk_timing_trace_on()) {
                VkTimingCounter sample = {.address = (uint64_t)(uintptr_t)q->out[k], .frame = q->frame[k],
                    .seq = q->seq, .host_ns = q->host_ns[k], .raw_ns = (int64_t)((double)t[k] * per), .idle_ns = idle,
                    .gpu_ticks = gpu, .delivered_ticks = delivered, .idle_matched = idle_matched};
                vk_timing_trace_counter(&sample);
            }
#endif
            q->out[k][1] = delivered;
        }
        stat_counters_gpu += q->n;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    else vk_timing_trace_query_failure(result, q->n, q->seq);
#endif
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done
    wb_apply(done);
    pthread_mutex_lock(&cq_lock);
#if defined(__ANDROID__) || defined(__OHOS__)
    for (;;) {  // oldest first
        int best = -1;
        for (int i = 0; i < SUBS; i++)
            if ((cq[i].n || cq[i].ts) && cq[i].seq <= done && (best < 0 || cq[i].seq < cq[best].seq)) best = i;
        if (best < 0) break;
        cq_resolve(best);
        cq[best].ts = false;
    }
#else
    for (int i = 0; i < SUBS; i++) if (cq[i].n && cq[i].seq <= done) cq_resolve(i);
#endif
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        int cp_on = cpu_probe_on();
        uint64_t cp_w0 = cp_on ? plat_now_ns() : 0;
        bool ring_done = false;
        if (ring_skip_wait_on()) ring_done = vk_completed_seq() >= s->seq;
        if (!ring_done) vk_wait_seq(s->seq);
        if (cp_on) { cp.sub_waits++; cp.sub_wait_ns += plat_now_ns() - cp_w0; }
        cq_resolve_done(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
                prof_gpu += (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod);
            s->ts = false;
        }
        if (set_batch_mode_get() != 2 || s->cur_pool >= 1) {
            // Mode 2 (probe batch) keeps each slot's descriptor pools and per-layout batches across submissions while
            // the current pool has room: the 16-set batch left over from one submission is consumed by the next ones.
            // Once a second pool was created, reset here (the slot's previous submission is done) and start over.
            for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
            s->cur_pool = 0;
            s->cur_pool_sets = 0;
            memset(s->sb, 0, sizeof s->sb);
        }
        if (s->cpool) vkResetCommandPool(g_vk.dev, s->cpool, 0);
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = false;
        s->nchain = 0;
    }
    return s;
}

// A submission slot's command buffers come from its own pool, reset whole (keeping its memory) when the slot is reused
// (sub). Begun again instead, each buffer reset itself implicitly: Qualcomm's driver then gave its memory back and
// allocated it again while recording (vkBeginCommandBuffer ~6% of the render thread, plus malloc / munmap).
static void begin_cb(Sub *s, VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    if (!s->cpool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g_vk.qfam};
        VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &s->cpool));
    }
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->cpool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    *begun = true;
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
static void upload_begin_barrier(VkCommandBuffer cb) {
#if defined(__ANDROID__) || defined(__OHOS__)
    static int narrow = -1;
    if (narrow < 0) {
        const char *e = getenv("LARECOMP_VK_UPLOAD_BARRIER");
        narrow = e && atoi(e) != 0;  // experimental: no repeatable frame-time benefit established yet
    }
    if (narrow) {
        // This buffer only records copies, clears and initial image-layout transitions. Prior submissions may
        // still read or write the upload destinations: retain ALL_COMMANDS on the source side (including WAR
        // execution ordering), but only the following transfer reads/writes need to wait. Image initialization
        // supplies its own image barrier; the end-of-upload publication barrier remains conservative.
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
        return;
    }
#endif
    vk_full_barrier(cb);
}
VkCommandBuffer vk_cmd(void) {
    if (g_vk_cmd_override_cb) return g_vk_cmd_override_cb;
    if (cpu_probe_on()) cp.vkcmd_calls++;
    // (C4) Fast path: sub() only changes when a submission is issued or the frame slot rotates. Reuse the slot pointer
    // while both are unchanged; the full checks still run on every boundary. LARECOMP_VKCMD_FAST=1 gates it.
    static int vkcmd_fast = -1;
    if (vkcmd_fast < 0) {
        const char *e = getenv("LARECOMP_VKCMD_FAST");
        vkcmd_fast = e && *e && atoi(e) != 0;
        if (vkcmd_fast) LOG("[vk] vk_cmd fast path: on (LARECOMP_VKCMD_FAST)\n");
    }
    static Sub *last_s;
    static uint64_t last_submit = ~0ull;
    static int last_cur = -1;
    Sub *s;
    if (vkcmd_fast && last_s && last_submit == submit_seq && last_cur == cur_sub && last_s->seq == submit_seq + 1) s = last_s;
    else { s = sub(); if (vkcmd_fast) { last_s = s; last_submit = submit_seq; last_cur = cur_sub; } }
    if (!s->main_begun) {
        begin_cb(s, &s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_QUERIES};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CQ_QUERIES);
#if defined(__ANDROID__) || defined(__OHOS__)
            if (q->pool) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, q->pool, CQ_MAX);  // (the start)
#endif
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof && prof_qp) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
    }
    return s->main;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(s, &s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        upload_begin_barrier(s->upload);
    }
    return s->upload;
}

static int pass_barrier_mode = -1;  // 0: full (default), 1: scoped pass barrier (LARECOMP_VK_BARRIER=scoped)
static int pass_barrier_mode_get(void) {
    if (pass_barrier_mode >= 0) return pass_barrier_mode;
    const char *e = getenv("LARECOMP_VK_BARRIER");
    pass_barrier_mode = 0;
    if (e && (!strcasecmp(e, "scoped") || !strcmp(e, "1") || !strcasecmp(e, "true"))) pass_barrier_mode = 1;
    LOG("[vk] pass barrier: %s (LARECOMP_VK_BARRIER=%s)\n", pass_barrier_mode ? "scoped" : "full", e ? e : "default");
    return pass_barrier_mode;
}

static void vk_barrier_timed(VkCommandBuffer cb, const VkDependencyInfo *di) {
    if (prof > 0) {
        uint64_t t0 = plat_now_ns();
        vkCmdPipelineBarrier2(cb, di);
        uint64_t dt = plat_now_ns() - t0;
        atomic_fetch_add_explicit(&prof_bar_all_calls, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&prof_bar_all_ns, dt, memory_order_relaxed);
    } else {
        vkCmdPipelineBarrier2(cb, di);
    }
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vk_barrier_timed(cb, &di);
}
void vk_pass_barrier_export(VkCommandBuffer cb);

// LARECOMP_VK_BARRIER=scoped: same "all prior writes visible to all following work" semantics at a pass boundary,
// without ALL_COMMANDS/MEMORY_WRITE/READ: explicit shader/attachment/transfer stages and accesses.  A/B-only for
// the first HAP; default remains vk_full_barrier().
static void vk_pass_barrier(VkCommandBuffer cb) {
    if (pass_barrier_mode_get() == 0) {
        vk_full_barrier(cb);
        return;
    }
    const VkPipelineStageFlags2 st =
        VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
        VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT |
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = st,
                           .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                            VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = st,
                           .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
                                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT |
                                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
                                            VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vk_barrier_timed(cb, &di);
}
void vk_pass_barrier_export(VkCommandBuffer cb) { vk_pass_barrier(cb); }

static void ring_retire(void);
void vc_flush(void);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
#if defined(__ANDROID__) || defined(__OHOS__)
#define GP_MAX 8192  // (LARECOMP_GPUPROF_DRAWS=1: a mark before every draw too - its shaders, size and GPU time; ~2,700 a 1.8.2 frame)
#else
#define GP_MAX 512
#endif
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
// Allocate only for explicitly profiled frames. Keep the existing timestamp sequence and defer I/O to the report.
static GpAttachments *gp_atts, *gp_current;
static GpAttachments *gp_attachment_row(int index) {
    const char *e = getenv("LARECOMP_GPUPROF_ATTACHMENTS");
    if (!e || strcmp(e, "1")) return NULL;
    if (!gp_atts) gp_atts = calloc(GP_MAX, sizeof *gp_atts);
    return gp_atts ? &gp_atts[index] : NULL;
}
static void gp_report_attachments(void) {
    for (int i = 0; gp_atts && i < gp_n; ++i) {
        const GpAttachments *p = &gp_atts[i];
        if (!p->samples) continue;
        const VkFormat *f = p->formats;
        LOG("[gp-attachments] mark=%d area=%ux%u samples=%u slots=%u dropped=%x active=%x load=%x clear=%x store=%x "
            "folded=%u full=%x partial=%x formats=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            i, p->w, p->h, p->samples, p->slots, p->dropped, p->active, p->load, p->clear, p->store,
            p->folded, p->explicit_full, p->explicit_other, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9]);
    }
}
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
#if defined(__ANDROID__) || defined(__OHOS__)
// Describe the boundary after the existing GPU mark. Adding a timestamp here would change the interval.
enum GpSplit { GP_FIRST_PART = 1, GP_PASS_CHUNK, GP_LONG_PASS };
static uint8_t gp_split[GP_MAX];
static bool gp_log_submits;
static void gp_report_splits(void) {
    if (!gp_log_submits) return;
    static const char *const names[] = {NULL, "first-part", "pass-chunk", "long-pass"};
    for (int i = 0; i < gp_n; i++)
        if (gp_split[i]) LOG("[gp-submit] after=%d reason=%s\n", i, names[gp_split[i]]);
}
#endif
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= GP_MAX - 1) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (!gp_n) {
        const char *e = getenv("LARECOMP_GPUPROF_SUBMITS");
        gp_log_submits = e && !strcmp(e, "1");
    }
    if (gp_log_submits) gp_split[gp_n] = 0;
#endif
    gp_n++;
}
void vk_gp_note(VkCommandBuffer cb, const char *what) { gp_mark(cb, "%s", what); }  // (device.c: the present's steps)
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    static uint64_t t[GP_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
#if defined(__ANDROID__) || defined(__OHOS__)
        gp_report_splits();
#endif
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
        LOG("[gpuprof] (last mark: %s)\n", gp_label[gp_n - 1]);
        gp_report_attachments();
    }
    free(gp_atts);
    gp_atts = gp_current = NULL;
    gp_n = 0;
}

// (Batch 7 LARECOMP_QSUB_V1) Submit through the Vulkan 1.0 vkQueueSubmit entry point instead of vkQueueSubmit2.
// On Maleoon 935 the sync2 submit path costs ~2.7-3.4 ms/frame; the v1 entry may take a cheaper driver path.
static int qsub_v1_env = -1;
static int qsub_v1_on(void) {
    if (qsub_v1_env < 0) {
        const char *e = getenv("LARECOMP_QSUB_V1");
        qsub_v1_env = e && *e && atoi(e) != 0;
        if (qsub_v1_env) LOG("[vk] vkQueueSubmit (v1) selected (LARECOMP_QSUB_V1)\n");
    }
    return qsub_v1_env;
}
pthread_mutex_t g_vk_queue_m = PTHREAD_MUTEX_INITIALIZER;
static VkResult qsubmit_one(const VkSubmitInfo2 *si, VkFence fence) {
    pthread_mutex_lock(&g_vk_queue_m);
    VkResult r;
    if (!qsub_v1_on()) r = vkQueueSubmit2(g_vk.queue, 1, si, fence);
    else {
    VkSemaphore ws[2], ss[2];
    VkPipelineStageFlags wst[2];
    uint64_t wvals[2], svals[2];
    uint32_t nw = 0, ns = 0, nc = si->commandBufferInfoCount;
    for (uint32_t i = 0; i < si->waitSemaphoreInfoCount && nw < 2; i++) {
        ws[nw] = si->pWaitSemaphoreInfos[i].semaphore;
        wst[nw] = (VkPipelineStageFlags)si->pWaitSemaphoreInfos[i].stageMask;
        wvals[nw++] = 0;
    }
    for (uint32_t i = 0; i < si->signalSemaphoreInfoCount && ns < 2; i++) {
        ss[ns] = si->pSignalSemaphoreInfos[i].semaphore;
        svals[ns] = ss[ns] == g_vk.timeline ? si->pSignalSemaphoreInfos[i].value : 0;
        ns++;
    }
    VkCommandBuffer cbs[2];
    if (nc > 2) nc = 2;
    for (uint32_t i = 0; i < nc; i++) cbs[i] = si->pCommandBufferInfos[i].commandBuffer;
    VkTimelineSemaphoreSubmitInfo tsi = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                         .waitSemaphoreValueCount = nw, .pWaitSemaphoreValues = nw ? wvals : NULL,
                                         .signalSemaphoreValueCount = ns, .pSignalSemaphoreValues = ns ? svals : NULL};
    VkSubmitInfo s1 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &tsi,
                       .waitSemaphoreCount = nw, .pWaitSemaphores = nw ? ws : NULL, .pWaitDstStageMask = nw ? wst : NULL,
                       .commandBufferCount = nc, .pCommandBuffers = cbs,
                       .signalSemaphoreCount = ns, .pSignalSemaphores = ns ? ss : NULL};
    r = vkQueueSubmit(g_vk.queue, 1, &s1, fence);
    }
    pthread_mutex_unlock(&g_vk_queue_m);
    return r;
}

// (Batch 5 LARECOMP_SUBMIT_THREAD) Offload vkQueueSubmit2 to one worker thread so its driver cost (measured
// ~2.9 ms/frame on Maleoon 935) is not on the render thread. The render thread still records, flushes descriptor writes
// and owns all sequencing; the worker only calls vkQueueSubmit2 in FIFO order. Disabled with profiling/probing so the
// existing measurements stay attributable to the same path.
#if defined(__ANDROID__) || defined(__OHOS__)
#define SUBMIT_Q 32
typedef struct {
    VkSubmitInfo2 si;
    VkCommandBufferSubmitInfo cbs[16];
    VkSemaphoreSubmitInfo sig[2];
    VkSemaphoreSubmitInfo wt;
    VkFence fence;
    uint64_t seq;
} SubmitJob;
static SubmitJob submit_q[SUBMIT_Q];
static uint32_t submit_q_head, submit_q_tail;
static pthread_mutex_t submit_q_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t submit_q_cv = PTHREAD_COND_INITIALIZER;
static _Atomic int submit_thread_state;  // 0 uninit, 1 on, 2 failed
static _Atomic int submit_thread_err;
static _Atomic uint64_t submit_q_done;
static pthread_mutex_t submit_done_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t submit_done_cv = PTHREAD_COND_INITIALIZER;
static void *submit_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&submit_q_m);
        while (submit_q_head == submit_q_tail) pthread_cond_wait(&submit_q_cv, &submit_q_m);
        SubmitJob j = submit_q[submit_q_tail % SUBMIT_Q];
        submit_q_tail++;
        pthread_cond_broadcast(&submit_q_cv);
        pthread_mutex_unlock(&submit_q_m);
        j.si.pCommandBufferInfos = j.cbs;
        j.si.pSignalSemaphoreInfos = j.sig;
        j.si.pWaitSemaphoreInfos = &j.wt;
        VkResult r = qsubmit_one(&j.si, j.fence);
        if (r != VK_SUCCESS) { atomic_store(&submit_thread_err, (int)r); LOG("[vk] submit thread: vkQueueSubmit2 failed %d (seq %llu)\n", (int)r, (unsigned long long)j.seq); }
        pthread_mutex_lock(&submit_done_m);
        atomic_fetch_add(&submit_q_done, 1);
        pthread_cond_broadcast(&submit_done_cv);
        pthread_mutex_unlock(&submit_done_m);
    }
    return NULL;
}
static int submit_thread_on(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("LARECOMP_SUBMIT_THREAD");
        m = !(e && *e && atoi(e) == 0);  // (baseline: on by default; =0 turns it off)
    }
    return m;
}
static bool submit_thread_ready(void) {
    if (!submit_thread_on() || prof > 0 || cpu_probe_on()) return false;
    int st = atomic_load(&submit_thread_state);
    if (st == 0) {
        pthread_t th;
        if (pthread_create(&th, NULL, submit_thread_fn, NULL)) { atomic_store(&submit_thread_state, 2); return false; }
        pthread_detach(th);
        atomic_store(&submit_thread_state, 1);
        LOG("[vk] vkQueueSubmit2 on a worker thread (LARECOMP_SUBMIT_THREAD)\n");
        return true;
    }
    return st == 1;
}
static void submit_thread_enqueue(const SubmitJob *j) {
    pthread_mutex_lock(&submit_q_m);
    while (submit_q_head - submit_q_tail >= SUBMIT_Q) pthread_cond_wait(&submit_q_cv, &submit_q_m);
    submit_q[submit_q_head % SUBMIT_Q] = *j;
    submit_q_head++;
    pthread_cond_signal(&submit_q_cv);
    pthread_mutex_unlock(&submit_q_m);
}
// Render thread barrier: the driver has received every submission queued so far. Called at the start of a frame so
// descriptor writes/command recording of this frame cannot overtake the previous frame's vkQueueSubmit2. The wait is
// outside the perf-trace CPU measurement; in steady state the worker has already finished during the previous tail.
static void submit_thread_drain(void) {
    if (atomic_load(&submit_thread_state) != 1) return;
    uint64_t target;
    pthread_mutex_lock(&submit_q_m);
    target = submit_q_head;
    pthread_mutex_unlock(&submit_q_m);
    pthread_mutex_lock(&submit_done_m);
    while (atomic_load(&submit_q_done) < target) pthread_cond_wait(&submit_done_cv, &submit_done_m);
    pthread_mutex_unlock(&submit_done_m);
}
#else
static void submit_thread_drain(void) {}
#endif

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
static bool dchain;              // the last GPU work recorded was a dispatch; since then only binds and state
static VkCommandBuffer dchain_cb;
static bool dchain_after;        // that dispatch's barrier after it is still owed

void vk_arena_flush_pending(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    uint64_t st0 = prof ? plat_now_ns() : 0;
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[16];
    int n = 0;
    vc_flush();
#if defined(__ANDROID__) || defined(__OHOS__)
    ga_flush_dirty();  // (the arena's CPU writes, before the GPU reads them)
#endif
    vk_arena_flush_pending();  // b460: flush host-cached transient arenas before submit
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    for (int ci = 0; ci < (int)s->nchain; ci++)  // b277: command buffers closed by renderer_cb_split, in order
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->chain[ci]};
    s->nchain = 0;
    if (dchain_after) {
        vk_full_barrier(s->main);
        dchain_after = false;
    }
    dchain = false;
    if (g_vk_pre_cb) {  // b465: cached MLN game command buffer, before the live main buffer (compute/writeback/present)
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                                .commandBuffer = g_vk_pre_cb};
        g_vk_pre_cb = VK_NULL_HANDLE;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (vk_counter_mode() == 2 && cq[cur_sub].pool) {  // the submission's end (cq_resolve: the idle between submissions)
        vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, cq[cur_sub].pool, CQ_MAX + 1);
        pthread_mutex_lock(&cq_lock);
        cq[cur_sub].ts = true;
        cq[cur_sub].presentation = wait != VK_NULL_HANDLE || signal != VK_NULL_HANDLE;
        cq[cur_sub].host_submit_ns = plat_now_ns();
        cq[cur_sub].perf_frame_id = renderer_present_count();
        pthread_mutex_unlock(&cq_lock);
    }
#endif
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    VK_CHECK(vkEndCommandBuffer(s->main));
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    {   // With the waiter thread on fences nothing reads the timeline, so it isn't signalled: each signal of Mesa's
        // emulated one (Turnip over KGSL) waited in the kernel for the GPU - Galaxy Tab A9+ 14.8 / 15.7 -> 19.7 fps in
        // the world, the GPU's idle inside a frame ~14 -> ~7.5 ms (2026-11-14). LARECOMP_SEQ_NO_TIMELINE=0: signalled.
        static int no_tl = -1;
        if (no_tl < 0) no_tl = !getenv("LARECOMP_SEQ_NO_TIMELINE") || atoi(getenv("LARECOMP_SEQ_NO_TIMELINE")) != 0;
        if (no_tl && seq_thread_on() && seq_fences_on) {
            si.signalSemaphoreInfoCount = signal ? 1 : 0;
            si.pSignalSemaphoreInfos = signal ? &sig[1] : NULL;
        }
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    {   // (gpu_floor.c: the clock floor's beat, a command on a kernel context of its own, at most every 8 ms; before the
        // submission, so the clock is up when its work reaches the GPU)
        extern void vk_gpu_floor_beat(void);
        vk_gpu_floor_beat();
    }
#endif
    pending_upd_flush();  // descriptor writes deferred by stage_set_miss must land before the queue sees these sets
    pending_upd_drain();
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_subpre += x_ - st0; st0 = x_; }
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
#if defined(__ANDROID__) || defined(__OHOS__)
        uint64_t trace_start = vk_timing_trace_on() ? SDL_GetTicksNS() : 0;
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
        WdMark wd_mark = vk_wd_enter(WD_R_SUBMIT, submit_seq + 1);  // (freeze watchdog; seq_fence_for may wait inside it)
#endif
        uint64_t q0 = prof ? plat_now_ns() : 0;
        int cp_sub_on = cpu_probe_on();
        uint64_t cp_sub0 = cp_sub_on ? plat_now_ns() : 0;
        VkResult sr = VK_SUCCESS;
#if defined(__ANDROID__) || defined(__OHOS__)
        VkFence sfence = seq_fence_for(submit_seq + 1);
        if (submit_thread_ready()) {
            SubmitJob sj;
            memset(&sj, 0, sizeof sj);
            sj.si = si;
            memcpy(sj.cbs, cbs, sizeof sj.cbs);
            memcpy(sj.sig, sig, sizeof sj.sig);
            sj.wt = wt;
            sj.si.pCommandBufferInfos = sj.cbs;
            sj.si.pSignalSemaphoreInfos = sj.sig;
            sj.si.pWaitSemaphoreInfos = &sj.wt;
            sj.fence = sfence;
            sj.seq = submit_seq + 1;
            submit_thread_enqueue(&sj);
            int te = atomic_load(&submit_thread_err);
            if (te) sr = (VkResult)te;
        } else {
            sr = qsubmit_one(&si, sfence);
        }
#else
        sr = qsubmit_one(&si, seq_fence_for(submit_seq + 1));
#endif
        if (prof) prof3_qsub += plat_now_ns() - q0;
        if (cp_sub_on) {
            uint64_t sub_dt = plat_now_ns() - cp_sub0;
            cp.submit_calls++;
            cp.submit_ns += sub_dt;
            if (wait != VK_NULL_HANDLE || signal != VK_NULL_HANDLE) {
                cp.submit_present++; cp.submit_pres_calls++; cp.submit_pres_ns += sub_dt;
            } else {
                cp.submit_work_calls++; cp.submit_work_ns += sub_dt;
            }
        }
#if defined(__ANDROID__) || defined(__OHOS__)
        vk_wd_leave(wd_mark);
        tl_add((int64_t)plat_now_ns(), wait || signal ? "render: submitted (present)" : "render: submitted", submit_seq + 1, 0);
        if (trace_start) vk_timing_trace_wait(VK_TIMING_SUBMIT, SDL_GetTicksNS() - trace_start);
#endif
        if (sr == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
        VK_CHECK(sr);
        PROF_ADD(prof_submit);
    }
    uint64_t pt0 = prof ? plat_now_ns() : 0;
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    seq_submitted(submit_seq);
#if defined(__ANDROID__) || defined(__OHOS__)
    last_submit_ns = SDL_GetTicksNS();
    if (wait != VK_NULL_HANDLE || signal != VK_NULL_HANDLE) frame_draws = 0, frame_part_done = false;  // (the present: a new frame)
    else frame_part_done = true;
    if (game_pending) work_seq = submit_seq;  // (cleared when backend_execute is done: flushes inside it come first)
#endif
    pthread_mutex_unlock(&seq_lock);
    {
        static int log = -1;  // (LARECOMP_LOG_SYNCSEQ, renderer_wait_seq)
        if (log < 0) log = getenv("LARECOMP_LOG_SYNCSEQ") != NULL;
        if (log) LOG("[syncseq] t %.2f submitted seq %llu%s\n", SDL_GetTicksNS() / 1e6, (unsigned long long)submit_seq, signal ? " (present)" : "");
    }
    cur_sub = (cur_sub + 1) % subs_count();
    stat_flushes++;
    cum_submits++;
    uint64_t c0 = prof ? plat_now_ns() : 0;
    vk_collect_dead();
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_collect += x_ - c0; c0 = x_; }
    g_exec_s = (uint32_t)(SDL_GetTicksNS() / 1000000000ull);  // (Prog.used_s)
    ring_retire();
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_ringret += x_ - c0; c0 = x_; }
    pipe_evict();
    prog_evict();
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_evict += x_ - c0; prof3_subpost += x_ - pt0; }
#if defined(__ANDROID__) || defined(__OHOS__)
    // b355: with the submit worker on, an async enqueue can leave the very submission that signals the present
    // semaphore (and any work queued right before it) still in the worker's software queue when the caller goes on to
    // vkQueuePresentKHR: the present then races ahead of the rendering work / waits on a semaphore whose signal has not
    // been submitted yet (load-dependent tearing / stripe artifacts).  Present submissions are rare (once a frame):
    // wait until the worker has handed everything through this point to the driver before returning.
    if (wait != VK_NULL_HANDLE || signal != VK_NULL_HANDLE) submit_thread_drain();
#endif
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

// b277 experiment (LARECOMP_MLN_FLUSHFS_MODE=split): close the current main command buffer and continue the frame in a
// fresh one from the same pool, with NO queue submission, no wait, no CPU-side submit side effects (upload/cmd-buffer
// flush, descriptor update flush, slot rotation, collects). Separates "command buffer boundary" from "queue submit".
void renderer_cb_split(void) {
    Sub *s = sub();
    if (!s->main_begun || !s->main || !s->cpool || s->nchain >= 8) return;
    VK_CHECK(vkEndCommandBuffer(s->main));
    s->chain[s->nchain++] = s->main;
    s->main = VK_NULL_HANDLE;
    s->main_begun = false;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->cpool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer nb = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, &nb));
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(nb, &bi));
    s->main = nb;
    s->main_begun = true;
    ss_forget();
}

#if defined(__ANDROID__) || defined(__OHOS__)
static void submit_profiled_split(enum GpSplit reason) {
    if (!g_gpuprof_frame || !gp_log_submits || !gp_n || gp_n >= GP_MAX - 1) {
        renderer_submit();
        return;
    }
    int mark = gp_n - 1;
    uint64_t before = submit_seq;
    renderer_submit();
    // An empty submit does not advance the sequence. Never tag an ambiguous or truncated interval.
    if (g_gpuprof_frame && gp_n == mark + 1 && submit_seq == before + 1)
        gp_split[mark] = (uint8_t)reason;
}
#endif

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (subs[cur_sub].main_begun || subs[cur_sub].upload_begun ? 1 : 0);
#if defined(__ANDROID__) || defined(__OHOS__)
    static int fence_present = -1;
    if (fence_present < 0) fence_present = getenv("LARECOMP_FENCE_PRESENT") != NULL;
    if (!game_pending && work_seq && !fence_present) q = work_seq;
    static int log = -1;
    if (log < 0) log = getenv("LARECOMP_LOG_SYNCSEQ") != NULL;
    if (log) LOG("[syncseq] t %.2f fence -> seq %llu (submitted %llu, work %llu, begun %d/%d, tid %d)\n", SDL_GetTicksNS() / 1e6,
                 (unsigned long long)q, (unsigned long long)submit_seq, (unsigned long long)work_seq, subs[cur_sub].main_begun,
                 subs[cur_sub].upload_begun, (int)pthread_gettid_np(pthread_self()));
#endif
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_timing_trace_fence(seq, s);
#endif
    static int log = -1;  // LARECOMP_LOG_SYNCSEQ=1: which submission each SyncWait waits for (vs the last one) and how long
    if (log < 0) log = getenv("LARECOMP_LOG_SYNCSEQ") != NULL;
    uint64_t t0 = log ? SDL_GetTicksNS() : 0;
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
    if (log) LOG("[syncseq] t %.2f wait seq %llu (submitted %llu): %.2f ms, frame %llu\n", t0 / 1e6, (unsigned long long)seq,
                 (unsigned long long)s, (SDL_GetTicksNS() - t0) / 1e6, (unsigned long long)vk_frame_counter());
}

static uint64_t prof3_batch_calls, prof3_batch_sets;
// (CPU-2) A pool of this submission with room for `need` more sets; a fresh pool past its 8192.
static VkDescriptorPool sub_pool(Sub *s, int need) {
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 16) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                                            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32768},
                                            {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1024},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048}};  // (reflection compute)
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = 8, .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
            s->cur_pool_sets = 0;
        }
        if (s->cur_pool_sets + need <= 8192) return s->pools[s->cur_pool];
        s->cur_pool++;
        s->cur_pool_sets = 0;
    }
}

static int set_batch_mode = -1;  // 0: single alloc (default), 1: legacy 128-slot hash batch, 2: 256-slot open-address batch
static int set_batch_mode_get(void) {
    if (set_batch_mode >= 0) return set_batch_mode;
    const char *e = getenv("LARECOMP_SET_BATCH");
    int m = 0;  // default: single set allocation (r1: 28.2 ms render_cpu vs 33.0 / 45.1 for batch modes)
    if (e && *e) {
        if (!strcmp(e, "0")) m = 0;
        else if (!strcmp(e, "1") || !strcasecmp(e, "legacy")) m = 1;
        else if (!strcmp(e, "2") || !strcasecmp(e, "probe")) m = 2;
        else m = atoi(e) ? 2 : 0;
    }
    set_batch_mode = m;
    LOG("[vk] descriptor set allocator: %s (LARECOMP_SET_BATCH=%s)\n",
        m == 0 ? "single" : m == 1 ? "legacy hash batch" : "probe batch", e ? e : "default");
    return m;
}

static bool set_batch_fill(Sub *s, SetBatch *b, VkDescriptorSetLayout layout) {
    VkDescriptorPool pool = sub_pool(s, SET_BATCH);
    VkDescriptorSetLayout layouts[SET_BATCH];
    for (int i = 0; i < SET_BATCH; i++) layouts[i] = layout;
    VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                      .descriptorPool = pool, .descriptorSetCount = SET_BATCH, .pSetLayouts = layouts};
    VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, b->sets);
    if (r != VK_SUCCESS) { b->layout = VK_NULL_HANDLE, b->n = b->next = 0; return false; }
    b->layout = layout, b->n = SET_BATCH, b->next = 0;
    s->cur_pool_sets += SET_BATCH;
    prof3_batch_calls++, prof3_batch_sets += SET_BATCH;
    prof_alloc_calls++, prof_alloc_sets += SET_BATCH;
    return true;
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    Sub *s = sub();
    int mode = set_batch_mode_get();
    if (mode && layout) {
        uint32_t h = (uint32_t)((((uintptr_t)layout >> 4) * 2654435761u) ^ 0x9e3779b9u);
        if (mode == 1) {
            SetBatch *b = &s->sb[(h ^ (h >> 13)) & 127];  // legacy: direct-mapped 128 slots (collides across layouts)
            if (b->layout != layout || b->next >= b->n)
                if (!set_batch_fill(s, b, layout)) goto single_alloc;
            prof3_batch_used++;
            return b->sets[b->next++];
        }
        // mode 2: open addressing with 256 slots; a layout keeps its slot for the whole submission, so an
        // unconsumed 16-set batch is never thrown away because another layout hashed to the same slot.
        uint32_t slot = (h ^ (h >> 13)) & (SET_BATCH_SLOTS - 1);
        for (int probe = 0; probe < 48; probe++, slot = (slot + 1) & (SET_BATCH_SLOTS - 1)) {
            SetBatch *b = &s->sb[slot];
            if (b->layout == layout) {
                if (b->next >= b->n && !set_batch_fill(s, b, layout)) goto single_alloc;
                prof3_batch_used++;
                return b->sets[b->next++];
            }
            if (b->layout == VK_NULL_HANDLE) {
                if (!set_batch_fill(s, b, layout)) goto single_alloc;
                prof3_batch_used++;
                return b->sets[b->next++];
            }
        }
    }
single_alloc:
    for (;;) {
        VkDescriptorPool pool = sub_pool(s, 1);
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) {
            s->cur_pool_sets++;
            prof_alloc_calls++, prof_alloc_sets++, prof3_batch_used++;
            return set;
        }
        s->cur_pool++;
        s->cur_pool_sets = 0;
    }
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed. The default policy returns extra chunks after 300 unused presents.
// On devices sold with up to 4 GB of RAM (reported MemTotal below 4 GiB), 16 MB chunks and 2 kept - the 64 MB ones, 4
// kept, were a quarter of the GPU memory the Android killed the game over, as the world loaded (Galaxy Tab A9+,
// 2026-11-08). Leave 6 GB devices on the normal path. Video > "RAM saving" (g_settings.low_ram: Automatic / On / Off)
// chooses, read once as the app starts; LARECOMP_LOW_RAM=1 / 0 overrides both.
// What Automatic picks on this device, and its MemTotal in MB (the menu says it)
bool vk_low_ram_auto(long *total_mb) {
    static long total_kb = -1;
    if (total_kb < 0) {
        total_kb = 0;
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) {
            if (fscanf(f, "MemTotal: %ld kB", &total_kb) != 1) total_kb = 0;
            fclose(f);
        }
    }
    if (total_mb) *total_mb = total_kb >> 10;
    return total_kb && total_kb < 4L * 1024 * 1024;
}

bool vk_low_ram(void) {
    static int low = -1;
    if (low < 0) {
        const char *e = getenv("LARECOMP_LOW_RAM");
        long total_mb = 0;
        bool autolow = vk_low_ram_auto(&total_mb);
        int set = -1;
#if defined(__ANDROID__) || defined(__OHOS__)
        set = g_settings.low_ram;
#endif
        low = e ? atoi(e) != 0 : set >= 0 ? set != 0 : autolow;
        LOG("[vk] RAM saving %s (%ld MB; %s)\n", low ? "on: smaller buffers" : "off", total_mb,
            e ? "LARECOMP_LOW_RAM" : set >= 0 ? "chosen in Video" : "automatic");
    }
    return low;
}
#define CHUNK_SIZE (vk_low_ram() ? 16ull << 20 : 64ull << 20)
#define RING_KEEP (vk_low_ram() ? 2 : 4)
#if defined(__ANDROID__) || defined(__OHOS__)
static bool mali_transient_trim;
#endif
typedef struct {
    VkBuffer buf;
    VmaAllocation mem;
    uint8_t *ptr;
    uint64_t size, used, seq, frame;
#if defined(__ANDROID__) || defined(__OHOS__)
    uint32_t used_s;
#endif
} Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    c->ptr = info.pMappedData;
    c->size = size;
    if (!nchunks) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_remove(int i) {
    ds_obj_epoch++;  // persistent descriptor sets may point into this chunk
    vmaDestroyBuffer(g_vk.vma, chunks[i].buf, chunks[i].mem);
    chunks[i] = chunks[--nchunks];
    if (active == i) active = -1;
    else if (active == nchunks) active = i;
}

static void ring_retire(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    // Age by seconds even at low frame rates. A loading burst can leave the active chunk oversized and the
    // normal allocator may never visit its slow path again. The submission sequence protects even that chunk.
    static uint32_t last_check;
    if (!mali_transient_trim || !nchunks || last_check == g_exec_s) return;
    last_check = g_exec_s;
    uint64_t target = CHUNK_SIZE, done = 0, freed = 0;
    int regular = 0;
    for (int i = 0; i < nchunks; i++) regular += chunks[i].size <= target;
    bool checked = false, retired_copybacks = false;
    for (int i = nchunks - 1; i >= 0; i--) {
        Chunk *c = &chunks[i];
        bool usual_size = c->size <= target;
        if (g_exec_s - c->used_s < 10 || (usual_size && regular <= 2)) continue;
        if (!checked) { done = vk_completed_seq(); checked = true; }
        if (c->seq > done) continue;
        if (!retired_copybacks) { gcopy_retire(done); retired_copybacks = true; }
        freed += c->size;
        regular -= usual_size;
        ring_remove(i);
    }
    if (freed)
        LOG("[mali-ring] retired %llu MiB of idle transient buffers; %d chunks left\n",
            (unsigned long long)(freed >> 20), nchunks);
#endif
}

// (Batch 1) Per-submission-slot transient arenas: a recording slot reuses its own mapped buffers after the previous
// submission of that slot completed, starting again at offset 0. A stable frame therefore produces the same
// (VkBuffer, offset) each time that slot comes round, which lets the cross-submission descriptor-set cache hit.
// Large one-off transfers (> ARENA_MAX_ALLOC) and overflows stay on the old shared ring.
#define ARENA_N 8
#define ARENA_CHUNK_SIZE (8ull << 20)
#define ARENA_MAX_ALLOC (2ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; int init; } TransArena;
static TransArena tarenas[ARENA_N];
static int arena_env = -1;
static uint64_t prof_arena_allocs, prof_arena_fallback;
static uint64_t prof_ds_persist_hits, prof_ds_persist_misses, prof_ds_persist_allocs, prof_dsp_stale, prof_dsp_other;
static int ds_persist_sets, ds_persist_full, ds_pool_cur = -1;
static uint64_t arena_chunk_bytes(void) {
    static uint64_t v;
    if (!v) {
        const char *e = getenv("LARECOMP_ARENA_MB");
        uint64_t mb = e && *e ? (uint64_t)atoi(e) : 8;
        if (mb < 8 || mb > 128) mb = 8;
        v = mb << 20;
    }
    return v;
}
static uint64_t arena_max_alloc_bytes(void) {
    static uint64_t v;
    if (!v) {
        const char *e = getenv("LARECOMP_ARENA_MAX_MB");
        uint64_t mb = e && *e ? (uint64_t)atoi(e) : 2;
        uint64_t c = arena_chunk_bytes() >> 20;
        if (mb < 1 || mb > c) mb = c < 2 ? c : 2;
        v = mb << 20;
    }
    return v;
}
static int arena_n(void) {
    static int n;
    if (!n) {
        const char *e = getenv("LARECOMP_ARENA_N");
        n = e && *e ? atoi(e) : ARENA_N;
        if (n < 1 || n > ARENA_N) n = ARENA_N;
    }
    return n;
}
static int arena_enabled(void) {
    if (arena_env < 0) {
        const char *e = getenv("LARECOMP_VK_ARENA");
        arena_env = !(e && *e && atoi(e) == 0);
        if (arena_env) LOG("[vk] transient arenas: %d x %llu MiB (LARECOMP_VK_ARENA=0: old ring)\n", arena_n(),
                           (unsigned long long)(arena_chunk_bytes() >> 20));
    }
    return arena_env;
}
static int g_arena_cached_mode;  // b460: host-cached transient arena experiment
static VkSpan arena_transient(uint64_t size, uint64_t align, uint64_t pending) {
    if (size > arena_max_alloc_bytes()) return (VkSpan){0};
    int a = cur_sub % arena_n();
    TransArena *A = &tarenas[a];
    if (!A->init) {
        uint64_t csz = arena_chunk_bytes();
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = csz,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        if (getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        // b460 experiment: host-cached (write-back) transient arenas need an explicit flush at submit; the CPU
        // memcpy into them is much faster than write-combined, at the cost of one vmaFlushAllocation per submission.
        static int arena_cached = -1;
        if (arena_cached < 0) { const char *e = getenv("LARECOMP_VK_ARENA_CACHED"); arena_cached = e && *e && atoi(e) != 0; }
        if (arena_cached) ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        g_arena_cached_mode = arena_cached;
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &A->buf, &A->mem, &info));
        A->ptr = info.pMappedData;
        A->size = csz;
        A->used = 0;
        A->seq = 0;
        A->init = 1;
    }
    if (A->seq != pending) {
        if (A->seq && A->seq <= submit_seq) vk_wait_seq(A->seq);  // (also retires gcopy writebacks of that seq)
        A->used = 0;
        A->seq = pending;
    }
    uint64_t off = (A->used + align - 1) & ~(align - 1);
    if (off + size > A->size) { prof_arena_fallback++; return (VkSpan){0}; }
    A->used = off + size;
    prof_arena_allocs++;
    return (VkSpan){A->buf, off, A->ptr + off};
}

void vk_arena_flush_pending(void) {
    if (!g_arena_cached_mode || !arena_enabled()) return;
    uint64_t pending = vk_pending_seq();
    for (int i = 0; i < arena_n(); i++) {
        TransArena *A = &tarenas[i];
        if (A->init && A->seq == pending && A->used) vmaFlushAllocation(g_vk.vma, A->mem, 0, A->used);
    }
}
VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (g_vk_transient_hook) return g_vk_transient_hook(size, align, NULL, 0);
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (arena_enabled()) {
        VkSpan a = arena_transient(size, align, pending);
        if (a.buf) { stat_upload_bytes += size; return a; }
    }
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
#if defined(__ANDROID__) || defined(__OHOS__)
            if (mali_transient_trim) c->used_s = g_exec_s;
#endif
            stat_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
#if defined(__ANDROID__) || defined(__OHOS__)
    gcopy_retire(done);  // (copies back out of chunks about to be reused)
#endif
    // Legacy policy: reclaim excess chunks after 300 presents when entering the allocation slow path.
    uint64_t now = renderer_present_count();
    bool size_aware = false;
#if defined(__ANDROID__) || defined(__OHOS__)
    size_aware = mali_transient_trim;
#endif
    if (!size_aware) {
        for (int i = nchunks - 1; i >= 0 && nchunks > RING_KEEP; i--) {
            if (i == active || chunks[i].seq > done || now - chunks[i].frame < 300) continue;
            ring_remove(i);
        }
    }
    int pick = -1;
    for (int i = 0; i < nchunks; i++) {
        if (i == active || chunks[i].seq > done || chunks[i].size < size) continue;
        if (!size_aware) { pick = i; break; }
        if (pick < 0 || chunks[i].size < chunks[pick].size) pick = i;
    }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    chunks[pick].frame = now;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (mali_transient_trim) chunks[pick].used_s = g_exec_s;
#endif
    stat_upload_bytes += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
// Cached, and on Mali not coherent (types 0x7 and 0xb: none both): the GPU's data is read after vk_readback_ready.
// (0.2.3 asked for coherent memory instead - on Mali the uncached type, where the CPU's reads crawled.)
static VmaAllocation rb_mem;
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, rb_mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &rb_mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

// The readback's first size bytes as the GPU wrote them, once its submission is done (no-op on coherent memory)
void vk_readback_ready(uint64_t size) {
    if (rb_mem) vmaInvalidateAllocation(g_vk.vma, rb_mem, 0, size);
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    if (g_vk_transient_hook) return g_vk_transient_hook(size ? size : 16, align, data, 1);
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
#if defined(__ANDROID__) || defined(__OHOS__)
// This draw's gmap table (gmap_tab) in transient memory, shared with the draws of the submission that have the same
// one (the last 8 kept): the copy mode gives every draw that reaches global memory a table, and a new copy each time
// made each of their descriptor sets new too - the overworld's lit draws all have the same table, and Qualcomm's
// driver is slow at writing descriptor sets (~4 ms a frame on them)
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];
static VkSpan gmap_copy(void) {
    static struct { uint64_t seq; uint32_t tab[(GMAP_MAX + 1) * 4]; VkSpan span; } c[8];
    static int next;
    uint64_t seq = vk_pending_seq();
    for (int i = 0; i < 8; i++)
        if (c[i].seq == seq && !memcmp(c[i].tab, gmap_tab, sizeof c[i].tab)) return c[i].span;
    VkSpan sp = vk_transient_copy(gmap_tab, sizeof c[0].tab, 256);
    c[next].seq = seq;
    memcpy(c[next].tab, gmap_tab, sizeof c[next].tab);
    c[next].span = sp;
    next = (next + 1) % 8;
    return sp;
}
#endif

static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
// (Batch 4) runtime table size LARECOMP_GCOPY_SLOTS (power of two 4096..32768): the 4096-slot default thrashed
// at ~11k unique dynamic-cbuf ranges per submission.
#define GCOPY_MAX 32768
static struct { uint64_t addr, size, seq; VkSpan span; } gcopy[GCOPY_MAX];
static uint16_t gcopy_active[GCOPY_MAX];
static int gcopy_nactive;
static uint64_t gcopy_active_seq;
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static int gcopy_slots = -1;
static inline int gcopy_slot_count(void) {
    int n = gcopy_slots;
    if (n > 0) return n;
    const char *e = getenv("LARECOMP_GCOPY_SLOTS");
    n = e && *e ? atoi(e) : 4096;
    if (n < 4096 || n > GCOPY_MAX || (n & (n - 1))) n = 4096;
    gcopy_slots = n;
    if (n != 4096) LOG("[vk] guest_copy table: %d slots (LARECOMP_GCOPY_SLOTS)\n", n);
    return n;
}
static void cbwin_cache_drop(void);
static void guest_copy_flush(void) { gcopy_gen++; gcopy_nactive = 0; cbwin_cache_drop(); }
// (B2, 2026-12-24) Per-range cbuf write version. Guest cbufs are snapshotted per submission; inline
// UpdateUniformBuffer and guest_copy_invalidate() invalidate shared copies. A range's version changes only when a
// write overlaps it, which is the dependency B1's raw-input memo needs (and which old CB_FAST lacked).
#define CBUF_VER_SLOTS 1024
static struct { uint64_t addr, size, ver; } cbuf_ver[CBUF_VER_SLOTS];
static uint64_t cbuf_wr_gen = 1;
// (Batch 12, LARECOMP_CBVER_FAST=1) Page-generation cbuf versions: every inline UpdateUniformBuffer bumped the
// version by scanning all 1024 slots (PGO: cbuf_note_write is the 2nd hottest block in the binary). A 4KB-page
// generation table makes each write O(pages touched), and a range's version is a hash of the generations of the
// pages it spans. A >64KB write bumps a global overflow generation that is mixed into every version (conservative).
#define CBUF_PG_SLOTS 4096
static struct { uint64_t page, gen; } cbuf_pg[CBUF_PG_SLOTS];
static uint64_t cbuf_pg_overflow_gen;
static int cbver_fast_env = -1;
static int cbver_fast_on(void) {
    if (cbver_fast_env < 0) {
        const char *e = getenv("LARECOMP_CBVER_FAST");
        cbver_fast_env = !(e && *e && atoi(e) == 0);  // (baseline: on by default; =0 turns it off)
        if (cbver_fast_env) LOG("[vk] page-generation cbuf versions: on (LARECOMP_CBVER_FAST)\n");
    }
    return cbver_fast_env;
}
static inline uint32_t cbuf_pg_idx(uint64_t page) {
    uint64_t h = page * 0x9E3779B97F4A7C15ull;
    return (uint32_t)((h ^ (h >> 32)) & (CBUF_PG_SLOTS - 1));
}
static inline uint64_t cbuf_pg_touch(uint64_t page, uint64_t gen, int set, int insert_if_missing) {
    uint32_t i = cbuf_pg_idx(page);
    for (int k = 0; k < 4; k++) {
        uint32_t j = (i + (uint32_t)k) & (CBUF_PG_SLOTS - 1);
        if (cbuf_pg[j].gen) {
            if (cbuf_pg[j].page == page) {
                if (set) cbuf_pg[j].gen = gen;
                return cbuf_pg[j].gen;
            }
        } else if (insert_if_missing) {
            cbuf_pg[j].page = page;
            cbuf_pg[j].gen = gen;
            return gen;
        } else {
            return 0;
        }
    }
    cbuf_pg[i].page = page;
    cbuf_pg[i].gen = gen;
    return gen;
}
static void cbuf_note_write(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return;
    cbuf_wr_gen++;
    if (cbver_fast_on()) {
        uint64_t p0 = lo >> 12, p1 = (hi - 1) >> 12, np = p1 - p0 + 1;
        if (np > 16) { cbuf_pg_overflow_gen = cbuf_wr_gen; return; }
        for (uint64_t p = p0; p <= p1; p++) cbuf_pg_touch(p, cbuf_wr_gen, 1, 1);
        return;
    }
    for (int i = 0; i < CBUF_VER_SLOTS; i++) {
        if (!cbuf_ver[i].size) continue;
        uint64_t a = cbuf_ver[i].addr, z = a <= UINT64_MAX - cbuf_ver[i].size ? a + cbuf_ver[i].size : UINT64_MAX;
        if (a < hi && lo < z) cbuf_ver[i].ver = cbuf_wr_gen;
    }
}
static uint64_t cbuf_range_ver(uint64_t addr, uint64_t size) {
    if (!size) return 0;
    if (cbver_fast_on()) {
        uint64_t end = addr <= UINT64_MAX - size ? addr + size : UINT64_MAX;
        uint64_t p0 = addr >> 12, p1 = (end - 1) >> 12, np = p1 - p0 + 1;
        uint64_t v = 1469598103934665603ull ^ (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
        v ^= cbuf_pg_overflow_gen * 0x100000001B3ull;
        if (np <= 16) {
            for (uint64_t p = p0; p <= p1; p++) {
                uint64_t g = cbuf_pg_touch(p, cbuf_wr_gen, 0, 1);
                v = (v ^ g) * 1099511628211ull;
            }
        } else {
            v = (v ^ cbuf_wr_gen) * 1099511628211ull;
        }
        return v ? v : 1;
    }
    uint32_t s = (uint32_t)(((addr >> 4) ^ (addr >> 20) ^ size) & (CBUF_VER_SLOTS - 1));
    for (uint32_t k = 0; k < 8; k++) {
        uint32_t i = (s + k) & (CBUF_VER_SLOTS - 1);
        if (cbuf_ver[i].size == size && cbuf_ver[i].addr == addr) return cbuf_ver[i].ver;
        if (!cbuf_ver[i].size) {
            cbuf_ver[i].addr = addr; cbuf_ver[i].size = size; cbuf_ver[i].ver = cbuf_wr_gen;
            return cbuf_wr_gen;
        }
    }
    uint32_t i = s;  // (full: overwrite; a later write re-bumps the overwritten slot only, so worst case is a stale hit)
    cbuf_ver[i].addr = addr; cbuf_ver[i].size = size; cbuf_ver[i].ver = cbuf_wr_gen;
    return cbuf_wr_gen;
}
static void guest_copy_invalidate(uint64_t lo, uint64_t hi) {
    cbuf_note_write(lo, hi);
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40);
    if (gcopy_active_seq != seq) return;
    // A later bind re-adds an invalidated slot. Remove it now so repeated writes cannot fill the list with duplicates (PR #752).
    for (int i = gcopy_nactive - 1; i >= 0; i--) {
        uint16_t s = gcopy_active[i];
        if (gcopy[s].seq == seq && gcopy[s].addr < hi && lo < gcopy[s].addr + gcopy[s].size) {
            gcopy[s].seq = 0;
            gcopy_active[i] = gcopy_active[--gcopy_nactive];
        }
    }
}
static VkSpan guest_copy(uint64_t addr, uint64_t size) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    if (gcopy_active_seq != seq) { gcopy_active_seq = seq; gcopy_nactive = 0; }
    int ns = gcopy_slot_count();
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (uint32_t)(ns - 1);
    if (gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size) {
        if (cpu_probe_on()) cp.gcopy_hits++;
        return gcopy[slot].span;
    }
    if (cpu_probe_on()) cp.gcopy_misses++;
    if (gcopy[slot].seq != seq && gcopy_nactive < ns) gcopy_active[gcopy_nactive++] = (uint16_t)slot;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    stat_cb_copied += size;
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s;
    return s;
}
#if defined(__ANDROID__) || defined(__OHOS__)
// Private seqlock for cbwin base snapshots only (zero gcopy_gen churn on non-cbwin copy-mode devices).
static _Atomic uint64_t cbwin_retire_gen;
static _Atomic uint32_t cbwin_retire_writing;
static _Atomic bool cbwin_retire_armed;
static inline void cbwin_write_begin(void) {
    atomic_fetch_add_explicit(&cbwin_retire_writing, 1, memory_order_seq_cst);
    atomic_fetch_add_explicit(&cbwin_retire_gen, 1, memory_order_seq_cst);
    atomic_thread_fence(memory_order_seq_cst);
}
static inline void cbwin_write_end(void) {
    atomic_thread_fence(memory_order_seq_cst);
    atomic_fetch_add_explicit(&cbwin_retire_gen, 1, memory_order_seq_cst);
    atomic_fetch_sub_explicit(&cbwin_retire_writing, 1, memory_order_seq_cst);
}
static inline uint64_t cbwin_read_begin(bool *can_cache) {
    uint64_t g0 = atomic_load_explicit(&cbwin_retire_gen, memory_order_seq_cst);
    uint32_t w = atomic_load_explicit(&cbwin_retire_writing, memory_order_seq_cst);
    uint64_t g1 = atomic_load_explicit(&cbwin_retire_gen, memory_order_seq_cst);
    *can_cache = (w == 0 && g0 == g1);
    return g1;
}
static inline bool cbwin_read_end_ok(uint64_t g0, bool can_cache) {
    if (!can_cache) return false;
    atomic_thread_fence(memory_order_seq_cst);
    uint64_t g1 = atomic_load_explicit(&cbwin_retire_gen, memory_order_seq_cst);
    uint32_t w1 = atomic_load_explicit(&cbwin_retire_writing, memory_order_seq_cst);
    return w1 == 0 && g1 == g0;
}
static inline uint64_t cbwin_seq_key(uint64_t rgen) {
    return vk_pending_seq() + ((gcopy_gen + rgen) << 40);
}
#endif

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// LARECOMP_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef MwJob Job;
static Job *jobs_head, *jobs_tail;
static int jobs_active, jobs_workers;
static bool jobs_started;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

// Lock hierarchy when nesting: build_done_lock -> jobs_lock -> tjobs_lock (workers unlock queues before signaling).
static pthread_mutex_t build_done_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t build_done_cond = PTHREAD_COND_INITIALIZER;
static _Atomic bool jobs_abort;
static __thread bool g_inline_steal;

// Head-enqueue keep==true builds and wake waiters via build_done_cond (LARECOMP_URGENT_SHADERS=0: upstream FIFO).
static bool urgent_shaders_on(void) {
    static _Atomic int on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("LARECOMP_URGENT_SHADERS");
#if defined(__ANDROID__) || defined(__OHOS__)
        v = e ? atoi(e) != 0 : 1;
#else
        v = e ? atoi(e) != 0 : 0;
#endif
        atomic_store_explicit(&on, v, memory_order_relaxed);
    }
    return v != 0;
}

static void signal_build_done(_Atomic int *state, int val) {
    atomic_store_explicit(state, val, memory_order_release);
    pthread_mutex_lock(&build_done_lock);
    pthread_cond_broadcast(&build_done_cond);
    pthread_mutex_unlock(&build_done_lock);
}

static void finish_active_job(pthread_mutex_t *lock, Job **head, int *active) {
    if (mw_job_finish(lock, head, active)) {
        pthread_mutex_lock(&build_done_lock);
        pthread_cond_broadcast(&build_done_cond);
        pthread_mutex_unlock(&build_done_lock);
    }
}

#if defined(__ANDROID__) || defined(__OHOS__)
extern int vk_wd_job_slot(const char *name);
extern void vk_wd_job_begin(int s, void *fn);
extern void vk_wd_job_end(int s);
extern void vk_wd_job_note(int s, uint64_t what);
extern int vk_wd_jobs_info(int *active, int *max_age_ms);
static _Thread_local int t_wd_slot = -1;  // (this shader thread's watchdog slot)
#endif
static _Atomic uint64_t jobs_done_total;
static void *worker(void *a) {
    (void)a;
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_fp_thread("vk-compile");  // (made from a game thread: its FPCR - device.c vk_fp_host)
    int wd_slot = vk_wd_job_slot("vk-compile");  // (watchdog.c: a job over 10 s is logged)
    t_wd_slot = wd_slot;
#endif
    for (;;) {
        Job *j = mw_job_pop_active(&jobs_lock, &jobs_cond, &jobs_head, &jobs_tail, &jobs_active);
#if defined(__ANDROID__) || defined(__OHOS__)
        vk_wd_job_begin(wd_slot, (void *)j->fn);
#endif
        j->fn(j->arg);
#if defined(__ANDROID__) || defined(__OHOS__)
        vk_wd_job_end(wd_slot);
#endif
        free(j);
        atomic_fetch_add_explicit(&jobs_done_total, 1, memory_order_relaxed);
        finish_active_job(&jobs_lock, &jobs_head, &jobs_active);
    }
    return NULL;
}

static bool sync_shaders(void) {
    static _Atomic int v = -1;
    int cached = atomic_load_explicit(&v, memory_order_relaxed);
    if (cached < 0) {
        cached = getenv("LARECOMP_SYNC_SHADERS") != NULL ? 1 : 0;
        atomic_store_explicit(&v, cached, memory_order_relaxed);
    }
    return cached != 0;
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // graphics and compute share translator globals
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static int tjobs_active;
static void *translator(void *a) {
    (void)a;
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_fp_thread("vk-translate");  // (made from a game thread: its FPCR - device.c vk_fp_host)
    int wd_slot = vk_wd_job_slot("vk-translate");  // (watchdog.c: a job over 10 s is logged)
    t_wd_slot = wd_slot;
#endif
    for (;;) {
        Job *j = mw_job_pop_active(&tjobs_lock, &tjobs_cond, &tjobs_head, &tjobs_tail, &tjobs_active);
#if defined(__ANDROID__) || defined(__OHOS__)
        vk_wd_job_begin(wd_slot, (void *)j->fn);
#endif
        j->fn(j->arg);
#if defined(__ANDROID__) || defined(__OHOS__)
        vk_wd_job_end(wd_slot);
#endif
        free(j);
        finish_active_job(&tjobs_lock, &tjobs_head, &tjobs_active);
    }
    return NULL;
}

#if defined(__ANDROID__) || defined(__OHOS__)
// The warm lane: one thread at nice 10 for what the frame does not wait on - pipelines made ahead (pipeline_prewarm.inc), the
// compute programs warmed at start (compute_warm_*), the learned list's file. The workers above are at the game's own priority,
// four of them on a big phone: a pipeline made while playing took cores from the game. A draw that needs a lane job's pipeline
// steals it (wait_built_job) as it does for the workers' queue, so nothing waits for a nice-10 thread to be scheduled.
// LARECOMP_WARM_LANE=0: no lane (the callers fall back to the workers or do without).
static Job *wjobs_head, *wjobs_tail;
static pthread_mutex_t wjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wjobs_cond = PTHREAD_COND_INITIALIZER;
static int wjobs_active;
static void *warm_lane(void *a) {
    (void)a;
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_fp_thread("vk-warm");  // (made from a game thread: its FPCR - device.c vk_fp_host)
    int wd_slot = vk_wd_job_slot("vk-warm");  // (watchdog.c: a job over 10 s is logged)
    t_wd_slot = wd_slot;
#endif
    pthread_setname_np(pthread_self(), "vk-warm");
    setpriority(PRIO_PROCESS, (id_t)gettid(), 10);
    for (;;) {
        Job *j = mw_job_pop_active(&wjobs_lock, &wjobs_cond, &wjobs_head, &wjobs_tail, &wjobs_active);
#if defined(__ANDROID__) || defined(__OHOS__)
        vk_wd_job_begin(wd_slot, (void *)j->fn);
#endif
        j->fn(j->arg);
#if defined(__ANDROID__) || defined(__OHOS__)
        vk_wd_job_end(wd_slot);
#endif
        free(j);
        finish_active_job(&wjobs_lock, &wjobs_head, &wjobs_active);
    }
    return NULL;
}
static pthread_once_t warm_lane_once = PTHREAD_ONCE_INIT;
static bool warm_lane_started;
static void warm_lane_start(void) {
    const char *e = getenv("LARECOMP_WARM_LANE");
    if (e && *e && atoi(e) == 0) return;
    pthread_t t;
    if (pthread_create(&t, NULL, warm_lane, NULL) == 0) {
        pthread_detach(t);
        warm_lane_started = true;
    }
}
// False when there is no lane (off, no thread, or LARECOMP_SYNC_SHADERS): the caller does not make it.
static bool warm_lane_enqueue(void (*fn)(void *), void *arg) {
    if (sync_shaders() || g_inline_steal || atomic_load_explicit(&jobs_abort, memory_order_acquire)) return false;
    pthread_once(&warm_lane_once, warm_lane_start);
    if (!warm_lane_started) return false;
    return mw_job_push(&wjobs_lock, &wjobs_cond, &wjobs_head, &wjobs_tail, fn, arg, false);
}
// What the phone has available (MemAvailable, MB; read at most once a second), for the things made ahead: they wait while it is
// under LARECOMP_WARM_MEM_MB (1280) - an 8 GB phone playing is often not far above that, and a killed game learns nothing.
static uint32_t warm_mem_avail_mb(void) {
    static _Atomic uint64_t at_ns;
    static _Atomic uint32_t mb = UINT32_MAX;
    uint64_t now = plat_now_ns(), last = atomic_load_explicit(&at_ns, memory_order_relaxed);
    if (last && now - last < 1000000000ull) return atomic_load_explicit(&mb, memory_order_relaxed);
    atomic_store_explicit(&at_ns, now, memory_order_relaxed);
    uint32_t v = UINT32_MAX;
    FILE *f = fopen("/proc/meminfo", "re");
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "MemAvailable:", 13)) { v = (uint32_t)(atoll(line + 13) / 1024); break; }
        fclose(f);
    }
    atomic_store_explicit(&mb, v, memory_order_relaxed);
    return v;
}
static uint32_t warm_mem_floor_mb(void) {
    static uint32_t floor_mb = UINT32_MAX;
    if (floor_mb == UINT32_MAX) {
        const char *e = getenv("LARECOMP_WARM_MEM_MB");
        floor_mb = e && *e ? (uint32_t)strtoul(e, NULL, 10) : 1280u;
    }
    return floor_mb;
}
static bool warm_lane_busy(void) {
    pthread_mutex_lock(&wjobs_lock);
    bool busy = wjobs_head || wjobs_active;
    pthread_mutex_unlock(&wjobs_lock);
    return busy;
}
#endif

static bool jobs_all_idle(void) {
    pthread_mutex_lock(&jobs_lock);
    pthread_mutex_lock(&tjobs_lock);
    bool idle = !jobs_head && jobs_active == 0 && !tjobs_head && tjobs_active == 0;
    pthread_mutex_unlock(&tjobs_lock);
    pthread_mutex_unlock(&jobs_lock);
#if defined(__ANDROID__) || defined(__OHOS__)
    if (idle) idle = !warm_lane_busy();
#endif
    return idle;
}

// OHOS Maleoon: vkGetPipelineCacheData must not run while the driver is building pipelines - a snapshot taken then
// came back without the ones being built (the file shrank and the next start compiled all the heavy ones again).
// Every driver pipeline creation goes through these wrappers; device.c's autosave checks vk_pcache_quiescent().
static _Atomic int pcache_creating;
static _Atomic uint64_t pcache_last_create_ms;
static VkResult pcache_create_graphics(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                       const VkAllocationCallbacks *a, VkPipeline *p) {
    atomic_fetch_add_explicit(&pcache_creating, 1, memory_order_acq_rel);
    VkResult r = vkCreateGraphicsPipelines(dev, cache, n, ci, a, p);
    atomic_fetch_sub_explicit(&pcache_creating, 1, memory_order_acq_rel);
    atomic_store_explicit(&pcache_last_create_ms, SDL_GetTicks(), memory_order_relaxed);
    return r;
}
static VkResult pcache_create_compute(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                      const VkAllocationCallbacks *a, VkPipeline *p) {
    atomic_fetch_add_explicit(&pcache_creating, 1, memory_order_acq_rel);
    VkResult r = vkCreateComputePipelines(dev, cache, n, ci, a, p);
    atomic_fetch_sub_explicit(&pcache_creating, 1, memory_order_acq_rel);
    atomic_store_explicit(&pcache_last_create_ms, SDL_GetTicks(), memory_order_relaxed);
    return r;
}
bool vk_pcache_quiescent(void) {
    if (atomic_load_explicit(&pcache_creating, memory_order_acquire) != 0) return false;
    uint64_t last = atomic_load_explicit(&pcache_last_create_ms, memory_order_relaxed);
    return last == 0 || SDL_GetTicks() - last > 3000;
}

static _Atomic uint64_t stat_meta_hits, stat_meta_misses;
#if defined(__ANDROID__) || defined(__OHOS__)
static VkWarmInlineBudget warm_budget = {.frame = ~0ull};
static uint64_t warm_budget_fps_frame = ~0ull;
static bool warm_budget_env_checked, warm_budget_env_override;
static uint64_t warm_budget_env_ns;
static _Atomic uint64_t stat_warm_prog_hits, stat_warm_pipe_hits, stat_warm_pipe_misses;
static inline void warm_inline_budget_refresh(uint64_t frame) {
    if (!warm_budget_env_checked) {
        warm_budget_env_checked = true;
        warm_budget_env_override = vk_warm_inline_parse_env_ns(getenv("LARECOMP_INLINE_WARM_US"), &warm_budget_env_ns);
    }
    if (!g_vk.pipe_cache_ctrl) {
        warm_budget.limit_ns = 0;
        return;
    }
    if (warm_budget_env_override) {
        warm_budget.limit_ns = warm_budget_env_ns;
    } else if (frame != warm_budget_fps_frame || !warm_budget.limit_ns) {
        extern bool framepace_on(void);
        extern int framepace_target(void);
        warm_budget_fps_frame = frame;
        int target_fps = framepace_on() ? framepace_target() : 30;
        warm_budget.limit_ns = (uint64_t)vk_warm_inline_default_us(target_fps) * 1000ull;
    }
}
#endif

static void jobs_drain(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, 0);  // (freeze watchdog)
#endif
    atomic_store_explicit(&jobs_abort, true, memory_order_release);
    pthread_mutex_lock(&build_done_lock);
    while (!jobs_all_idle()) pthread_cond_wait(&build_done_cond, &build_done_lock);
    pthread_mutex_unlock(&build_done_lock);
    atomic_store_explicit(&jobs_abort, false, memory_order_release);
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_wd_leave(wm);
#endif
}

static void enqueue_job_ex(pthread_mutex_t *lock, pthread_cond_t *cond, Job **head, Job **tail,
                           void (*fn)(void *), void *arg, bool urgent) {
    if (!mw_job_push(lock, cond, head, tail, fn, arg, urgent)) {
        fn(arg);
        return;
    }
    if (urgent) {
        pthread_mutex_lock(&build_done_lock);
        pthread_cond_broadcast(&build_done_cond);
        pthread_mutex_unlock(&build_done_lock);
    }
}

static Job *steal_job(pthread_mutex_t *lock, Job **head, Job **tail, const void *arg) {
    return mw_job_steal(lock, head, tail, arg);
}

static pthread_once_t translator_once = PTHREAD_ONCE_INIT;
static bool translator_started;
static void start_translator(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, translator, NULL) == 0) {
        pthread_detach(t);
        translator_started = true;
    }
}

static pthread_once_t workers_once = PTHREAD_ONCE_INIT;
static bool workers_ok;
static void start_workers(void) {
    // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
    int cores = SDL_GetNumLogicalCPUCores();
    int n = cores - 4;
#if defined(__ANDROID__) || defined(__OHOS__)
    n = cores / 2;
    if (n > 4) n = 4;  // leave CPU capacity for the game and Vulkan translation
#endif
    const char *workers = getenv("LARECOMP_SHADER_WORKERS");
    if (workers) n = atoi(workers);
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, worker, NULL) == 0) {
            pthread_detach(t);
            pthread_mutex_lock(&jobs_lock);
            jobs_workers++;
            pthread_mutex_unlock(&jobs_lock);
        }
    }
    pthread_mutex_lock(&jobs_lock);
    jobs_started = true;
    workers_ok = jobs_workers > 0;
    pthread_mutex_unlock(&jobs_lock);
}

static void run_translate_ex(void (*fn)(void *), void *arg, bool urgent) {
    if (sync_shaders() || g_inline_steal) { fn(arg); return; }
    pthread_once(&translator_once, start_translator);
    if (!translator_started) { fn(arg); return; }
    enqueue_job_ex(&tjobs_lock, &tjobs_cond, &tjobs_head, &tjobs_tail, fn, arg, urgent);
}

static void run_job_ex(void (*fn)(void *), void *arg, bool urgent) {
    if (sync_shaders() || g_inline_steal) { fn(arg); return; }
    pthread_once(&workers_once, start_workers);
    if (!workers_ok) { fn(arg); return; }
    enqueue_job_ex(&jobs_lock, &jobs_cond, &jobs_head, &jobs_tail, fn, arg, urgent);
}

static bool enqueue_job(void (*fn)(void *), void *arg, bool idle_only) {
    if (sync_shaders() || g_inline_steal) {
        if (idle_only) return false;
        fn(arg);
        return true;
    }
    if (!idle_only) {
        run_job_ex(fn, arg, false);
        return true;
    }
    pthread_once(&workers_once, start_workers);
    Job *j = malloc(sizeof *j);
    if (!j) return false;
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (jobs_head || jobs_active >= jobs_workers || atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        pthread_mutex_unlock(&jobs_lock);
        free(j);
        return false;
    }
    if (jobs_tail) jobs_tail->next = j; else jobs_head = j;
    jobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
    return true;
}

static void run_job(void (*fn)(void *), void *arg) { run_job_ex(fn, arg, false); }

// Render-thread-only helper so LARECOMP_SYNC_SHADERS synchronous execution also sets WD_R_BUILD_WAIT.
static void render_dispatch_program(void (*fn)(void *), void *arg, bool urgent, bool to_translator, uint64_t wd_arg) {
#if defined(__ANDROID__) || defined(__OHOS__)
    if (sync_shaders() && !g_inline_steal) {
        WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, wd_arg);
        if (to_translator) run_translate_ex(fn, arg, urgent);
        else run_job_ex(fn, arg, urgent);
        vk_wd_leave(wm);
        return;
    }
#else
    (void)wd_arg;
#endif
    if (to_translator) run_translate_ex(fn, arg, urgent);
    else run_job_ex(fn, arg, urgent);
}

// A skipped draw is lost for good when its target is built once and kept: BOTW's terrain height array (1024x1024x8,
// each layer drawn once from the one before - the first draw of that shader skipped left layer 3 and all after it
// empty: no ground on the plateau). Draws into arrays, cubemaps, 3D textures and mipmapped targets wait for their
// shader and pipeline instead (LARECOMP_WAIT_PERSISTENT=0: skip them like the rest).
static uint64_t stat_build_wait_ns;
static _Atomic uint64_t boot_build_wait_ns, stat_build_wait_max_ns, stat_build_waits, stat_stolen_jobs;

static void account_build_wait(uint64_t dt) {
    stat_build_wait_ns += dt;
    bench_add(BP_BUILD_WAIT_NS, dt);
    atomic_fetch_add_explicit(&boot_build_wait_ns, dt, memory_order_relaxed);
    atomic_fetch_add_explicit(&stat_build_waits, 1, memory_order_relaxed);
    uint64_t cur = atomic_load_explicit(&stat_build_wait_max_ns, memory_order_relaxed);
    while (dt > cur && !atomic_compare_exchange_weak_explicit(&stat_build_wait_max_ns, &cur, dt,
                                                             memory_order_relaxed, memory_order_relaxed)) {}
}

void vk_shader_build_report(const char *where) {
    uint64_t wns = atomic_exchange_explicit(&boot_build_wait_ns, 0, memory_order_relaxed);
    uint64_t wmax = atomic_exchange_explicit(&stat_build_wait_max_ns, 0, memory_order_relaxed);
    uint64_t waits = atomic_exchange_explicit(&stat_build_waits, 0, memory_order_relaxed);
    uint64_t stolen = atomic_exchange_explicit(&stat_stolen_jobs, 0, memory_order_relaxed);
    LOG("[vk] shader-build (%s): wait %.2f ms (max %.2f ms, %llu waits, %llu stolen), live %d progs / %d gpipes\n",
        where ? where : "?", wns / 1e6, wmax / 1e6, (unsigned long long)waits, (unsigned long long)stolen,
        atomic_load(&live_programs), atomic_load(&live_gpipes));
    uint64_t hits = atomic_exchange_explicit(&stat_meta_hits, 0, memory_order_relaxed);
    uint64_t misses = atomic_exchange_explicit(&stat_meta_misses, 0, memory_order_relaxed);
    if (hits || misses)
        LOG("[vk] shader-meta (%s): %llu hits / %llu misses\n", where ? where : "?",
            (unsigned long long)hits, (unsigned long long)misses);
#if defined(__ANDROID__) || defined(__OHOS__)
    warm_report(where);
    uint64_t wprog = atomic_exchange_explicit(&stat_warm_prog_hits, 0, memory_order_relaxed);
    uint64_t wpipe_h = atomic_exchange_explicit(&stat_warm_pipe_hits, 0, memory_order_relaxed);
    uint64_t wpipe_m = atomic_exchange_explicit(&stat_warm_pipe_misses, 0, memory_order_relaxed);
    if (wprog || wpipe_h || wpipe_m)
        LOG("[vk] warm-cache fastpath (%s): prog %llu hits, pipe %llu hits / %llu misses\n",
            where ? where : "?", (unsigned long long)wprog, (unsigned long long)wpipe_h, (unsigned long long)wpipe_m);
#endif
}

static void wait_built_job(_Atomic int *state, _Atomic int *urgent_flag, void *steal_arg, uint64_t wd_arg) {
    if (atomic_load_explicit(state, memory_order_acquire)) return;
    // Safety ceiling so a hung driver compiler (e.g. Mali-G925) skips that draw instead of freezing forever.
    // LARECOMP_BUILD_WAIT_MAX_MS=<ms> (default 10000; 0: wait without a limit).
    static int64_t max_ns = -1;
    if (max_ns < 0) {
        const char *e = getenv("LARECOMP_BUILD_WAIT_MAX_MS");
        long ms = e ? atol(e) : 10000;
        max_ns = ms > 0 ? (int64_t)ms * 1000000ll : 0;
    }
    static _Atomic int *stuck[16];
    static int nstuck;
    if (max_ns > 0) {
        for (int i = 0; i < nstuck; i++)
            if (stuck[i] == state) return;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, wd_arg);  // (freeze watchdog; covers stolen inline builds too)
#else
    (void)wd_arg;
#endif
    uint64_t t0 = plat_now_ns();
    bool urg = urgent_shaders_on();
    if (urg && urgent_flag) atomic_store_explicit(urgent_flag, 1, memory_order_relaxed);
    while (!atomic_load_explicit(state, memory_order_acquire)) {
        if (urg && steal_arg) {
            Job *j = steal_job(&jobs_lock, &jobs_head, &jobs_tail, steal_arg);
            if (!j && urgent_flag) j = steal_job(&tjobs_lock, &tjobs_head, &tjobs_tail, steal_arg);
#if defined(__ANDROID__) || defined(__OHOS__)
            if (!j) j = steal_job(&wjobs_lock, &wjobs_head, &wjobs_tail, steal_arg);  // (the warm lane's: nice 10)
#endif
            if (j) {
                atomic_fetch_add_explicit(&stat_stolen_jobs, 1, memory_order_relaxed);
                bool prev_steal = g_inline_steal;
                g_inline_steal = true;
                j->fn(j->arg);
                g_inline_steal = prev_steal;
                free(j);
                continue;
            }
        }
        if (max_ns > 0 && (int64_t)(plat_now_ns() - t0) >= max_ns) {
            LOG("[vk] shader/pipeline build %llx still running after %lld ms: skipping draw instead of hanging\n",
                (unsigned long long)wd_arg, (long long)((plat_now_ns() - t0) / 1000000ll));
            stuck[nstuck < 16 ? nstuck++ : 15] = state;
            break;
        }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 1000000;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
        pthread_mutex_lock(&build_done_lock);
        if (!atomic_load_explicit(state, memory_order_acquire))
            pthread_cond_timedwait(&build_done_cond, &build_done_lock, &until);
        pthread_mutex_unlock(&build_done_lock);
    }
    account_build_wait(plat_now_ns() - t0);
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_wd_leave(wm);
#endif
}
static bool rt_is_persistent(NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WAIT_PERSISTENT") || atoi(getenv("LARECOMP_WAIT_PERSISTENT"));
    return on && t && (t->levels > 1 || (t->target != 1 && t->target != 5 && t->target != 7));  // (not 2D / 2D MS / rect)
}
// So is a target drawn into now and then - not in the frame before: the pause menu's background, the world captured
// and blurred once as the menu opens (1280x720 -> 640x360 blur -> colour LUT -> 320x180), its shaders used for the
// first time in that very frame. Skipped, their draws left it black for as long as the menu stayed open. A target drawn
// into every frame redoes a skipped draw the next frame and keeps skipping (no hitch while shaders build). Only passes
// without a depth target wait so (draw_): the 3D scene's (G-buffer, with depth) are new on the world's first frame after
// a loading screen too, and all of their draws waiting there added ~0.4 s of shaders the first time - the menu's chain,
// the LUT and post-processing have no depth. LARECOMP_WAIT_ONE_OFF=0: skip there too (as before).
static bool rt_one_off(NvnTexture *t, uint64_t frame) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WAIT_ONE_OFF") || atoi(getenv("LARECOMP_WAIT_ONE_OFF"));
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (!on || !t) return false;
    if (!b) return true;  // (never drawn into yet)
    if (b->rt_frame != frame + 1) {  // its first draw this frame: was it drawn into the frame before?
        b->rt_oneoff = b->rt_frame != frame;
        b->rt_frame = frame + 1;
    }
    return b->rt_oneoff;
}
// And every draw without a depth target, drawn into each frame or not: post-processing, the final composite and the HUD
// are a few full-screen passes, and one skipped there while its shader built showed the whole frame black - TOTK's
// flashes on new ground (2026-10-25; the first use of each such shader waits once, then the caches have it).
// LARECOMP_WAIT_NO_DEPTH=0: only the one-off ones, as before.
static bool wait_no_depth(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_WAIT_NO_DEPTH") || atoi(getenv("LARECOMP_WAIT_NO_DEPTH"));
    return on;
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    bool depth_clamp;  // nvnCommandBufferSetDepthClamp: shadow casters in front of the near plane still cast (pancaking)
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        int ca = 0, cq = 0, cage = 0;
        vk_bg_compile_info(&ca, &cq, &cage);
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, %d compiled since stats, compile jobs running %d queued %d (longest %.1f s)\n",
            (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles), ca, cq, cage / 1000.0);
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

// (hle/benchmark.c) draws skipped and pipelines compiled so far: renderer_stats zeroes its own every few seconds, on
// the thread that asks for these
static uint64_t skipped_before, compiles_before;
uint64_t vk_skipped_total(void) { return skipped_before + stat_skipped; }
uint64_t vk_skipped_building_total(void) { return stat_skipped_building; }
uint64_t vk_compiles_total(void) { return compiles_before + (uint64_t)atomic_load(&stat_compiles); }

const char *renderer_stats(void) {
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (mali_tile_stats) {
        LOG("[mali-tiles] frame=%llu mrt_passes=%u mrt_color_loads=%u timed_splits=%u mrt_splits=%u deferred_checks=%u\n",
            (unsigned long long)vk_frame_counter(),
            atomic_exchange_explicit(&mali_tiles.mrt_passes, 0, memory_order_relaxed),
            atomic_exchange_explicit(&mali_tiles.mrt_color_loads, 0, memory_order_relaxed),
            atomic_exchange_explicit(&mali_tiles.timed_splits, 0, memory_order_relaxed),
            atomic_exchange_explicit(&mali_tiles.mrt_splits, 0, memory_order_relaxed),
            atomic_exchange_explicit(&mali_tiles.deferrals, 0, memory_order_relaxed));
    }
#endif
    int compiles = atomic_exchange(&stat_compiles, 0);
    compiles_before += (uint64_t)compiles;
    skipped_before += stat_skipped;
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches (%llu chained), %llu flushes, wait %.0fms, compile %d (waited %.0fms), fbcopy %llu (read %llu, breaks %llu), upload %.1fMB, binds %llu pipe %llu sets",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_dchained, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             compiles, (double)stat_build_wait_ns / 1e6, (unsigned long long)stat_feedback_copies, (unsigned long long)stat_feedback_reads, (unsigned long long)stat_inplace_breaks, (double)stat_upload_bytes / 1048576.0,
             (unsigned long long)stat_pipe_binds, (unsigned long long)stat_set_binds);
    stat_feedback_copies = stat_feedback_reads = stat_inplace_breaks = stat_upload_bytes = stat_build_wait_ns = stat_pipe_binds = stat_set_binds = 0;
    if (getenv("LARECOMP_LOG_CBUF_BYTES")) {
        LOG("[cbuf] fixed %llu x %.1f KB, dynamic %llu x %.1f KB; copied %.1f MB; in place, patched %llu\n",
            (unsigned long long)stat_cb_n[0], stat_cb_n[0] ? stat_cb_bytes[0] / 1024.0 / stat_cb_n[0] : 0,
            (unsigned long long)stat_cb_n[1], stat_cb_n[1] ? stat_cb_bytes[1] / 1024.0 / stat_cb_n[1] : 0,
            stat_cb_copied / 1048576.0, (unsigned long long)stat_cbwin);
        stat_cb_bytes[0] = stat_cb_bytes[1] = stat_cb_n[0] = stat_cb_n[1] = stat_cb_copied = stat_cbwin = 0;
    }
    {   // (GPU memory in use, every heap, and the game's textures with an image)
        VmaBudget bud[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(g_vk.vma, bud);
        const VkPhysicalDeviceMemoryProperties *mp;
        vmaGetMemoryProperties(g_vk.vma, &mp);
        uint64_t used = 0;
        for (uint32_t i = 0; i < mp->memoryHeapCount; i++) used += bud[i].usage;
        extern int vk_texture_count(void);
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, ", gpu mem %.0fMB, %d textures", (double)used / 1048576.0, vk_texture_count());
        if (vk_low_ram()) {  // (their guest bytes: in RAM or swap next to the images, unless discarded - textures.c)
            extern uint64_t vk_texture_guest_bytes(uint64_t *discarded);
            uint64_t disc = 0, g = vk_texture_guest_bytes(&disc);
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " (guest %.0fMB, discarded %.0fMB)", g / 1048576.0, disc / 1048576.0);
            static int calls;
            if (calls++ % 10 == 5) {  // (what the GPU memory holds, every ~20 s)
                extern int vk_live_counts(char *out, int cap);
                char vk[768] = "";
                vk_live_counts(vk, sizeof vk);
                LOG("[vk] low RAM: %s\n", vk);
            }
        }
    }
    {
        int ca = 0, cq = 0, cage = 0;
        vk_bg_compile_info(&ca, &cq, &cage);
        size_t cn = strlen(stats_text);
        snprintf(stats_text + cn, sizeof stats_text - cn, ", compile jobs running %d queued %d (longest %.1f s)", ca, cq, cage / 1000.0);
    }
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    {
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n,
                 " | b1 arena[a %llu f %llu] dsp[h %llu m %llu stale %llu other %llu a %llu sets %d%s pool %d vgen %u epoch %u]",
                 (unsigned long long)prof_arena_allocs, (unsigned long long)prof_arena_fallback,
                 (unsigned long long)prof_ds_persist_hits, (unsigned long long)prof_ds_persist_misses,
                 (unsigned long long)prof_dsp_stale, (unsigned long long)prof_dsp_other,
                 (unsigned long long)prof_ds_persist_allocs, ds_persist_sets, ds_persist_full ? " full" : "",
                 ds_pool_cur, (unsigned)vk_view_gen, (unsigned)ds_obj_epoch);
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | sets: driver %.0f cbuf %.0f ms, cache %llu hits %llu misses",
                 prof_dsw / 1e6, prof_cbuf / 1e6, (unsigned long long)prof_set_hits, (unsigned long long)prof_set_miss);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n,
                 " | cpu2: pre[prog %.1f fsh %.1f early %.1f rt %.1f fb %.1f pass %.1f tail %.1f]"
                 " sets[loop %.1f v %.1f f %.1f bind %.1f alloc %.1f upd %.1f]"
                 " tex[pre %.1f refix %.1f] vtx[idx %.1f copy %.1f] cache v %llu/%llu/%llu f %llu/%llu/%llu",
                 prof_pre_prog / 1e6, prof_pre_fshash / 1e6, prof_pre_early / 1e6, prof_pre_rt / 1e6,
                 prof_pre_fb / 1e6, prof_pre_pass / 1e6, prof_pre_tail / 1e6,
                 prof_set_loop / 1e6, prof_set_v / 1e6, prof_set_f / 1e6, prof_set_bind / 1e6,
                 prof_set_alloc / 1e6, prof_set_upd / 1e6, prof_tex_pre / 1e6, prof_tex_refix / 1e6,
                 prof_idx / 1e6, prof_vcopy / 1e6,
                 (unsigned long long)prof_set_calls[0], (unsigned long long)prof_set_hits_st[0], (unsigned long long)prof_set_miss_st[0],
                 (unsigned long long)prof_set_calls[1], (unsigned long long)prof_set_hits_st[1], (unsigned long long)prof_set_miss_st[1]);
        {
            extern uint64_t vk_rp_prof[8];
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,
                     " | cpu3: pass[end %.1f(eend %.1f efg %.1f) chunk %.1f bc %.1f cmd %.1f bar %.1f att %.1f begin %.1f post %.1f]"
                     " sub[pre %.1f qsub %.1f post %.1f(collect %.1f ring %.1f evict %.1f)]"
                     " rp[rp %.1f fb %.1f begin %.1f end %.1f n %llu newfb %llu live %llu used %llu] setbatch[calls %llu sets %llu]",
                     prof3_end / 1e6, prof3_eend / 1e6, prof3_efg / 1e6, prof3_chunk / 1e6, prof3_bc / 1e6, prof3_cmd / 1e6,
                     prof3_bar / 1e6, prof3_att / 1e6, prof3_begin / 1e6, prof3_post / 1e6,
                     prof3_subpre / 1e6, prof3_qsub / 1e6, prof3_subpost / 1e6, prof3_collect / 1e6, prof3_ringret / 1e6,
                     prof3_evict / 1e6, vk_rp_prof[0] / 1e6, vk_rp_prof[1] / 1e6, vk_rp_prof[2] / 1e6, vk_rp_prof[3] / 1e6,
                     (unsigned long long)vk_rp_prof[4], (unsigned long long)vk_rp_prof[5], (unsigned long long)vk_rp_prof[6],
                     (unsigned long long)vk_rp_prof[7], (unsigned long long)prof3_batch_calls, (unsigned long long)prof3_batch_sets);
            {
                uint64_t bc = atomic_exchange_explicit(&prof_bar_all_calls, 0, memory_order_relaxed);
                uint64_t bn = atomic_exchange_explicit(&prof_bar_all_ns, 0, memory_order_relaxed);
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n,
                         " | barrier[all %llu %.1fms pass %llu skip %llu mode %s]"
                         " setalloc[mode %d calls %llu sets %llu used %llu]"
                         " arena[a %llu f %llu] dsp[h %llu m %llu a %llu sets %d%s]",
                         (unsigned long long)bc, bn / 1e6, (unsigned long long)prof_pass_bar_emitted,
                         (unsigned long long)prof_pass_bar_skipped, pass_barrier_mode_get() ? "scoped" : "full",
                         set_batch_mode_get(), (unsigned long long)prof_alloc_calls, (unsigned long long)prof_alloc_sets,
                         (unsigned long long)prof3_batch_used, (unsigned long long)prof_arena_allocs,
                         (unsigned long long)prof_arena_fallback, (unsigned long long)prof_ds_persist_hits,
                         (unsigned long long)prof_ds_persist_misses, (unsigned long long)prof_ds_persist_allocs,
                         ds_persist_sets, ds_persist_full ? " full" : "");
                prof_pass_bar_emitted = prof_pass_bar_skipped = 0;
                prof_alloc_calls = prof_alloc_sets = prof3_batch_used = 0;
                prof_arena_allocs = prof_arena_fallback = 0;
                prof_ds_persist_hits = prof_ds_persist_misses = prof_ds_persist_allocs = 0;
            }
            prof3_end = prof3_bar = prof3_att = prof3_begin = prof3_post = prof3_eend = prof3_efg = 0;
            prof3_chunk = prof3_bc = prof3_cmd = 0;
            prof3_subpre = prof3_qsub = prof3_subpost = prof3_collect = prof3_ringret = prof3_evict = 0;
            for (int i = 0; i < 6; i++) vk_rp_prof[i] = 0;
            prof3_batch_calls = prof3_batch_sets = 0;
        }
        prof_dsw = prof_cbuf = prof_set_hits = prof_set_miss = 0;
        prof_pre_prog = prof_pre_fshash = prof_pre_early = prof_pre_rt = prof_pre_fb = prof_pre_pass = prof_pre_tail = 0;
        prof_set_loop = prof_set_v = prof_set_f = prof_set_bind = prof_set_alloc = prof_set_upd = 0;
        prof_tex_pre = prof_tex_refix = prof_idx = prof_vcopy = 0;
        memset(prof_set_calls, 0, sizeof prof_set_calls);
        memset(prof_set_hits_st, 0, sizeof prof_set_hits_st);
        memset(prof_set_miss_st, 0, sizeof prof_set_miss_st);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | restarts: in-place %u feedback %u unbound %u targets %u",
                 prof_dirty[0], prof_dirty[1], prof_dirty[2], prof_dirty[3]);
        {
            extern uint64_t g_tex_drain_ns, g_tex_drains;  // (objects.c register_texture, LARECOMP_SLOT_DRAIN=1)
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | slot drains %llu (%.0f ms)",
                     (unsigned long long)__atomic_exchange_n(&g_tex_drains, 0, __ATOMIC_RELAXED),
                     __atomic_exchange_n(&g_tex_drain_ns, 0, __ATOMIC_RELAXED) / 1e6);
        }
        memset(prof_dirty, 0, sizeof prof_dirty);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_slow ? "30" : "60", (unsigned long long)stat_pace_over);
        stat_counters_gpu = stat_pace_over = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu", (unsigned long long)prof_tex_watch_skips);
            prof_tex_watch_skips = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    if (cpu_probe_on()) {
        static uint64_t last_cp_frame;
        uint64_t fr = renderer_present_count();
        uint64_t df = fr > last_cp_frame ? fr - last_cp_frame : 1;
        last_cp_frame = fr;
        static uint64_t jd_logged;
        uint64_t jd_now = atomic_load_explicit(&jobs_done_total, memory_order_relaxed);
        uint64_t jd_delta = jd_now - jd_logged;
        jd_logged = jd_now;
        LOG("[cpup] frames=%llu passes=%llu draws=%llu | set[v calls=%llu hit=%llu miss=%llu rawHit=%llu rawMiss=%llu verBad=%llu loop=%.2fms bindMs=%.2f/%.2f/%.2f] "
            "[f calls=%llu hit=%llu miss=%llu rawHit=%llu rawMiss=%llu loop=%.2fms bindMs=%.2f/%.2f/%.2f] "
            "tex[pre=%.2fms inline=%llu calls=%llu tcHit=%llu tcMiss=%llu memoHit=%llu memoMiss=%llu] "
            "cbuf[calls=%llu/%llu/%llu ms=%.2f/%.2f/%.2f bytes=%lluMB k0hit=%llu k1hit=%llu k1miss=%llu cbwin=%llu ok=%llu fail=%llu patchSame=%llu patchChg=%llu guestCopy=%llu guestBytes=%.1fMB] "
            "cbpatch[cacheHit=%llu lookup=%llu lookupHit=%llu commit=%llu] inlineUpd=%llu(%.1fMB) "
            "pass[vkcmd=%llu subWait=%llu %.1fms submit=%llu/present=%llu qsub=%.1fms] "
            "gcopy[hit=%llu miss=%llu slots=%d] cbufMemo[h=%llu m=%llu] cbwinFail[%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu] "
            "subsplit[work=%llu %.2fms pres=%llu %.2fms] jobs=%llu\n",
            (unsigned long long)df, (unsigned long long)stat_passes, (unsigned long long)(stat_draws + stat_skipped),
            (unsigned long long)cp.set_calls[0], (unsigned long long)cp.set_hits[0], (unsigned long long)cp.set_miss[0],
            (unsigned long long)cp.raw_memo_hits[0], (unsigned long long)cp.raw_memo_misses[0], (unsigned long long)cp.raw_verify_bad,
            cp.set_loop_ns[0] / 1e6, cp.set_kind_ns[0][0] / 1e6, cp.set_kind_ns[0][1] / 1e6, cp.set_kind_ns[0][2] / 1e6,
            (unsigned long long)cp.set_calls[1], (unsigned long long)cp.set_hits[1], (unsigned long long)cp.set_miss[1],
            (unsigned long long)cp.raw_memo_hits[1], (unsigned long long)cp.raw_memo_misses[1],
            cp.set_loop_ns[1] / 1e6, cp.set_kind_ns[1][0] / 1e6, cp.set_kind_ns[1][1] / 1e6, cp.set_kind_ns[1][2] / 1e6,
            cp.tex_pre_ns / 1e6, (unsigned long long)cp.tex_pre_calls, (unsigned long long)cp.tex_calls,
            (unsigned long long)cp.tex_tc_hits, (unsigned long long)cp.tex_tc_miss, (unsigned long long)cp.tex_memo_hits,
            (unsigned long long)cp.tex_memo_miss,
            (unsigned long long)cp.cbuf_calls[0], (unsigned long long)cp.cbuf_calls[1], (unsigned long long)cp.cbuf_calls[2],
            cp.cbuf_ns[0] / 1e6, cp.cbuf_ns[1] / 1e6, cp.cbuf_ns[2] / 1e6,
            (unsigned long long)((cp.cbuf_bytes[0] + cp.cbuf_bytes[1] + cp.cbuf_bytes[2]) >> 20),
            (unsigned long long)cp.cbuf_k0_hit, (unsigned long long)cp.cbuf_k1_hit, (unsigned long long)cp.cbuf_k1_miss,
            (unsigned long long)cp.cbwin_bind_calls, (unsigned long long)cp.cbwin_bind_ok, (unsigned long long)cp.cbwin_bind_fail,
            (unsigned long long)cp.cbwin_patch_same, (unsigned long long)cp.cbwin_patch_changed,
            (unsigned long long)cp.cbuf_guest_copy, cp.cbuf_guest_bytes / 1048576.0,
            (unsigned long long)cp.cbpatch_cache_hits, (unsigned long long)cp.cbpatch_lookup,
            (unsigned long long)cp.cbpatch_lookup_hits, (unsigned long long)cp.cbpatch_commit,
            (unsigned long long)cp.inline_updates, cp.inline_update_bytes / 1048576.0,
            (unsigned long long)cp.vkcmd_calls, (unsigned long long)cp.sub_waits, cp.sub_wait_ns / 1e6,
            (unsigned long long)cp.submit_calls, (unsigned long long)cp.submit_present, cp.submit_ns / 1e6,
            (unsigned long long)cp.gcopy_hits, (unsigned long long)cp.gcopy_misses, gcopy_slot_count(),
            (unsigned long long)cp.cbuf_memo_hits, (unsigned long long)cp.cbuf_memo_misses,
            (unsigned long long)cp.cbwin_fail_reason[0], (unsigned long long)cp.cbwin_fail_reason[1],
            (unsigned long long)cp.cbwin_fail_reason[2], (unsigned long long)cp.cbwin_fail_reason[3],
            (unsigned long long)cp.cbwin_fail_reason[4], (unsigned long long)cp.cbwin_fail_reason[5],
            (unsigned long long)cp.cbwin_fail_reason[6], (unsigned long long)cp.cbwin_fail_reason[7],
            (unsigned long long)cp.submit_work_calls, cp.submit_work_ns / 1e6,
            (unsigned long long)cp.submit_pres_calls, cp.submit_pres_ns / 1e6,
            (unsigned long long)jd_delta);
        memset(&cp, 0, sizeof cp);  // (keep raw_memo tables; counters only)
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_dchained = stat_flushes = stat_wait_ns = 0;
    {
        extern void vk_texture_trace_tick(void);
        vk_texture_trace_tick();
    }
    nvn_probe_flush("nvn", vk_frame_counter());  // (LARECOMP_PROBE=1: same stats line cadence as the [vk] stats)
    return stats_text;
}

// Baked state changes and pass restarts invalidate the last pipeline; dynamic state does not.
static bool pipeline_dirty = true;
static uint64_t vi_gen = 1;
// pass debugger (passdbg.c) attctl mask of the current draw's fragment shader: colour attachments whose write is
// masked out of the pipeline key (exec.c draw_: k.write_mask[i] = 0)
static uint32_t g_pd_attctl;

static void st_defaults(void) {
    pipeline_dirty = true;
    vi_gen++;
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

#if defined(__ANDROID__) || defined(__OHOS__)
static bool structure_on(void);
static bool qcom_no_switch(void);
static bool cbwin_wanted(void);
static void init_mali_tile_split(void) {
    extern bool vk_async_on(void);
    bool defer = false;
    const char *split_us = getenv("LARECOMP_VK_SPLIT_US");
    mali_tile_stats = vk_compat_parse_env_bool(getenv("LARECOMP_MALI_TILE_SPLIT"), &defer) && vk_driver_is_mali();
    mali_tile_split = mali_tile_stats && defer && !split_us && vk_async_on();
    if (mali_tile_stats) {
        LOG("[mali-tiles] policy=%s explicit_split=%d rendering=%s\n",
            mali_tile_split ? "defer" : "baseline", split_us != NULL, g_vk.dyn_render ? "dynamic" : "classic");
    }
}

static bool gmem_miss_log_on(void) {
    static _Atomic int off = -1;
    int v = atomic_load_explicit(&off, memory_order_relaxed);
    if (v < 0) {
        v = getenv("LARECOMP_NO_GMISS") != NULL ? 1 : 0;
        atomic_store_explicit(&off, v, memory_order_relaxed);
    }
    return gcopy_mode && v == 0;
}
#endif

void vk_exec_init(void) {
    prof = getenv("LARECOMP_VK_PROF") != NULL;
#if defined(__ANDROID__) || defined(__OHOS__)
    extern void vk_memfd_probe(void);
    vk_memfd_probe();  // (LARECOMP_MEMFD_PROBE=1: memfd_probe.c)
    init_mali_tile_split();
    gcopy_mode = !g_vk.host_import && !getenv("LARECOMP_VK_NO_GCOPY");
    if (gcopy_mode) LOG("[vk] no heap import: shader global memory through CPU copies\n");
    bool trim = false;
    mali_transient_trim = vk_compat_parse_env_bool(getenv("LARECOMP_MALI_TRANSIENT_TRIM"), &trim) &&
                          trim && vk_driver_is_mali();
    if (mali_transient_trim) LOG("[mali-ring] periodic trim enabled\n");
    // (for good, without placed memory: the vertex cache and the texture checks fed by write tracking - vc_flush)
    // (nor with an exported file to map there: vk_heap_place turns it on if that fails)
    extern bool vk_heap_file_asked(void);
    if (gcopy_mode && !g_vk.map_placed && !vk_heap_file_asked()) plat_write_tracking_enable(HEAP_BASE, HEAP_BASE + HEAP_MAX);
    structure_on();
    qcom_no_switch();
    cbwin_wanted();
    gmem_miss_log_on();
#endif
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    zihao_step1_init();  // (Zihao Step 1: reads LARECOMP_ZIHAO_ANALYZE / _PROBE once; a no-op when neither is set)
    st_defaults();
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static uint32_t tex_wh[2][64][2];
static uint32_t tex_sc_gen[2];  // bumped only when a texture's cached scale/wh actually changes (rscale cache key)
static inline void tex_sc_store(int sg, int ti, float sc0, float sc1, uint32_t wh0, uint32_t wh1) {
    if (ti >= 0 && ti < 64 &&
        (tex_sc[sg][ti][0] != sc0 || tex_sc[sg][ti][1] != sc1 || tex_wh[sg][ti][0] != wh0 || tex_wh[sg][ti][1] != wh1)) {
        tex_sc[sg][ti][0] = sc0; tex_sc[sg][ti][1] = sc1;
        tex_wh[sg][ti][0] = wh0; tex_wh[sg][ti][1] = wh1;
        tex_sc_gen[sg]++;
    }
}

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static int debug_pass_no;

// ---------------------------------------------------------------- Zihao Step 1 helpers (read-only)
// Resource id shared by every hook: the image + the view's layer / mip range / format + kind, hashed to 64 bit
// (never a bare pointer). An image without a backend yet (nothing uploaded, no VkImage) is identified by its
// guest address and texture object instead.
static uint64_t zihao_tex_res(NvnTexture *t, const NvnTextureView *v, int has_v, uint32_t vkfmt, uint32_t kind) {
    TexBackend *b = t ? t->backend : NULL;
    uint64_t img = b && b->image ? (uint64_t)(uintptr_t)b->image : (t ? ((uint64_t)t->addr ^ (uint64_t)(uintptr_t)t) : 0);
    return zihao_step1_res_hash(img, has_v && v ? v->setmask : 0, has_v && v ? v->min_layer : 0,
                                has_v && v ? v->num_layers : 0, has_v && v ? v->base_level : 0,
                                has_v && v ? v->num_levels : 0, vkfmt, kind);
}

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_SETS = 1 << 17, SS_VI = 1 << 18 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
    VkPipelineLayout layout; VkDescriptorSet sets[2];  // (SS_SETS: the graphics sets bound and their layout,
    uint32_t ndyn, dyn[64];                             // and their dynamic uniform buffer offsets)
    uint32_t ndyn0;                                     // (SET_BIND_ONE: vertex stage's dynamic offset count)
    uint64_t vi_gen;
    uint32_t vi_mask;
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

// ---- write-backs: GPU results the game's CPU reads from the texture's own memory
// On the Switch a render target's texels land in its memory, and BOTW reads some back on the CPU: the depth bounds
// it reduces on the GPU down to 3x3 (RGBA16F, view-space depth per screen region, read by f_10120fdc4 - shadow
// cascade fitting, most likely). We render into Vulkan images only, so the CPU read stale memory. Tiny color
// targets (one level, unscaled, up to WB_MAX bytes) are copied out at the end of their pass and swizzled into guest
// memory once the GPU is done (cq_resolve_done / each present). LARECOMP_NO_WRITEBACK=1: off;
// LARECOMP_LOG_WRITEBACK=1 (or =<width>): the targets.
static uint64_t wb_max(void) {  // (LARECOMP_WRITEBACK_MAX=<bytes>: a larger limit, for finding other read-backs)
    static uint64_t m;
    if (!m) { const char *e = getenv("LARECOMP_WRITEBACK_MAX"); m = e ? strtoull(e, NULL, 0) : 4096; }
    return m;
}
#define WB_MAX wb_max()
// Linear render targets (NVN flag 0x40, rows nvn_linear_rt_pitch apart; or 0x10, at the texture's stride) are
// written back whatever their size up to a slot: BOTW's terrain height tiles (8 levels of 256x256 R16) are drawn on
// the GPU and read by the CPU's height queries (f_100f841cc) - the feet's placement on the terrain (f_100d1a080) put
// Link and the NPCs into the ground without them. LARECOMP_WB_LINEAR=0: off. Up to 1 MB: a 512x512 RGBA8 linear
// target (1 MB, at 3e8449000 in a 1.9.0 run) the CPU reads to place the ground's fallen leaves was left out at 512 KB -
// it read zeros, and leaf patches came and went on any ground around Link (#168, 2026-11-03).
#define WB_LINEAR_MAX (1024u * 1024)
#define WB_SLOT (WB_MAX > WB_LINEAR_MAX ? WB_MAX : WB_LINEAR_MAX)
// Two pools of slots: WB_SMALL of WB_MAX bytes for the small targets, WB_BIG of WB_SLOT for the linear ones (the terrain
// heights). A 1.9.0 frame queues ~30 write-backs (1x1 to 24x24: exposure, depth bounds, the feet's 1x1 targets) and 32
// slots of 512 KB each - all of them sized for a terrain tile - were full every frame once its previous one was still
// on the GPU: the CPU waited for the GPU ~12 times a second, and the game stuttered (2026-10-27, 8,700 waits in 20
// minutes). Now four frames of small ones fit, in about as much memory as before.
#define WB_SMALL 128
#define WB_BIG 32
#define WB_SLOTS (WB_SMALL + WB_BIG)
typedef struct { uint64_t seq, addr, pitch, off, order; uint32_t wb, hb, bpb, bh, fmt, size; bool busy; } WbEntry;  // (pitch: linear rows, 0: block-linear; off, size: its slot in wb_buf; order: when queued)
static WbEntry wb_ent[WB_SLOTS];
static int wb_next_small, wb_next_big;
static uint64_t wb_order;
static VkBuffer wb_buf;
static VmaAllocation wb_mem;
static uint8_t *wb_ptr;
static pthread_mutex_t wb_lock = PTHREAD_MUTEX_INITIALIZER;
static NvnTexture *wb_pass[8];
static int wb_npass;
static uint64_t stat_wb, stat_wb_dropped;
// The submission of the latest write-back queued: the sync lag's wait covers it (objects.c nvnSyncWait) - the CPU reads
// these right after that wait (the terrain heights the feet stand on, the water's colour), so they must have landed
static _Atomic uint64_t g_wb_seq;
uint64_t vk_last_writeback_seq(void) { return atomic_load(&g_wb_seq); }

static bool wb_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_NO_WRITEBACK") == NULL;
    return on;
}

static bool wb_eligible(NvnTexture *t, TexBackend *b, uint32_t lv) {
    if (!wb_on() || !t || !b || lv || t->depth > 1 || t->levels > 1 || t->layout.layers > 1 || b->samples > 1) return false;
    if (!(b->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || b->width != t->width || b->height != t->height) return false;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb || fi->bw != 1 || fi->bh != 1 || fi->bpb == 3) return false;
    static int only = -2;  // LARECOMP_WRITEBACK_FMT=<hex>: only targets of that format (bisecting)
    if (only == -2) only = getenv("LARECOMP_WRITEBACK_FMT") ? (int)strtol(getenv("LARECOMP_WRITEBACK_FMT"), NULL, 16) : -1;
    if (only >= 0 && t->format != (uint32_t)only && tegra_total_size(&t->layout) > 4096) return false;
    static int lin = -1;  // (linear targets too, up to a slot; LARECOMP_WB_LINEAR=0: not)
    if (lin < 0) lin = !getenv("LARECOMP_WB_LINEAR") || atoi(getenv("LARECOMP_WB_LINEAR"));
    {   // LARECOMP_WB_ADDR=<hex>[-<hex>][+...] (bisecting): targets at those addresses (or in those ranges) too, up to
        // a slot
        static uint64_t lo[16], hi[16];
        static int nwant = -1;
        if (nwant < 0) {
            nwant = 0;
            for (const char *e = getenv("LARECOMP_WB_ADDR"); e && *e && nwant < 16;) {
                lo[nwant] = hi[nwant] = strtoull(e, (char **)&e, 16);
                if (*e == '-') hi[nwant] = strtoull(e + 1, (char **)&e, 16);
                nwant++;
                while (*e == ',' || *e == '+') e++;
            }
        }
        for (int i = 0; i < nwant; i++)
            if (t->addr >= lo[i] && t->addr <= hi[i] && tegra_total_size(&t->layout) <= WB_SLOT) return true;
    }
    return t->addr >= HEAP_BASE && tegra_total_size(&t->layout) <= ((lin && (t->flags & 0x50)) ? WB_SLOT : WB_MAX);
}

static void wb_queue(NvnTexture *t) {
    TexBackend *b = t->backend;
    pthread_mutex_lock(&wb_lock);
    if (!wb_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                 .size = (VkDeviceSize)WB_MAX * WB_SMALL + (VkDeviceSize)WB_SLOT * WB_BIG,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &wb_buf, &wb_mem, &info));
        wb_ptr = info.pMappedData;
    }
    // (the slot by the copy's size: a small one when it fits WB_MAX, a big one else)
    const FormatInfo *qfi = t->layout.fmt;
    LevelLayout ql = tegra_level(&t->layout, 0);  // (wb_apply reads the level's padded blocks: the larger of the two)
    uint64_t qbpb = qfi ? qfi->bpb : 16, need = (uint64_t)t->width * t->height * qbpb, padded = (uint64_t)ql.wb * ql.hb * qbpb;
    bool small = (need > padded ? need : padded) <= WB_MAX;
    int *next = small ? &wb_next_small : &wb_next_big;
    int base = small ? 0 : WB_SMALL, count = small ? WB_SMALL : WB_BIG;
    WbEntry *e = &wb_ent[base + *next];
    if (e->busy) {
        // Every slot still waits for the GPU. Dropped, the target's texels never reached memory: a tower's cutscene
        // draws the region's terrain height tiles (8 levels of 256x256 a tile) in a burst, the heights stayed stale and
        // the terrain sampled from that memory stood up in "curtains" until the area loaded again (2026-10-26). Now the
        // GPU is waited for up to the slot's submission and the slot's write-back lands first. LARECOMP_WB_DROP=1: dropped,
        // as before.
        static int drop = -1;
        if (drop < 0) drop = getenv("LARECOMP_WB_DROP") != NULL;
        stat_wb_dropped++;
        static int nlog;
        if (nlog++ < 40 || !(stat_wb_dropped & 255))
            LOG("[vk] write-back slots full (%llu so far): %s the GPU (submission %llu)\n", (unsigned long long)stat_wb_dropped,
                drop ? "dropped, not waiting for" : "waiting for", (unsigned long long)e->seq);
        if (drop) { pthread_mutex_unlock(&wb_lock); return; }
        uint64_t seq = e->seq;
        pthread_mutex_unlock(&wb_lock);
        if (seq >= vk_pending_seq()) renderer_submit();  // (its copy is in the work being recorded: send it)
        wait_why = "write-back slots full";
        vk_wait_seq(seq);  // (lands the finished write-backs: cq_resolve_done -> wb_apply)
        wb_apply(seq);
        pthread_mutex_lock(&wb_lock);
        e = &wb_ent[base + *next];
        if (e->busy) { pthread_mutex_unlock(&wb_lock); return; }  // (should not happen: still busy after the wait)
    }
    int slot = *next;
    *next = (*next + 1) % count;
    uint64_t off = small ? (uint64_t)slot * WB_MAX : (uint64_t)WB_MAX * WB_SMALL + (uint64_t)slot * WB_SLOT;
    const FormatInfo *fi = t->layout.fmt;
    LevelLayout l = tegra_level(&t->layout, 0);
    extern uint64_t nvn_linear_rt_pitch(uint64_t row_bytes);
    *e = (WbEntry){.seq = submit_seq + 1, .addr = t->addr, .wb = l.wb, .hb = l.hb, .bpb = fi->bpb,
                   .pitch = (t->flags & 0x10) ? t->stride : (t->flags & 0x40) ? nvn_linear_rt_pitch((uint64_t)l.wb * fi->bpb) : 0,
                   .bh = l.block_height_log2, .fmt = t->format, .off = off, .size = small ? WB_MAX : WB_SLOT,
                   .order = ++wb_order, .busy = true};
    atomic_store(&g_wb_seq, e->seq);
    pthread_mutex_unlock(&wb_lock);
    {   // LARECOMP_LOG_WB_FRAME=<n>: every write-back of every n-th frame - size, format, flags, submission (the frame's
        // submissions: nvnSyncWait's [synclag-frame] line), to tell which ones the CPU needs before the next frame
        static int every = -1;
        if (every < 0) every = getenv("LARECOMP_LOG_WB_FRAME") ? atoi(getenv("LARECOMP_LOG_WB_FRAME")) : 0;
        if (every > 0 && renderer_present_count() % (uint64_t)every == 0)
            LOG("[wb-frame] %llu: %ux%u f%#x flags %#x at %llx, submission %llu\n", (unsigned long long)renderer_present_count(),
                t->width, t->height, t->format, t->flags, (unsigned long long)t->addr, (unsigned long long)e->seq);
    }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = (VkDeviceSize)off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {t->width, t->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, wb_buf, 1, &c);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    stat_wb++;
    static int nlog;  // LARECOMP_LOG_WRITEBACK=1: the targets written back
    static int lw = -2;  // (=<w> > 1: only targets that wide)
    if (lw == -2) lw = getenv("LARECOMP_LOG_WRITEBACK") ? atoi(getenv("LARECOMP_LOG_WRITEBACK")) : -1;
    static uint64_t seen[256];  // (each target once: address and size)
    uint64_t key = t->addr ^ ((uint64_t)t->width << 48) ^ ((uint64_t)t->height << 36) ^ ((uint64_t)t->format << 58);
    bool fresh = true;
    for (int i = 0; i < nlog && i < 256; i++) if (seen[i] == key) { fresh = false; break; }
    if (lw >= 0 && fresh && (lw <= 1 || (int)t->width == lw) && nlog < 256 && (seen[nlog++] = key, 1))
        LOG("[vk] write-back %ux%u f%#x at %llx (submission %llu)\n", t->width, t->height, t->format,
            (unsigned long long)t->addr, (unsigned long long)e->seq);
}

// (objects.c nvnMemoryPoolFinalize) a memory pool the game gave back: write-backs still queued into its storage don't
// land over reused guest memory. LARECOMP_WB_KEEP_FREED=1: land as before.
void vk_wb_forget(uint64_t lo, uint64_t hi) {
    static int keep = -1;
    if (keep < 0) keep = getenv("LARECOMP_WB_KEEP_FREED") != NULL;
    if (keep || !wb_ptr || hi <= lo) return;
    static uint64_t forgot;
    int n = 0;
    pthread_mutex_lock(&wb_lock);
    for (int i = 0; i < WB_SLOTS; i++) {
        WbEntry *e = &wb_ent[i];
        uint64_t end = e->addr + (e->pitch ? e->pitch * e->hb : (uint64_t)e->wb * e->hb * e->bpb);
        if (e->busy && e->addr < hi && end > lo) e->busy = false, n++;
    }
    pthread_mutex_unlock(&wb_lock);
    if (!n) return;
    uint64_t k = __atomic_add_fetch(&forgot, (uint64_t)n, __ATOMIC_RELAXED);
    static int nlog;
    if (nlog++ < 20 || !(nlog & 255))
        LOG("[vk] write-backs into a finalized memory pool %#llx-%#llx: %d not landed (%llu so far)\n", (unsigned long long)lo,
            (unsigned long long)hi, n, (unsigned long long)k);
}

// b210 (LARECOMP_LOG_WB_DIG=1): digest of the bytes a write-back just landed in guest memory (same FNV-1a 64 and
// byte order as MLN's wbdig: row-pitched targets -> the hb rows of wb*bpb bytes; else the contiguous wb*hb*bpb block).
static uint64_t wb_dig_rows(const uint8_t *p, size_t n, uint64_t h, size_t *nz) {
    for (size_t i = 0; i < n; i++) { uint8_t c = p[i]; *nz += c != 0; h = (h ^ c) * 1099511628211ull; }
    return h;
}

static void wb_apply(uint64_t done) {
    if (!wb_ptr) return;
    pthread_mutex_lock(&wb_lock);
    // In the order they were queued, not the slots': once the 128 small slots wrapped, a target written back twice
    // (a frame's and the next one's, both landed) took the older texels last - the water turned white and Link's feet
    // sank, with the sync lag off too (2026-10-27, 0.2.1 / issue #43: the 32-slot ring was full every frame, and its
    // wait kept them in order)
    int ready[WB_SLOTS], nready = 0;
    for (int i = 0; i < WB_SLOTS; i++) {
        if (!wb_ent[i].busy || wb_ent[i].seq > done) continue;
        int k = nready++;
        for (; k > 0 && wb_ent[ready[k - 1]].order > wb_ent[i].order; k--) ready[k] = ready[k - 1];
        ready[k] = i;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    bool cbwin_armed = nready > 0 && atomic_load_explicit(&cbwin_retire_armed, memory_order_acquire);
    if (cbwin_armed) cbwin_write_begin();
#endif
    for (int r = 0; r < nready; r++) {
        WbEntry *e = &wb_ent[ready[r]];
        vmaInvalidateAllocation(g_vk.vma, wb_mem, (VkDeviceSize)e->off, e->size);
        if (e->pitch)
            for (uint32_t y = 0; y < e->hb; y++)
                memcpy((uint8_t *)(uintptr_t)(e->addr + y * e->pitch), wb_ptr + (size_t)e->off + (size_t)y * e->wb * e->bpb, (size_t)e->wb * e->bpb);
        else tegra_swizzle(wb_ptr + (size_t)e->off, (uint8_t *)(uintptr_t)e->addr, e->wb, e->hb, 1, e->bpb, e->bh, 0);
        {   // b210 (LARECOMP_LOG_WB_DIG=1): cross-backend write-back content digest (compare with MLN's "[mln] wbdig")
            static int dg = -1;
            if (dg < 0) { const char *q = getenv("LARECOMP_LOG_WB_DIG"); dg = q && *q && strcmp(q, "0") != 0; }
            if (dg && (size_t)e->wb * e->hb * e->bpb >= 1024) {
                static uint64_t dg_key[128];
                static uint32_t dg_cnt[128];
                static uint8_t dg_zero[128];
                static int dg_nk;
                int di = -1;
                for (int i = 0; i < dg_nk; i++) if (dg_key[i] == e->addr) { di = i; break; }
                if (di < 0 && dg_nk < 128) { di = dg_nk++; dg_key[di] = e->addr; dg_cnt[di] = 0; dg_zero[di] = 2; }
                if (di >= 0) {
                    size_t nz = 0, nb = 0, rn = (size_t)e->wb * e->bpb;
                    uint64_t h = 1469598103934665603ull;
                    if (e->pitch) {
                        for (uint32_t y = 0; y < e->hb; y++) {
                            size_t z = 0;
                            h = wb_dig_rows(wb_ptr + (size_t)e->off + (size_t)y * rn, rn, h, &z);
                            nz += z; nb += rn;
                        }
                    } else {
                        h = wb_dig_rows((const uint8_t *)(uintptr_t)e->addr, rn * (size_t)e->hb, h, &nz);
                        nb = rn * (size_t)e->hb;
                    }
                    uint8_t zero = nz == 0;
                    dg_cnt[di]++;
                    if (dg_cnt[di] <= 3 || (dg_cnt[di] & 255u) == 0 || zero != dg_zero[di]) {
                        dg_zero[di] = zero;
                        LOG("[wb] wbdig#%u %ux%u bpb=%u f%#x at %#llx nz=%zu/%zu fnv=%016llx frame=%llu\n", dg_cnt[di], e->wb,
                            e->hb, e->bpb, e->fmt, (unsigned long long)e->addr, nz, nb, (unsigned long long)h,
                            (unsigned long long)renderer_present_count());
                    }
                }
            }
        }
        {   // LARECOMP_LOG_WB_NAN=1: the auto exposure's small targets - inf / NaN in them, and a black frame (the
            // 2x2 luminance of the previous image near 0) with the 12x1 parameters and the 1x1 average at that point
            static int on = -1;
            if (on < 0) on = getenv("LARECOMP_LOG_WB_NAN") != NULL;
            static float p12[12][3], p1[3];
            const uint8_t *px = wb_ptr + (size_t)e->off;
            if (on && e->fmt == 0x3f && e->hb == 1 && (e->wb == 12 || e->wb == 1)) {  // R11G11B10F
                for (uint32_t k = 0; k < e->wb; k++) {
                    uint32_t v = ((const uint32_t *)px)[k];
                    uint32_t m[3] = {v & 63, (v >> 11) & 63, (v >> 22) & 31}, x[3] = {(v >> 6) & 31, (v >> 17) & 31, (v >> 27) & 31};
                    for (int ch = 0; ch < 3; ch++) {
                        float mb = ch == 2 ? 32.0f : 64.0f;
                        float f = x[ch] == 31 ? (m[ch] ? NAN : INFINITY) : x[ch] == 0 ? m[ch] / mb * 6.1035156e-05f
                                                                                   : ldexpf(1.0f + m[ch] / mb, (int)x[ch] - 15);
                        if (e->wb == 12) p12[k][ch] = f; else p1[ch] = f;
                        if (!isfinite(f)) {
                            static uint64_t last;
                            if (renderer_present_count() != last) {
                                last = renderer_present_count();
                                LOG("[wb] %ux1 texel %u ch %d not finite, frame %llu\n", e->wb, k, ch, (unsigned long long)last);
                            }
                        }
                    }
                }
            }
            if (on && e->fmt == 0x5 && e->wb == 2 && e->hb == 2) {  // R16F: the previous image's luminance
                const _Float16 *h = (const _Float16 *)px;
                float avg = ((float)h[0] + (float)h[1] + (float)h[2] + (float)h[3]) / 4;
                static uint64_t last;
                uint64_t fr = renderer_present_count();
                if (fr > 1500 && (avg < 0.02f || !isfinite(avg)) && fr - last > 30) {
                    last = fr;
                    LOG("[wb] dark frame %llu: lum2x2 %g %g %g %g | 1x1 %g %g %g\n", (unsigned long long)fr, (double)h[0], (double)h[1],
                        (double)h[2], (double)h[3], p1[0], p1[1], p1[2]);
                    for (int k = 0; k < 12; k++) LOG("[wb]   p12[%d] %g %g %g\n", k, p12[k][0], p12[k][1], p12[k][2]);
                }
            }
        }
        e->busy = false;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (cbwin_armed) cbwin_write_end();
#endif
    pthread_mutex_unlock(&wb_lock);
}

TexBackend *g_dump_sampled;  // (LARECOMP_DUMP_SAMPLED: the texture to dump after the pass)
NvnTexture *g_pass_t0;  // (the open pass's first color target and its layer: LARECOMP_DUMP_AFTER_LAYER)
int g_pass_layer;
static void dump_layers_raw(TexBackend *b) {  // every layer, level 0, as stored (R8 / R16 / RGBA8 / RGBA16F...)
    uint32_t bpp = b->format == VK_FORMAT_R16_UNORM || b->format == VK_FORMAT_R16_SFLOAT ? 2 : b->format == VK_FORMAT_R8_UNORM ? 1
                 : b->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    uint32_t nl = b->layers ? b->layers : 1;
    uint32_t lvl = getenv("LARECOMP_DUMP_SAMPLED_LEVEL") ? (uint32_t)atoi(getenv("LARECOMP_DUMP_SAMPLED_LEVEL")) : 0;
    if (lvl >= b->levels) lvl = 0;
    uint32_t w = b->width >> lvl ? b->width >> lvl : 1, h = b->height >> lvl ? b->height >> lvl : 1;
    uint64_t one = (uint64_t)w * h * bpp;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(one * nl);
    for (uint32_t l = 0; l < nl; l++) {
        VkBufferImageCopy c = {.bufferOffset = out.off + one * l, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lvl, l, 1},
                               .imageExtent = {w, h, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    }
    renderer_flush();
    vk_readback_ready(one * nl);
    for (uint32_t l = 0; l < nl; l++) {
        char p[128];
        snprintf(p, sizeof p, "build/sampled_%ux%u_L%u.raw", b->width, b->height, l);
        FILE *f = fopen(p, "wb");
        if (f) { fwrite((const uint8_t *)out.ptr + one * l, 1, one, f); fclose(f); }
    }
    LOG("[vk] dumped %u layers of %ux%u vkformat %d (%u bytes a texel)\n", nl, b->width, b->height, (int)b->format, bpp);
}
// (diagnosis) LARECOMP_WATCH_TEXADDR's texture, every layer of every level, as stored: build/watch_L<layer>_lv<level>.raw,
// when the file dump_watch appears next to the data folder (adb can write there: touch files/dump_watch) - its contents
// at the moment something looks wrong on screen (the terrain height atlas after a tower's cutscene). Checked every 30
// frames; the file's change time, so each touch dumps once.
void vk_dump_watch_frame(void) {
    extern uint64_t nvn_watch_texaddr(void);
    extern NvnTexture *vk_texture_at(uint64_t addr);
    static uint64_t n;
    static time_t last;
    uint64_t wa = nvn_watch_texaddr();
    if (!wa || ++n % 30) return;
    struct stat sb;
    if (stat("../dump_watch", &sb) || sb.st_mtime == last) return;
    last = sb.st_mtime;
    NvnTexture *t = vk_texture_at(wa);
    TexBackend *b = t ? t->backend : NULL;
    if (!b || !b->image) { LOG("[vk] dump_watch: no texture at %llx\n", (unsigned long long)wa); return; }
    uint32_t bpp = b->format == VK_FORMAT_R16_UNORM || b->format == VK_FORMAT_R16_SFLOAT ? 2 : b->format == VK_FORMAT_R8_UNORM ? 1
                 : b->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    uint32_t nl = b->layers ? b->layers : 1;
    for (uint32_t lv = 0; lv < b->levels; lv++) {
        uint32_t w = b->width >> lv ? b->width >> lv : 1, h = b->height >> lv ? b->height >> lv : 1;
        uint64_t one = (uint64_t)w * h * bpp;
        VkCommandBuffer cb = vk_cmd();
        vk_end_pass();
        vk_full_barrier(cb);
        VkSpan out = vk_readback(one * nl);
        for (uint32_t l = 0; l < nl; l++) {
            VkBufferImageCopy c = {.bufferOffset = out.off + one * l, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, l, 1},
                                   .imageExtent = {w, h, 1}};
            vkCmdCopyImageToBuffer(vk_cmd(), b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
        }
        renderer_flush();
        vk_readback_ready(one * nl);
        for (uint32_t l = 0; l < nl; l++) {
            char p[128];
            snprintf(p, sizeof p, "build/watch_L%u_lv%u.raw", l, lv);
            FILE *f = fopen(p, "wb");
            if (f) { fwrite((const uint8_t *)out.ptr + one * l, 1, one, f); fclose(f); }
        }
    }
    LOG("[vk] dump_watch frame %llu: %ux%u, %u layers, %u levels, vkformat %d (%u bytes a texel)\n",
        (unsigned long long)renderer_present_count(), b->width, b->height, nl, b->levels, (int)b->format, bpp);
}

static void vk_end_pass_at(int line);
static void save_texture_raw(TexBackend *b, const char *path);
static TexBackend *pass_dump_b;  // (debug frame) the color target the open pass draws into
static uint32_t pass_dump_layer = ~0u;  // (a depth-only pass: its depth target's layer, dumped as red)
static TexBackend *pass_fg_depth;  // OHOS frame generation: scene G-buffer depth target of the open pass
static TexBackend *pass_rt_depth, *pass_rt_normal, *pass_rt_mat;  // OHOS ray tracing (RT-P1/P2a/P3): scene G-buffer targets, if captured
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    gp_current = NULL;
    uint64_t e_t0 = prof ? plat_now_ns() : 0;
    VkCommandBuffer pass_cb = vk_cmd();
    vk_end_rendering(pass_cb);
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_eend += x_ - e_t0; e_t0 = x_; }
    in_pass = false;
    zihao_step1_pass_end();  // (Zihao Step 1: the recorded pass ends where the Vulkan render pass does)
    if (pass_fg_depth) {
        TexBackend *fd = pass_fg_depth;
        pass_fg_depth = NULL;
        if (fd->image)
            ohos_fg_scene_depth((void *)pass_cb, (void *)fd->image, (int)fd->format, fd->width, fd->height, fd->samples);
    }
    if (pass_rt_depth || pass_rt_normal) {  // RT-P1/P2a: copy G-buffer depth/normal, build BLAS/TLAS, run XEG RTAO
        TexBackend *rd = pass_rt_depth, *rn = pass_rt_normal, *rm = pass_rt_mat;
        pass_rt_depth = pass_rt_normal = pass_rt_mat = NULL;
        if (rd && rn && rd->image && rn->image)
            ohos_rt_render_scene_end((void *)pass_cb, (void *)rd->image, (int)rd->format, rd->width, rd->height, rd->samples,
                                     (void *)rn->image, (int)rn->format, rn->width, rn->height,
                                     rm && rm->image ? (void *)rm->image : NULL, rm ? (int)rm->format : -1,
                                     rm ? rm->width : 0, rm ? rm->height : 0);
    }
    {   extern TexBackend *g_dump_sampled;
        if (g_dump_sampled) { TexBackend *db = g_dump_sampled; g_dump_sampled = NULL; dump_layers_raw(db); }
    }
    {   // LARECOMP_DUMP_AFTER_LAYER=<n>: the watched texture's layers (level 0) right after the first pass into layer n
        extern NvnTexture *g_pass_t0; extern int g_pass_layer;
        extern uint64_t nvn_watch_texaddr(void);
        static int want = -2;
        if (want == -2) want = getenv("LARECOMP_DUMP_AFTER_LAYER") ? atoi(getenv("LARECOMP_DUMP_AFTER_LAYER")) : -1;
        uint64_t wa = want >= 0 ? nvn_watch_texaddr() : 0;
        if (wa && g_pass_t0 && g_pass_t0->addr == wa && g_pass_layer == want && g_pass_t0->backend) {
            LOG("[vk] after the first pass into layer %d (frame %llu):\n", want, (unsigned long long)renderer_present_count());
            want = -1;
            dump_layers_raw((TexBackend *)g_pass_t0->backend);
        }
    }
    for (int i = 0; i < wb_npass; i++) wb_queue(wb_pass[i]);
    wb_npass = 0;
    {   // (diagnosis) LARECOMP_DEBUG_WAIT_PASSES=<first>-<last>: in debug frames, the GPU finishes the work so far
        // after each of those passes (numbered from 0 each frame) - what the pass dumps do, without the dumps
        static int wa = -2, wz;
        if (wa == -2) {
            wa = -1;
            const char *e = getenv("LARECOMP_DEBUG_WAIT_PASSES");
            if (e && sscanf(e, "%d-%d", &wa, &wz) != 2) wa = -1;
        }
        static uint64_t wframe = ~0ull;
        static int wno;
        if (g_debug_frame && wa >= 0) {
            if (wframe != renderer_present_count()) wframe = renderer_present_count(), wno = 0;
            if (wno >= wa && wno <= wz) renderer_flush();
            wno++;
        }
    }
    // (the pass's own first color target: by now st.rt may already name the next pass's)
    static int nodump = -1;  // LARECOMP_DEBUG_NO_PASSES=1: the draw log alone (each dump waits for the GPU: timing changes)
    if (nodump < 0) nodump = getenv("LARECOMP_DEBUG_NO_PASSES") != NULL;
    if (g_debug_frame && pass_dump_b && !nodump) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        TexBackend *b = pass_dump_b;
        pass_dump_b = NULL;
        extern uint32_t vk_dump_depth_layer;
        vk_dump_depth_layer = pass_dump_layer;
        renderer_save_texture_tex(b, path);
        vk_dump_depth_layer = ~0u;
        static int raw = -1;
        if (raw < 0) raw = getenv("LARECOMP_DEBUG_RAW_PASSES") != NULL;
        if (raw && pass_dump_layer == ~0u) save_texture_raw(b, path);
    }
    if (prof) prof3_efg += plat_now_ns() - e_t0;
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
static int rt_kind(uint32_t f);

// The frame the 3D scene's G-buffer was last drawn in (a pass of 3+ scene-sized targets with depth): widescreen.c
// keeps the title screen and loading screens - no scene - at 16:9
static volatile uint64_t g_scene_frame;
uint64_t vk_scene_frame(void) { return g_scene_frame; }
bool vk_gcopy_mode(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    return atomic_load_explicit(&gcopy_mode, memory_order_relaxed);
#else
    return false;
#endif
}

static VkRect2D scissor_rect(void);
static NvnTexture *inplace_tex[4];  // (targets this draw samples in place while writing them: resolve_feedback)
static int ninplace;
static int nfeedback;  // (the copies it samples instead: resolve_feedback)
static void snapshots_invalidate_for(NvnTexture *t, const char *why);
// No submissions in the middle of a frame (LARECOMP_VK_CHUNK_US, LARECOMP_VK_SPLIT_US) while a menu is up (inventory, map,
// pause: hle/framepace.c framepace_in_menu): each one has the vertex cache read the game's memory again (vc_flush), and
// by then the game was writing its next frame's text - the menus' letters were those of other words, a frame at a time
// (Galaxy Tab A9+, 2026-11-13: none in 640 frames without them; the map's flickering buttons, #304 too). In the world
// they keep the GPU busy while the frame is still being translated. LARECOMP_MENU_CHUNKS=1: kept in menus too.
static bool no_chunks_now(void) {
    static int keep = -1;
    if (keep < 0) keep = getenv("LARECOMP_MENU_CHUNKS") && atoi(getenv("LARECOMP_MENU_CHUNKS"));
    extern bool framepace_in_menu(void);
    return !keep && framepace_in_menu();
}
static bool pass_vrs;  // this pass draws with a coarse fragment shading rate (LARECOMP_VRS static test, or XEG adaptive)
static int vrs_rate_w = -1, vrs_rate_h = 1;
static bool launcher_ini_get(const char *key, char *out, size_t cap) {
    const char *root = getenv("LARECOMP_DATA_ROOT");
    char p0[512];
    const char *paths[2];
    int np = 0;
    if (root && *root) { snprintf(p0, sizeof p0, "%s/botwrecomp_launcher.ini", root); paths[np++] = p0; }
    paths[np++] = "botwrecomp_launcher.ini";
    for (int pi = 0; pi < np; pi++) {
        FILE *f = fopen(paths[pi], "r");
        if (!f) continue;
        char line[256];
        bool found = false;
        while (!found && fgets(line, sizeof line, f)) {
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            if (*s == '#' || *s == ';' || *s == '[' || *s == '\n' || !*s) continue;
            char *eq = strchr(s, '=');
            if (!eq) continue;
            char *ke = eq;
            while (ke > s && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
            if ((size_t)(ke - s) != strlen(key) || strncmp(s, key, (size_t)(ke - s))) continue;
            char *v = eq + 1;
            while (*v == ' ' || *v == '\t') v++;
            char *ve = v + strlen(v);
            while (ve > v && (ve[-1] == '\n' || ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            size_t n = (size_t)(ve - v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            found = true;
        }
        fclose(f);
        if (found) return true;
    }
    return false;
}

int vk_vrs_config_rate(void) {
    static int rate = -1;
    if (rate >= 0) return rate;
    char v[64] = {0};
    bool has_ini = launcher_ini_get("vrs", v, sizeof v);
    int ini_rate = 0;
    if (has_ini) {
        if (!strcmp(v, "2") || !strcasecmp(v, "2x2")) ini_rate = 2;
        else if (!strcmp(v, "0") || !strcasecmp(v, "off") || !strcasecmp(v, "disable") || !strcasecmp(v, "false")) ini_rate = 0;
        else LOG("[vrs] unsupported launcher vrs=%s (only off/2x2) -> off\n", v);
    }
    const char *e = getenv("LARECOMP_VRS");
    if (e && *e) {
        if (!strcmp(e, "2") || !strcasecmp(e, "2x2")) rate = 2;
        else if (!strcmp(e, "0") || !strcasecmp(e, "off")) rate = 0;
        else {
            LOG("[vrs] unsupported LARECOMP_VRS=%s (only off/2x2; legacy 4x4/1x2/2x1 removed) -> off\n", e);
            rate = 0;
        }
    } else {
        rate = ini_rate;
    }
    LOG("[vrs] config: %s (launcher vrs=%s, LARECOMP_VRS=%s)\n", rate == 2 ? "2x2" : "off",
        has_ini ? v : "(unset)", e && *e ? e : "(unset)");
    return rate;
}

static int vrs_min_draws(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("LARECOMP_VRS_MIN_DRAWS");
        v = e && *e ? atoi(e) : 0;
        if (v > 0) LOG("[vrs] min draws per pass = %d (small passes keep 1x1)\n", v);
    }
    return v;
}
static void vrs_static_rate(void) {
    if (vrs_rate_w >= 0) return;
    if (vk_vrs_config_rate() == 2) {
        vrs_rate_w = 2, vrs_rate_h = 2;
        LOG("[vrs] static fragment shading rate 2x2 (main-scene G-buffer only)\n");
    } else {
        vrs_rate_w = 0, vrs_rate_h = 1;
    }
}
// Overlay (perf_overlay.mm): 1 when VRS is actually active (extension enabled and a non-1x1 rate selected).
int vk_vrs_mode(void) { return g_vk.vrs && (vrs_rate_w > 1 || vrs_rate_h > 1) ? 1 : 0; }

// ===================== G-buffer pass pruning (LARECOMP_GBUF_PRUNE / LARECOMP_GBUF_OPT) =====================
// Main-scene G-buffer passes (13 per frame) reload and always store all 4 colour targets even when a pass's draws
// never write one of them. Inspect the upcoming commands of the pass and, if every draw's fragment-output mask is
// known, give untouched slots DONT_CARE/NONE (or leave them unbound with LARECOMP_GBUF_NULL=1). The mask cache is
// filled as draws execute, so the first frame is baseline and later frames can prune; an unknown program or an op we
// cannot classify simply keeps the pass at baseline.
typedef struct { const NvnProgram *np; uint64_t fs_code; uint32_t out_mask; uint8_t state; } GbufProgMask;
#define GBUF_PM_SLOTS 4096
static GbufProgMask gbuf_pm[GBUF_PM_SLOTS];
static uint64_t gb_prune_passes, gb_prune_slots, gb_prune_unknown, gb_prune_logs;

static int gbuf_opt_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_GBUF_OPT");
        on = e && *e ? atoi(e) != 0 : 1;  // default on: prune + snap_fuse (r1: GPU 42.5 -> 41.5 ms, no artifacts in scene)
        const char *p = getenv("LARECOMP_GBUF_PRUNE"), *sf = getenv("LARECOMP_GBUF_SNAP_FUSE");
        LOG("[gbuf] opt=%d (LARECOMP_GBUF_OPT=%s; prune=%d snap_fuse=%d)\n", on, e && *e ? e : "default",
            p && *p ? atoi(p) != 0 : on, sf && *sf ? atoi(sf) != 0 : on);
    }
    return on;
}
static bool gbuf_prune_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_GBUF_PRUNE"); on = e && *e ? atoi(e) != 0 : gbuf_opt_on(); }
    return on;
}
static bool gbuf_null_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_GBUF_NULL"); on = e && *e ? atoi(e) != 0 : 0; }
    return on;
}
static bool gbuf_log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_GBUF_LOG") != NULL;
    return on;
}
static bool gbuf_snap_fuse_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_GBUF_SNAP_FUSE"); on = e && *e ? atoi(e) != 0 : gbuf_opt_on(); }
    return on;
}
static unsigned gbuf_pm_slot(const NvnProgram *np, uint64_t fs_code) {
    uint64_t h = (uint64_t)(uintptr_t)np * 0x9E3779B97F4A7C15ull ^ fs_code * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 32;
    return (unsigned)h & (GBUF_PM_SLOTS - 1);
}
static void gbuf_pm_put(const NvnProgram *np, uint64_t fs_code, uint32_t out_mask) {
    if (!np || !fs_code) return;
    unsigned i = gbuf_pm_slot(np, fs_code);
    for (int n = 0; n < 64; n++) {
        GbufProgMask *e = &gbuf_pm[(i + n) & (GBUF_PM_SLOTS - 1)];
        uint8_t st_ = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
        if (st_ == 1 && e->np == np && e->fs_code == fs_code) {
            if (e->out_mask != out_mask) __atomic_store_n(&e->state, 2, __ATOMIC_RELEASE);  // variant disagreement: never prune
            return;
        }
        if (!st_) {
            e->np = np, e->fs_code = fs_code, e->out_mask = out_mask;
            __atomic_store_n(&e->state, 1, __ATOMIC_RELEASE);
            return;
        }
    }
}
static bool gbuf_pm_get(const NvnProgram *np, uint64_t fs_code, uint32_t *out_mask) {
    if (!np || !fs_code) return false;
    unsigned i = gbuf_pm_slot(np, fs_code);
    for (int n = 0; n < 64; n++) {
        const GbufProgMask *e = &gbuf_pm[(i + n) & (GBUF_PM_SLOTS - 1)];
        uint8_t st_ = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
        if (!st_) return false;
        if (e->np == np && e->fs_code == fs_code) {
            if (st_ == 2) return false;
            *out_mask = e->out_mask;
            return true;
        }
    }
    return false;
}
typedef struct { const NvnProgram *prog; uint32_t chmask, written, steps; bool ok, stop; } GbufScan;
static void gbuf_scan_list(uint64_t handle, GbufScan *s, int depth) {
    uint64_t p = handle;
    while (s->ok && !s->stop) {
        if (!p || ++s->steps > 200000) { s->ok = false; return; }
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        if (r->size < sizeof(CmdRec) || r->op >= CMD_COUNT) { s->ok = false; return; }
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            if (depth >= 8) { s->ok = false; return; }
            const uint64_t *h = (const uint64_t *)r->extra;
            for (uint64_t i = 0; i < r->x[0] && s->ok && !s->stop; i++) gbuf_scan_list(h[i], s, depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: s->prog = (const NvnProgram *)(uintptr_t)r->x[0]; break;
        case CMD_BIND_CHANNEL_MASK: memcpy(&s->chmask, r->extra, 4); break;
        case CMD_SET_RENDER_TARGETS: s->stop = true; return;
        case CMD_CLEAR_COLOR: {
            int idx = (int)r->x[0];
            if (idx >= 0 && idx < st.rt.ncolor && (r->x[2] & 0xF)) s->written |= 1u << idx;
            break;
        }
        case CMD_DRAW_ARRAYS:
        case CMD_DRAW_ELEMENTS:
        case CMD_DRAW_ARRAYS_INDIRECT:
        case CMD_DRAW_ELEMENTS_INDIRECT: {
            if (!s->prog) { s->ok = false; return; }
            uint32_t om;
            if (!gbuf_pm_get(s->prog, s->prog->stages[1].code_addr, &om)) { s->ok = false; return; }
            for (int i = 0; i < st.rt.ncolor && i < 8; i++)
                if (((om >> (i * 4)) & 0xF) && ((s->chmask >> (i * 4)) & 0xF)) s->written |= 1u << i;
            break;
        }
        case CMD_BIND_BLEND: case CMD_BIND_COLOR: case CMD_BIND_DEPTH_STENCIL: case CMD_BIND_MULTISAMPLE:
        case CMD_BIND_POLYGON: case CMD_BIND_VERTEX_ATTRIB: case CMD_BIND_VERTEX_STREAM:
        case CMD_BIND_VERTEX_BUFFERS: case CMD_BIND_UNIFORM_BUFFERS: case CMD_BIND_STORAGE_BUFFERS:
        case CMD_BIND_TEXTURES: case CMD_BIND_IMAGES: case CMD_SET_TEXTURE_POOL: case CMD_SET_SAMPLER_POOL:
        case CMD_SET_VIEWPORTS: case CMD_SET_SCISSORS: case CMD_SET_DEPTH_RANGES: case CMD_SET_BLEND_COLOR:
        case CMD_SET_STENCIL: case CMD_SET_PRIMITIVE_RESTART: case CMD_SET_ALPHA_REF: case CMD_SET_DEPTH_BOUNDS:
        case CMD_SET_POLYGON_OFFSET: case CMD_SET_LINE_WIDTH: case CMD_SET_POINT_SIZE: case CMD_SET_SAMPLE_MASK:
        case CMD_SET_RENDER_ENABLE: case CMD_CLEAR_DEPTH_STENCIL: case CMD_CLEAR_BUFFER: case CMD_UPDATE_UNIFORM_BUFFER:
        case CMD_FENCE_SYNC: case CMD_WAIT_SYNC: case CMD_BARRIER: case CMD_SIGNAL_EVENT: case CMD_WAIT_EVENT:
        case CMD_REPORT_COUNTER: case CMD_SET_COPY_STRIDES: case CMD_SET_DEPTH_CLAMP: case CMD_BIND_TEXTURES_DEFERRED:
            break;
        default:
            // Copies, dispatches, clear-texture, discard, draw-texture: can change targets / pass state in ways this
            // light scan does not model. Stop and keep the pass at baseline.
            s->ok = false;
            return;
        }
        p += r->size;
    }
}
static int pass_scan_draws(uint64_t handle, int depth) {
    int n = 0; uint64_t p = handle;
    for (int steps = 0; steps < 200000 && p; steps++) {
        const CmdRec *r = (const CmdRec *)(uintptr_t)p;
        if (r->size < sizeof(CmdRec) || r->op >= CMD_COUNT) return n;
        switch (r->op) {
        case CMD_END: case CMD_SET_RENDER_TARGETS: return n;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL:
            if (depth < 8) { const uint64_t *h = (const uint64_t *)r->extra; for (uint64_t i = 0; i < r->x[0]; i++) n += pass_scan_draws(h[i], depth + 1); }
            break;
        case CMD_DRAW_ARRAYS: case CMD_DRAW_ELEMENTS: case CMD_DRAW_ARRAYS_INDIRECT: case CMD_DRAW_ELEMENTS_INDIRECT: n++; break;
        default: break;
        }
        p += r->size;
    }
    return n;
}
static void gbuf_prune_after_clear(VkRenderingAttachmentInfo *ca, uint32_t cleared_at_load, bool main_gbuf) {
    if (!main_gbuf || !gbuf_prune_on() || !g_vk.load_store_none || naliases) return;
    GbufScan s = {.prog = st.program, .chmask = st.channel_mask, .written = 0, .ok = true, .stop = false};
    if (g_cur_rec) gbuf_scan_list((uint64_t)(uintptr_t)g_cur_rec, &s, 0);
    if (!s.ok) {
        gb_prune_unknown++;
        static int una;
        if (gbuf_log_on() && una++ < 12)
            LOG("[gbuf] scan unknown frame %llu: pass has an unmodelled op or uncached program (keep baseline)\n",
                (unsigned long long)renderer_present_count());
        return;
    }
    uint32_t touched = s.written | cleared_at_load;
    uint32_t drop = 0;
    bool do_null = gbuf_null_on();
    for (int i = 0; i < (int)pass_ncolor && i < 8; i++) {
        if (!ca[i].imageView || (pass_dup_null & (1u << i)) || (touched & (1u << i))) continue;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_NONE;
        if (do_null) {
            ca[i].imageView = VK_NULL_HANDLE;
            pass_color[i] = VK_FORMAT_UNDEFINED;
            pass_dup_null |= 1u << i;
        }
        drop |= 1u << i;
    }
    if (!drop) return;
    gb_prune_passes++;
    for (uint32_t d = drop; d; d &= d - 1) gb_prune_slots++;
    if (gbuf_log_on() || gb_prune_logs++ < 8 || (gb_prune_passes % 600) == 0)
        LOG("[gbuf] prune frame %llu pass %ux%u touched=%#x drop=%#x%s (passes=%llu slots=%llu unknown=%llu)\n",
            (unsigned long long)renderer_present_count(), pass_w, pass_h, touched, drop, do_null ? " [null]" : "",
            (unsigned long long)gb_prune_passes, (unsigned long long)gb_prune_slots, (unsigned long long)gb_prune_unknown);
}

// (C4, 2026-12-24) Pass attachment view memo: a render target's writable view is resolved once per (texture, backend,
// view struct, frame, vk_view_gen) instead of on every pass it is attached to. LARECOMP_PASS_VIEW_CACHE=0 disables.
static VkImageView pass_view_cached(NvnTexture *t, const NvnTextureView *v, int has_v) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_PASS_VIEW_CACHE"); on = e && *e && atoi(e) != 0; }
    if (!on) return vk_view(t, v, has_v, true, TEXTYPE_2D);
    enum { PVC_SLOTS = 32 };
    static struct { NvnTexture *t; void *be; uint64_t frame; uint32_t gen; NvnTextureView v; int has; VkImageView view; } c[PVC_SLOTS];
    extern uint32_t vk_view_gen;
    NvnTextureView vv = {0};
    if (has_v && v) vv = *v;
    uint64_t frame = renderer_present_count();
    uint64_t h = (uintptr_t)t * 0x9E3779B97F4A7C15ull ^ (uintptr_t)t->backend * 0xC2B2AE3D27D4EB4Full ^
                 (frame << 17) ^ vk_view_gen ^ (uint64_t)has_v * 0x94D049BB133111EBull ^ hash_words(0, &vv, sizeof vv);
    uint32_t s = (uint32_t)((h ^ (h >> 32)) & (PVC_SLOTS - 1));
    if (c[s].t == t && c[s].be == t->backend && c[s].frame == frame && c[s].gen == vk_view_gen && c[s].has == has_v &&
        (!has_v || !memcmp(&c[s].v, &vv, sizeof vv)))
        return c[s].view;
    VkImageView view = vk_view(t, v, has_v, true, TEXTYPE_2D);
    c[s] = (typeof(c[s])){t, t->backend, frame, vk_view_gen, vv, has_v, view};
    return view;
}

static void begin_pass(void) {
    if (in_pass && !st.rt_dirty) return;
    pipeline_dirty = true;
    uint64_t p3_t0 = prof ? plat_now_ns() : 0;
    if (in_pass) vk_end_pass();
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_end += x_ - p3_t0; p3_t0 = x_; }

    bool gbuf_candidate = false;
    pass_vrs = false;
    pass_fg_depth = NULL;
    pass_rt_depth = pass_rt_normal = pass_rt_mat = NULL;
    if (st.rt.depth && st.rt.ncolor >= 3 && st.rt.color[0] && vk_texture_scale_group(st.rt.color[0]) == RS_SCENE) {
        g_scene_frame = renderer_present_count();
        // RT-P2a: only the main scene G-buffer (full-res D32_SFLOAT depth + R8G8B8A8_UNORM normal).  BOTW also renders
        // a half-res secondary RS_SCENE pass (X8_D24_UNORM depth + B10G11R11_UFLOAT normal); that one is not the
        // image the upscaler composites, and XEG VisibleMask does not support its normal format.
        TexBackend *rt_d = st.rt.depth->backend;
        TexBackend *rt_n = st.rt.color[3] && st.rt.color[3]->backend ? st.rt.color[3]->backend : NULL;
        gbuf_candidate = rt_d && rt_n && rt_d->format == VK_FORMAT_D32_SFLOAT && rt_n->format == VK_FORMAT_R8G8B8A8_UNORM;
        if (gbuf_candidate) {
            pass_fg_depth = rt_d;  // OHOS frame generation: main scene G-buffer depth (copied at pass end)
            vrs_static_rate();
            if (g_vk.vrs && vrs_rate_w > 0 && rt_d->width >= 16 && rt_d->height >= 16) {
                int minD = vrs_min_draws();
                if (minD > 0) {
                    int nd = g_cur_rec ? pass_scan_draws((uint64_t)(uintptr_t)g_cur_rec, 0) : 0;
                    pass_vrs = nd >= minD;
                    static int vrs_scan_logs;
                    if (vrs_scan_logs++ < 12)
                        LOG("[vrs] pass scan: draws=%d min=%d -> %s\n", nd, minD, pass_vrs ? "2x2" : "1x1");
                } else pass_vrs = true;
            }
            if (ohos_rt_render_scene_begin()) {  // OHOS ray tracing: capture draws of this G-buffer pass
                pass_rt_depth = rt_d;
                pass_rt_normal = rt_n;
                pass_rt_mat = st.rt.color[0]->backend;  // material-class target (water = 22 via rt_water_material)
            }
        }
        static float last_w, last_h;  // (LARECOMP_LOG_SCENE=1: the game's dynamic resolution, the G-buffer's size)
        static int log_scene = -1;
        if (log_scene < 0) log_scene = getenv("LARECOMP_LOG_SCENE") != NULL;
        if (log_scene && (st.viewport[0][2] != last_w || st.viewport[0][3] != last_h))
            LOG("[scene] frame %llu: viewport %.0f x %.0f of %u x %u\n", (unsigned long long)g_scene_frame, st.viewport[0][2],
                st.viewport[0][3], st.rt.color[0]->width, st.rt.color[0]->height);
        last_w = st.viewport[0][2], last_h = st.viewport[0][3];
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    {   // LARECOMP_VK_ASYNC: the GPU starts on a frame while the render thread still translates the rest of it - a
        // submission at a pass boundary (no pass split: on a tiler that would store and reload its tiles) once
        // LARECOMP_VK_CHUNK_US of translation has gone by. Translating a whole frame and then running it on the GPU
        // (~6 + ~11 ms) was the frame's critical path: the game waits on the previous frame's fence.
        extern bool vk_async_on(void);
        static long chunk = -1;
        if (chunk < 0) {
            // (not on Qualcomm's driver: its render thread is slow - ~12 ms a frame in the copy mode - so the GPU sat
            // idle between the chunks, and the game, timing its frames on the GPU from start to end, saw the gaps as
            // GPU time and stayed at 30 even indoors; a whole frame at once, it chose 60 there)
            extern bool vk_driver_is_qualcomm(void);
            const char *e = getenv("LARECOMP_VK_CHUNK_US");
            chunk = e ? atol(e) : (vk_driver_is_qualcomm() || vk_driver_is_maleoon()) ? 0 : 2000;
        }
        extern int vk_ab(const char *what);
        long ch = chunk > 0 && AB("chunk") == 1 ? 500 : chunk;

        {   // LARECOMP_VK_FIRST_PART=<draws> (0 off, the default): the frame's first submission goes out at the first pass
            // boundary after that many draws. BOTW waits for frame N's GPU before it submits N+1, so how soon the GPU
            // starts on a frame is set by its first part; Peanuts Native cut its parts to 150 draws (Thor, BOTW field
            // 47.6 -> 52.7 fps). Only at pass boundaries: a split inside a pass makes Turnip draw the larger parts in GMEM,
            // and a pass reading its own attachment goes wrong (Peanuts 0e3f5d8f, shrine interiors). Under
            // LARECOMP_AB=<n>:firstpart it is on (150 if unset) in the odd stretches only.
            static long first = -1;
            if (first < 0) {
                const char *e = getenv("LARECOMP_VK_FIRST_PART");
                first = e ? atol(e) : 0;
            }
            long f = first;
            int fab = AB("firstpart");
            if (fab >= 0) f = fab == 1 ? (first > 0 ? first : 150) : 0;
            if (f > 0 && !frame_part_done && frame_draws >= (unsigned)f && vk_async_on() && !no_chunks_now()) {
                static int logged;
                if (!logged++) LOG("[vk] first part: submitted after %u draws (LARECOMP_VK_FIRST_PART=%ld)\n", frame_draws, f);
                frame_part_done = true;
                submit_profiled_split(GP_FIRST_PART);
                ch = 0;
            }
        }
        if (ch > 0 && vk_async_on() && last_submit_ns && SDL_GetTicksNS() - last_submit_ns > (uint64_t)ch * 1000 && !no_chunks_now())
            submit_profiled_split(GP_PASS_CHUNK);
    }
#endif
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_chunk += x_ - p3_t0; p3_t0 = x_; }
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_bc_shadows_resolve(st.rt.color, st.rt.cview, st.rt.has_cview, st.rt.ncolor);  // (BC textures drawn into before: decoded, unless this pass draws on)
#endif
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_bc += x_ - p3_t0; p3_t0 = x_; }
    st.rt_dirty = false;
    VkCommandBuffer cb;
    if (prof) {
        uint64_t t_ = plat_now_ns();
        cb = vk_cmd();
        uint64_t x_ = plat_now_ns();
        prof3_cmd += x_ - t_;
        p3_t0 = x_;
    } else {
        cb = vk_cmd();
    }
    static int no_barrier = -1;  // (LARECOMP_VK_NO_PASS_BARRIER=1: none - unsafe, a measurement of what it costs)
    if (no_barrier < 0) no_barrier = getenv("LARECOMP_VK_NO_PASS_BARRIER") != NULL;
    extern int vk_ab(const char *what);
    if (!no_barrier && AB("nobarrier") != 1) {
        vk_pass_barrier(cb);  // passes, copies and dispatches see each other's results (full or scoped)
        if (prof > 0) prof_pass_bar_emitted++;
    } else if (prof > 0) {
        prof_pass_bar_skipped++;
    }
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_bar += x_ - p3_t0; p3_t0 = x_; }
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    GpAttachments *row = NULL;
    if (g_gpuprof_frame) {
        int index = gp_n;
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
        if (gp_n == index + 1) row = gp_attachment_row(index);
    }
    {   // one scale for the pass: attachments the size of a scaled one are scaled too (BOTW's G-buffer mixes
        // targets the scaling rule takes and ones it does not; the unscaled ones got only part of the pass)
        NvnTexture *all[9];
        int n = 0;
        for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) all[n++] = st.rt.color[i];
        if (st.rt.depth) all[n++] = st.rt.depth;
        for (int i = 0; i < n; i++) {
            if (!renderer_texture_scalable(all[i])) continue;
            for (int k = 0; k < n; k++)
                if (all[k]->width == all[i]->width && all[k]->height == all[i]->height) vk_make_scalable_like(all[k], all[i]);
            break;
        }
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    {   extern NvnTexture *g_pass_t0; extern int g_pass_layer;
        g_pass_t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        g_pass_layer = st.rt.ncolor && st.rt.has_cview[0] && (st.rt.cview[0].setmask & 2) ? st.rt.cview[0].min_layer : 0;
        if (st.rt.ncolor && st.rt.has_cview[0] && (st.rt.cview[0].setmask & 1) && st.rt.cview[0].base_level) g_pass_layer = -1;  // (mips: not these)
    }
    wb_npass = 0;
    uint32_t unowned_slots = 0, unowned_wb = 0;
    uint32_t att_ew[8] = {0}, att_eh[8] = {0};
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        TexBackend *b0 = t->backend;
        bool was_unowned = !b0 || !b0->gpu_owned;
        for (int j = 0; !was_unowned && unowned_slots && j < i && j < 8; j++)
            if (st.rt.color[j] == t && ((unowned_slots >> j) & 1)) was_unowned = true;
        if (was_unowned && i < 8) unowned_slots |= 1u << i;
        if (lv) vk_tex_upload_for_mips(t);
        VkFormat vf = VK_FORMAT_UNDEFINED;  // the attachment's format and extent
        uint32_t ew = 0, eh = 0;
        VkImageView v = VK_NULL_HANDLE;
#if defined(__ANDROID__) || defined(__OHOS__)
        TexBackend *ba = t->backend;
        if (!ba) { (void)renderer_is_gpu_owned(t); ba = t->backend; }
        if (st.rt.has_cview[i])  // (a decoded BC texture drawn into as blocks: its shadow image)
            v = vk_bc_shadow_view(t, &st.rt.cview[i], &vf, &ew, &eh);
        if (!v && ba && ba->bc_astc_mode != VK_BC_ASTC_NONE) {
            // ASTC images lack COLOR_ATTACHMENT_BIT; non-shadow draws/clears cannot target them directly.
            static int nlog;
            if (nlog++ < 4) LOG("[vk] target %ux%u (nvn %#x) drawn into without BC shadow: skipped (ASTC mode %u)\n",
                                t->width, t->height, t->format, ba->bc_astc_mode);
            continue;
        }
        if (v) vk_tex(t, true);
#endif
        renderer_mark_gpu_owned(t);
        bool bc_shadow = v != VK_NULL_HANDLE;
        if (!v) v = pass_view_cached(t, &st.rt.cview[i], st.rt.has_cview[i]);
        TexBackend *b = t->backend;
        if (!v) continue;
        if (!vf) {
            bool view_fmt = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4);
            if (view_fmt && vk_format(t->format) != b->format && rt_kind(st.rt.cview[i].format) != rt_kind(t->format)) {
                // Through a view of another output type (the draws' shaders follow it: rt_format) into an image made
                // in another format (ASTC / BC decoded, no shadow): outputs of the wrong type are undefined - not drawn.
                static int nlog;
                if (nlog++ < 4) LOG("[vk] target %ux%u (nvn %#x) drawn into as nvn %#x: not drawn (image format %d)\n",
                                    t->width, t->height, t->format, st.rt.cview[i].format, b->format);
                continue;
            }
            vf = view_fmt && vk_format(t->format) == b->format ? vk_format(st.rt.cview[i].format) : b->format;
            ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        }
        ca[i].imageView = v;
        if (i < 8) { att_ew[i] = ew; att_eh[i] = eh; }
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if ((renderer_texture_first_write(t) || fresh) && !bc_shadow) {  // (a shadow holds the blocks: bc_shadow_fill)
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = vf;
        if (wb_eligible(t, b, lv)) {
            if (!(st.rt.has_cview[i] && ((st.rt.cview[i].setmask & ~3u) || st.rt.cview[i].min_layer)))
                wb_pass[wb_npass++] = t;  // (a view of its level 0 / layer 0 only)
            if (was_unowned && i < 8) unowned_wb |= 1u << i;
        }
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    // The same image in two color slots: only the one the draws write stays bound. BOTW's G-buffer binds its albedo and
    // normals targets twice each (slots 1/2, 3/4), writing one slot of each pair (channel mask f0f0f0ff); a tiler keeps
    // a copy per slot and stores both at the end of the pass - on Qualcomm's driver the masked slot's stale copy landed
    // last: no albedo, Link a black silhouette, the scene only fog. (A later draw writing a dropped slot: a new pass.)
    pass_dup_null = 0;
    for (int i = 1; i < st.rt.ncolor; i++)
        for (int j = 0; j < i && ca[i].imageView; j++) {
            if (ca[j].imageView != ca[i].imageView) continue;
            bool wi = (st.channel_mask >> (i * 4)) & 0xF, wj = (st.channel_mask >> (j * 4)) & 0xF;
            int drop = wj || !wi ? i : j;
            ca[drop].imageView = VK_NULL_HANDLE;
            pass_color[drop] = VK_FORMAT_UNDEFINED;
            pass_dup_null |= 1u << drop;
        }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = pass_view_cached(st.rt.depth, &st.rt.dview, st.rt.has_dview);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) { pass_sx = pass_sy = 1; minw = minh = 16; }
    pass_w = minw; pass_h = minh;
    // A pass that begins with clears of whole attachments (BOTW's G-buffer, its light buffers): their load operations
    // clear instead. Loaded and then cleared by vkCmdClearAttachments, a tiler read each attachment from memory into
    // every bin first, for nothing. Only the clears right at the start, one after another (the same scissor), each over
    // the whole render area with every channel, and none while copy aliases wait for a write (alias_before_write runs
    // at each clear). From TOTKRecompAndroid (GPU 18.4 -> 18.1 ms there). LARECOMP_NO_CLEAR_LOAD=1: off;
    // LARECOMP_AB=<n>:clrload, side 0: as before.
    nlclear = 0;
    uint32_t cleared_at_load = 0;
    {
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_CLEAR_LOAD") != NULL;
        const CmdRec *q = g_cur_rec;
        if (!off && AB("clrload") != 0 && !naliases && q && (q->op == CMD_CLEAR_COLOR || q->op == CMD_CLEAR_DEPTH_STENCIL) &&
            w && minw != UINT32_MAX) {
            float s0 = vp_sx, s1 = vp_sy, s2 = vp_ox, s3 = vp_oy;
            vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
            VkRect2D rc = scissor_rect();
            vp_sx = s0; vp_sy = s1; vp_ox = s2; vp_oy = s3;
            bool whole = rc.offset.x == 0 && rc.offset.y == 0 && rc.extent.width >= minw && rc.extent.height >= minh;
            uint32_t done = 0;  // (colour slots bits 0-7, depth 8, stencil 9: one clear each)
            for (int k = 0; whole && k < 16 && q->size; k++) {
                uint32_t asp = 0;
                if (q->op == CMD_CLEAR_COLOR) {
                    int idx = (int)q->x[0];
                    if (idx < 0 || idx >= (int)pass_ncolor || !ca[idx].imageView || (q->x[2] & 0xF) != 0xF || (done >> idx & 1)) break;
                    ca[idx].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    memcpy(ca[idx].clearValue.color.float32, q->extra, 16);
                    done |= 1u << idx;
                    asp = 1;
                } else if (q->op == CMD_CLEAR_DEPTH_STENCIL) {
                    bool dz = q->x[0] != 0 && has_d && !(done >> 8 & 1);
                    bool sz = has_s && st.rt.depth && renderer_format_has_stencil(st.rt.depth->format) && q->x[2] != 0 &&
                              (q->x[2] & 0xFF) == 0xFF && !(done >> 9 & 1);
                    if (q->x[0] != 0 && !dz) break;  // (a depth clear it can't take: left to vkCmdClearAttachments, and the rest)
                    if (dz) { da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.clearValue.depthStencil.depth = q->f[0]; done |= 1u << 8; asp |= 1; }
                    if (sz) { sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue.depthStencil.stencil = (uint32_t)q->x[1]; done |= 1u << 9; asp |= 2; }
                    if (!asp) break;
                } else break;
                lclear[nlclear].rec = q, lclear[nlclear].aspects = asp, nlclear++;
                q = (const CmdRec *)((const uint8_t *)q + q->size);
            }
            // The clear scanner distinguishes depth and stencil; feedback tracks their shared image.
            cleared_at_load = (done & 0xffu) | ((done >> 8) ? 1u << 8 : 0);
        }
    }
    gbuf_prune_after_clear(ca, cleared_at_load, gbuf_candidate);
    if (unowned_wb) {
        for (uint32_t i = 0; i < pass_ncolor && i < 8; i++) {
            if (!((unowned_wb >> i) & 1) || !ca[i].imageView) continue;
            if (ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && att_ew[i] <= minw && att_eh[i] <= minh) continue;
            if (vk_tex_upload_for_load(st.rt.color[i])) {
                bool armed_inplace = false;
                for (int k = 0; k < ninplace; k++) armed_inplace |= inplace_tex[k] == st.rt.color[i];
                if (!armed_inplace) snapshots_invalidate_for(st.rt.color[i], "cpu-upload");
            }
        }
    }
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    {   // A destroyed view reaching the driver (#176, Mali: a crash in vkCmdBeginRendering after ~30 min): say which
        // (textures.c vk_view_is_dead; LARECOMP_CHECK_VIEWS=0 off)
        extern bool vk_view_is_dead(VkImageView v);
        static int nlog;
        int bad = -1;
        for (uint32_t i = 0; i < pass_ncolor && bad < 0; i++) if (vk_view_is_dead(ca[i].imageView)) bad = (int)i;
        if (bad < 0 && has_d && vk_view_is_dead(da.imageView)) bad = 8;
        if (bad < 0 && has_s && vk_view_is_dead(sa.imageView)) bad = 9;
        if (bad >= 0) {
            NvnTexture *t = bad < 8 ? st.rt.color[bad] : st.rt.depth;
            TexBackend *b = t ? t->backend : NULL;
            if (nlog++ < 50)
                LOG("[vk] DEAD VIEW in a pass: slot %d tex %p addr %llx %ux%u nvn %#x backend %p image %p frame %llu\n", bad,
                    (void *)t, t ? (unsigned long long)t->addr : 0ull, t ? t->width : 0, t ? t->height : 0, t ? t->format : 0,
                    (void *)b, b ? (void *)b->image : NULL, (unsigned long long)vk_frame_counter());
        }
    }
    vk_pass_ring_note(pass_dup_null, nfeedback, ninplace);  // (a crash report's last passes: rpcompat.c)
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_att += x_ - p3_t0; p3_t0 = x_; }
    // Zihao Step 1: the pass as the renderer actually begins it (dropped duplicate slots stay empty: ca[i].imageView
    // is VK_NULL_HANDLE there; depth / stencil as the plan's depth attachment; load ops after clear-at-load; viewport
    // and scissor as the draws get them). The executor judges the next subpass of a merged render pass from it.
    ZihaoPassDesc zd;
    int zd_ok = 0;
    if (zihao_step1_on()) {
        memset(&zd, 0, sizeof zd);
        zd.width = pass_w;
        zd.height = pass_h;
        zd.samples = (uint8_t)(pass_samples > 255 ? 255 : pass_samples);
        zd.ncolor = (uint8_t)(pass_ncolor > 8 ? 8 : pass_ncolor);
        for (uint32_t i = 0; i < pass_ncolor && i < 8; i++) {
            NvnTexture *zt = st.rt.color[i];
            if (!ca[i].imageView || !zt) continue;  // (dropped duplicate slot, or no target bound)
            uint32_t zf = (uint32_t)pass_color[i];
            zd.color[i].res = zihao_tex_res(zt, st.rt.has_cview[i] ? &st.rt.cview[i] : NULL, st.rt.has_cview[i], zf, 1);
            zd.color[i].vkfmt = zf;
            zd.color[i].fmt = zihao_step1_fmt_vk_log(zf);
            zd.color[i].load = ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD ? ZIHAO_LOAD_LOAD
                               : ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? ZIHAO_LOAD_CLEAR
                                                                               : ZIHAO_LOAD_DONT_CARE;
            zd.color[i].store = ca[i].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE ? ZIHAO_STORE_DONT_CARE : ZIHAO_STORE_STORE;
            if (ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
                memcpy(zd.color[i].clear_color, ca[i].clearValue.color.float32, sizeof zd.color[i].clear_color);
        }
        if ((has_d || has_s) && st.rt.depth) {
            uint32_t zf = (uint32_t)(pass_depth != VK_FORMAT_UNDEFINED ? pass_depth : pass_stencil);
            zd.depth.res = zihao_tex_res(st.rt.depth, st.rt.has_dview ? &st.rt.dview : NULL, st.rt.has_dview, zf, 2);
            zd.depth.vkfmt = zf;
            zd.depth.fmt = zihao_step1_fmt_vk_log(zf);
            VkAttachmentLoadOp zl = has_d ? da.loadOp : sa.loadOp;
            VkAttachmentStoreOp zs = has_d ? da.storeOp : sa.storeOp;
            zd.depth.load = zl == VK_ATTACHMENT_LOAD_OP_LOAD ? ZIHAO_LOAD_LOAD
                            : zl == VK_ATTACHMENT_LOAD_OP_CLEAR ? ZIHAO_LOAD_CLEAR
                                                                 : ZIHAO_LOAD_DONT_CARE;
            zd.depth.store = zs == VK_ATTACHMENT_STORE_OP_DONT_CARE ? ZIHAO_STORE_DONT_CARE : ZIHAO_STORE_STORE;
            if (zl == VK_ATTACHMENT_LOAD_OP_CLEAR) {
                zd.depth.clear_depth = da.clearValue.depthStencil.depth;
                zd.depth.clear_stencil = has_s ? sa.clearValue.depthStencil.stencil : da.clearValue.depthStencil.stencil;
            }
        }
        {   // viewport / scissor in target pixels (anything not reduced to one rectangle here is MIXED: conservative).
            // The scissor is the one the draws get: scissor_rect() with the pass's scale / origin.
            float zsx = pass_sx, zsy = pass_sy;
            float zvx = st.viewport[0][0] * zsx, zvy = st.viewport[0][1] * zsy, zvw = st.viewport[0][2] * zsx, zvh = st.viewport[0][3] * zsy;
            if (!(zvw > 0) || !(zvh > 0)) {
                zd.view_kind = ZIHAO_VIEW_MIXED;
            } else if (zvx <= 0.5f && zvy <= 0.5f && zvw >= (float)pass_w - 0.5f && zvh >= (float)pass_h - 0.5f) {
                zd.view_kind = ZIHAO_VIEW_FULL;
            } else {
                zd.view_kind = ZIHAO_VIEW_RECT;
                zd.view.x = (int32_t)floorf(zvx);
                zd.view.y = (int32_t)floorf(zvy);
                zd.view.w = (int32_t)ceilf(zvx + zvw) - zd.view.x;
                zd.view.h = (int32_t)ceilf(zvy + zvh) - zd.view.y;
            }
            float osx = vp_sx, osy = vp_sy, oox = vp_ox, ooy = vp_oy;
            vp_sx = pass_sx, vp_sy = pass_sy, vp_ox = 0, vp_oy = 0;
            VkRect2D zrc = scissor_rect();
            vp_sx = osx, vp_sy = osy, vp_ox = oox, vp_oy = ooy;
            if (zrc.offset.x == 0 && zrc.offset.y == 0 && zrc.extent.width >= pass_w && zrc.extent.height >= pass_h) {
                zd.scissor_kind = ZIHAO_VIEW_FULL;
            } else if (zrc.offset.x >= 0 && zrc.offset.y >= 0 && zrc.extent.width <= (uint32_t)pass_w && zrc.extent.height <= (uint32_t)pass_h) {
                zd.scissor_kind = ZIHAO_VIEW_RECT;
                zd.scissor.x = zrc.offset.x;
                zd.scissor.y = zrc.offset.y;
                zd.scissor.w = (int32_t)zrc.extent.width;
                zd.scissor.h = (int32_t)zrc.extent.height;
            } else {
                zd.scissor_kind = ZIHAO_VIEW_MIXED;
            }
        }
        zd_ok = 1;
    }
    if (!vk_begin_rendering_ex(cb, &ri, pass_color, pass_depth != VK_FORMAT_UNDEFINED ? pass_depth : pass_stencil,
                               (VkSampleCountFlagBits)pass_samples, true)) {
        if (prof) prof3_begin += plat_now_ns() - p3_t0;
        return;
    }
    if (prof) { uint64_t x_ = plat_now_ns(); prof3_begin += x_ - p3_t0; p3_t0 = x_; }
    if (g_vk.vrs) {
        VkExtent2D fs = {pass_vrs ? (uint32_t)vrs_rate_w : 1u, pass_vrs ? (uint32_t)vrs_rate_h : 1u};
        VkFragmentShadingRateCombinerOpKHR comb[2] = {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
                                                      VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR};
        vkCmdSetFragmentShadingRateKHR(cb, &fs, comb);
        static int vrs_logged;
        if (pass_vrs && !vrs_logged)
            LOG("[vrs] static %ux%u active on main scene G-buffer pass %ux%u\n", fs.width, fs.height, minw, minh), vrs_logged = 1;
    }
    memset(pass_cview_vk, 0, sizeof pass_cview_vk);
    for (uint32_t i = 0; i < pass_ncolor && i < 8; i++) pass_cview_vk[i] = ca[i].imageView;
    if (zd_ok) zihao_step1_pass_begin(&zd);
#if defined(__ANDROID__) || defined(__OHOS__)
    if (mali_tile_stats) {
        unsigned colors = 0, loads = 0;
        for (uint32_t i = 0; i < pass_ncolor; i++) {
            if (!ca[i].imageView) continue;
            colors++;
            loads += ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        mali_mrt_pass = colors >= 3 && has_d;
        mali_pass_feedback = false;
        if (mali_mrt_pass) {
            atomic_fetch_add_explicit(&mali_tiles.mrt_passes, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&mali_tiles.mrt_color_loads, loads, memory_order_relaxed);
        }
    }
#endif
    if (g_debug_frame) pass_dump_b = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->backend : NULL;
    pass_dump_layer = ~0u;
    if (g_debug_frame && !pass_dump_b && st.rt.depth && st.rt.depth->backend) {  // depth only (shadow maps)
        pass_dump_b = st.rt.depth->backend;
        pass_dump_layer = st.rt.has_dview && (st.rt.dview.setmask & 2) ? st.rt.dview.min_layer : 0;
    }
    {   extern uint64_t nvn_watch_texaddr(void);
        uint64_t wa = nvn_watch_texaddr();
        for (int i = 0; wa && i < st.rt.ncolor; i++)
            if (st.rt.color[i] && st.rt.color[i]->addr <= wa && wa < st.rt.color[i]->addr + tegra_total_size(&st.rt.color[i]->layout))
                LOG("[watch] frame %llu: render target %d %ux%ux%u fmt %#x target %u at %llx (%p) view %d setmask %#x layer %u+%u level %u\n",
                    (unsigned long long)renderer_present_count(), i, st.rt.color[i]->width, st.rt.color[i]->height,
                    st.rt.color[i]->depth, st.rt.color[i]->format, st.rt.color[i]->target, (unsigned long long)st.rt.color[i]->addr,
                    (void *)st.rt.color[i], st.rt.has_cview[i], st.rt.cview[i].setmask, st.rt.cview[i].min_layer,
                    st.rt.cview[i].num_layers, st.rt.cview[i].base_level);
    }
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    pass_written = cleared_at_load;
    pass_att_used = 0;
    gp_current = row;
    if (row) gp_attachments_begin(row, &ri, pass_color, pass_depth, pass_stencil, pass_samples, pass_dup_null, nlclear);
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
    if (prof) prof3_post += plat_now_ns() - p3_t0;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static bool g_wide_backdrop;  // (this draw is a layout pane showing a target widened to the window: cbuf_info, scissor_rect)
static bool g_off_layout;  // (this draw is a menu layout's pane placed past the 16:9 screen's sides: scissor_rect)
extern void widescreen_map_seen(void);
extern bool widescreen_map_open(float wide);
extern bool widescreen_map_centred(float wide);
extern bool widescreen_center_map(void);

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    float sx = vp_sx, sy = vp_sy, ox = vp_ox, oy = vp_oy;
    {   // The minimap group up top (widescreen.c widescreen_hud_top) and narrow world HUD edge anchors
        // (widescreen_hud_anchor): move scissors alongside their panes in guest target coordinates before scaling.
        extern float widescreen_hud_top(float x, float y);
        extern float widescreen_hud_anchor(float x, float y);
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (t0 && vk_texture_scale_group(t0) == RS_OUT && sw < 16384 && sh < 16384 &&
            !(x <= 0 && y <= 0 && x + sw >= (int)t0->width && y + sh >= (int)t0->height)) {
            float k = t0->height / 720.0f;  // (target pixels a layout unit)
            float lx = (x + sw * 0.5f - t0->width * 0.5f) / k, ly = (t0->height * 0.5f - (y + sh * 0.5f)) / k;
            float dy = widescreen_hud_top(lx, ly) + widescreen_hud_anchor(lx, ly);
            if (dy != 0) y -= (int)lroundf(dy * k);
        }
    }
    {   // Widescreen (1.8.2): the HUD's camera widens with the scene's (widescreen.c rt_persp_update), which puts the 16:9
        // layout in the centred 16:9 part of the wide final image - a scissor of part of that image (the minimap's) goes
        // there too: scaled straight across, it cut the minimap's left half off
        extern bool widescreen_ui_centred(void);
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        if (t0 && !ox && !oy && fabsf(sx - sy) > 0.01f * sy && !(x <= 0 && y <= 0 && x + sw >= (int)t0->width && y + sh >= (int)t0->height) &&
            widescreen_ui_centred() && vk_texture_scale_group(t0) == RS_OUT) {
            // (and moves with the HUD's panes out to the edge: widescreen_hud_shift, in 1280-wide layout units)
            extern float widescreen_hud_shift(float x, float y);
            extern float widescreen_factor(void);
            float k = t0->width / 1280.0f, g = widescreen_factor();
            x += (int)lroundf(widescreen_hud_shift(((float)x + sw * 0.5f - t0->width * 0.5f) / k,
                                                   (t0->height * 0.5f - (y + sh * 0.5f)) / (t0->height / 720.0f)) * k);
            if (widescreen_map_open(g)) {  // (the map's clips spread out with its stretched terrain: width for wide, height for tall)
                if (g > 1.001f) {
                    if (widescreen_map_centred(g)) {}  // (centred at 16:9: nothing spread)
                    else {
                    float c = (x + sw * 0.5f - t0->width * 0.5f) * g;
                    sw = (int)lroundf(sw * g), x = (int)lroundf(t0->width * 0.5f + c - sw * 0.5f);
                    }
                } else if (g < 0.999f && !widescreen_center_map()) {
                    float c = (y + sh * 0.5f - t0->height * 0.5f) / g;
                    sh = (int)lroundf(sh / g), y = (int)lroundf(t0->height * 0.5f + c - sh * 0.5f);
                }
            }
            float u = fminf(sx, sy);
            ox = ((float)w - t0->width * u) * 0.5f, oy = ((float)h - t0->height * u) * 0.5f;
            sx = sy = u;
        }
    }
    if (sx != 1 || sy != 1 || ox != 0 || oy != 0) {
        double x0 = floor(x * (double)sx + ox), y0 = floor(y * (double)sy + oy);
        double x1 = ceil(((double)x + sw) * sx + ox), y1 = ceil(((double)y + sh) * sy + oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    {   // ... and in the menus (pause, map) their layouts' panes and text stay in the 16:9 screen's part: pieces it
        // never shows (a black box right of the inventory's item description, the pages sliding in and out). The panes
        // as wide as the layout (the bars across the top and bottom) and the pictures of the world reach past it
        // (g_off_layout, draw_)
        extern bool widescreen_ui_centred(void);
        extern bool widescreen_in_menu(void);
        extern float widescreen_factor(void);
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        float g = widescreen_factor();
        if (t0 && g_off_layout && g > 1.001f && widescreen_ui_centred() && widescreen_in_menu() && !widescreen_map_open(g) &&
            vk_texture_scale_group(t0) == RS_OUT) {
            int b0 = (int)floorf(w * (1 - 1 / g) * 0.5f), b1 = w - b0;
            if (x < b0) { sw -= b0 - x; x = b0; }
            if (x + sw > b1) sw = b1 - x;
        }
    }
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    vkCmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    vkCmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
// (the last two are extended dynamic state 2's: without it, pipeline state - PipeKey.prim_restart, depth bias always on;
// without extended dynamic state at all, the eight before them too - PipeKey.fx, clear_pipeline)
#define NDYN_CORE 7  // (Vulkan 1.0's, the first ones above)
#define NDYN (!g_vk.eds ? NDYN_CORE : sizeof DYN / sizeof DYN[0] - (g_vk.eds2 ? 0 : 2))
// The pipeline's dynamic states, plus fragment shading rate when VK_KHR_fragment_shading_rate is in use (LARECOMP_VRS).
static uint32_t dyn_states(VkDynamicState *out) {
    uint32_t n = NDYN;
    memcpy(out, DYN, n * sizeof *out);
    if (g_vk.vrs) out[n++] = VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR;
    return n;
}

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    if (g_vk.eds2) vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    if (g_vk.eds2) vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    MIX(g_vk.vrs);

    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkDynamicState cdyn[20];
    uint32_t cndyn = dyn_states(cdyn);
    dy.dynamicStateCount = cndyn;
    dy.pDynamicStates = cdyn;
    if (!g_vk.eds) {  // (no extended dynamic state: as clear() sets them)
        ds.depthTestEnable = ds.depthWriteEnable = depth;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        ds.stencilTestEnable = stencil;
        ds.front = ds.back = (VkStencilOpState){VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS};
    }
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    if (!g_vk.dyn_render) {  // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat_ex(pass_ncolor, pass_color, pass_depth, pass_stencil, ms.rasterizationSamples, true);
        if (!crp) return VK_NULL_HANDLE;
        pi.pNext = rinfo.pNext, pi.renderPass = crp;
    }
    VkPipeline p = VK_NULL_HANDLE;
    if (pcache_create_graphics(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    if (!p) return VK_NULL_HANDLE;
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    begin_pass();
    if (!in_pass) return;
    for (int i = 0; i < nlclear; i++) {  // (done by the pass's load operations: begin_pass - each once)
        if (lclear[i].rec != g_cur_rec) continue;
        uint32_t asp = lclear[i].aspects;
        lclear[i].rec = NULL;
        if (index >= 0 && (asp & 1)) return;
        if (index < 0) {
            if (asp & 1) depth = false;
            if (asp & 2) stencil = false;
            if (!depth && !stencil) return;
        }
    }
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    uint32_t written = index >= 0 && (mask & 0xF) ? 1u << index : 0;
    if ((depth && pass_depth) || (stencil && pass_stencil && (smask & 0xFF))) written |= 1u << 8;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) {
            vkCmdClearAttachments(cb, n, a, 1, &cr);
            if (gp_current)
                for (uint32_t i = 0; i < n; ++i) gp_attachments_clear(gp_current, rect, &a[i]);
            pass_written |= written;
        }
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    ss.known &= ~SS_SETS;  // (another layout: the draws' sets are bound again)
    vkCmdDraw(cb, 3, 1, 0, 0);
    pass_written |= written;
}

// ================================================================== programs
#define MAX_BIND 96
#if defined(__ANDROID__) || defined(__OHOS__)
// Reflection is immutable once a program is published. Partition its bindings once, rather than scanning both
// stages twice per draw. Only metadata is reused: live buffers, texture views and UBO contents are still resolved.
// MAX_BIND bindings: compact spec instead of indexes into the 6 KB Prog::binds array.
// (Batch 1) kind: 0 image (combined/input attachment), 1 uniform buffer, 2 storage buffer.
// (Batch 4) regular[] is partitioned by kind in descriptor_plan; dyn_slot is the precomputed position
// in the sorted dynamic-UBO offset array; cbuf_cls selects the specialised cbuf resolver (0 driver, 1 shader const, 2 game).
typedef struct { uint8_t binding, type, kind, ti; uint8_t dyn_slot, cbuf_cls; } BindSpec;
static inline void ds_mix_pair(uint64_t *h1, uint64_t *h2, uint64_t v) {
    *h1 = (*h1 ^ v) * 0x100000001B3ull; *h1 ^= *h1 >> 29;
    *h2 = (*h2 + v) * 0xFF51AFD7ED558CCDull; *h2 ^= *h2 >> 33;
}
typedef struct {
    BindSpec regular[MAX_BIND], deferred[MAX_BIND];
    int nregular, ndeferred;
    int nimg, nubo, nssbo;  // (Batch 4) regular[] is [images][uniform buffers][storage buffers]
    int ndyn;               // (Batch 4) number of dynamic uniform buffers, precomputed at program publication
    uint8_t dyn_id[MAX_BIND];  // (Batch 4) binding id for each dynamic-offset slot, sorted ascending
    uint64_t meta_h1, meta_h2;  // immutable binding-metadata hash, computed once here
} DescriptorPlan;
static void descriptor_plan(const VkBindingInfo *binds, int count, uint32_t set, DescriptorPlan *plan) {
    BindSpec tmp[MAX_BIND];
    int nt = 0;
    plan->nregular = plan->ndeferred = plan->nimg = plan->nubo = plan->nssbo = plan->ndyn = 0;
    for (int i = 0; i < count; i++) {
        const VkBindingInfo *b = &binds[i];
        if (b->set != set) continue;
        int ubo = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        int img = b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        int kind = img ? 0 : ubo ? 1 : 2;
        BindSpec s = {(uint8_t)b->binding, (uint8_t)b->type, (uint8_t)kind, (uint8_t)(img ? (int)b->binding - 32 : 0), 255,
                      (uint8_t)(ubo && (int)b->binding >= 1 ? 2 : ubo ? 0 : 0)};
        if (ubo && b->binding == 1) s.cbuf_cls = 1;
        if (ubo && b->binding == 0) s.cbuf_cls = 0;
        if ((img && b->binding >= 32) || (ubo && b->binding < 17) || b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            tmp[nt++] = s;
        else if (ubo &&
                 (b->binding == 18 || b->binding == 19 || b->binding == GMAP_BUFFER_INDEX || b->binding == CBPATCH_BUFFER_INDEX ||
                  b->binding == RT_CAP_PARAM_BINDING))
            plan->deferred[plan->ndeferred++] = s;
    }
    // Partition regular bindings by kind: the hot loops then have no per-binding kind branch.
    for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < nt; i++)
            if (tmp[i].kind == pass) {
                plan->regular[plan->nregular++] = tmp[i];
                if (pass == 0) plan->nimg++;
                else if (pass == 1) plan->nubo++;
                else plan->nssbo++;
            }
    // Precompute the sorted dynamic-UBO offset order (binding ascending across regular + deferred) and each
    // binding's slot. This replaces the per-draw insertion sort with direct stores.
    int nd = 0;
    for (int i = 0; i < plan->nregular; i++)
        if (plan->regular[i].kind == 1 && plan->regular[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
            plan->dyn_id[nd++] = plan->regular[i].binding;
    for (int i = 0; i < plan->ndeferred; i++)
        if (plan->deferred[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
            plan->dyn_id[nd++] = plan->deferred[i].binding;
    for (int i = 1; i < nd; i++) {
        uint8_t v = plan->dyn_id[i];
        int k = i;
        while (k > 0 && plan->dyn_id[k - 1] > v) plan->dyn_id[k] = plan->dyn_id[k - 1], k--;
        plan->dyn_id[k] = v;
    }
    plan->ndyn = nd;
    for (int i = 0; i < plan->nregular; i++) {
        BindSpec *b = &plan->regular[i];
        if (b->kind == 1 && b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
            for (int k = 0; k < nd; k++) if (plan->dyn_id[k] == b->binding) { b->dyn_slot = (uint8_t)k; break; }
    }
    for (int i = 0; i < plan->ndeferred; i++) {
        BindSpec *b = &plan->deferred[i];
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
            for (int k = 0; k < nd; k++) if (plan->dyn_id[k] == b->binding) { b->dyn_slot = (uint8_t)k; break; }
    }
    uint64_t h1 = 0, h2 = 0;
    // Keep the metadata hash in the original binding order, so v1 and v2 produce the same descriptor key for the
    // same resolved values (A/B can cross-check cache hits).
    for (int i = 0; i < nt; i++) ds_mix_pair(&h1, &h2, tmp[i].binding | (uint64_t)tmp[i].type << 32);
    for (int i = 0; i < plan->ndeferred; i++) ds_mix_pair(&h1, &h2, plan->deferred[i].binding | (uint64_t)plan->deferred[i].type << 32);
    plan->meta_h1 = h1;
    plan->meta_h2 = h2;
}
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
typedef struct { uint64_t vs_h, fs_h, key_h; uint32_t nv, nf; } PwProgId;
static _Atomic int pw_env = -2;  // -2 unread, -1 unset, 0 forced off, 1 forced on
static bool prewarm_enabled(void) {
    int e = atomic_load_explicit(&pw_env, memory_order_relaxed);
    if (e == -2) {
        const char *v = getenv("LARECOMP_PIPE_PREWARM");
        e = (v && *v) ? (atoi(v) != 0) : -1;
        atomic_store_explicit(&pw_env, e, memory_order_relaxed);
    }
    return e >= 0 ? e != 0 : __atomic_load_n(&g_settings.pipe_prewarm, __ATOMIC_RELAXED);
}
#endif
typedef struct {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // guest addresses retained for translation and diagnostics
    size_t const_bytes[2];
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
#if defined(__ANDROID__) || defined(__OHOS__)
    DescriptorPlan descriptor_plans[2];
    PwProgId pw_id;
#endif
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    bool vs_uses_vid;
    uint32_t fs_out_mask;  // fi->out_mask: the render targets the fragment shader writes (read by every draw; in
                           // ShaderInfo it sits 1.4 KB in, past the 64 textures - a cache miss each draw, ~7% of the
                           // render thread on the POCO F7 Ultra: draw_writes)
    uint8_t fs_gather;  // (up_fix) the fragment stage's first gathered texture: 1 none, 2 + its slot
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    _Atomic int urgent; // 1: synchronous draw waiting on this program
    uint32_t bump_frame; // (prog_bump) the frame its queued job last moved to the queue head
    uint64_t meta_h1[2], meta_h2[2];
    bool meta_key_ok[2];
    uint8_t fetch_n, fetch_slot[4], fetch_att[4];  // (LARECOMP_FEEDBACK_INPUT_ATT: fragment textures read as input attachments)
    uint8_t evict;      // (prog_evict, vk_exec_reset) 1: to be freed, 2: kept - a pipeline of its still building
    uint32_t used_s;    // when a draw last used it (g_exec_s), and that submission (prog_evict)
    uint64_t used_seq;
} Prog;

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
#if defined(__ANDROID__) || defined(__OHOS__)
    for (int set = 0; set < nsets; set++) descriptor_plan(p->binds, p->nbinds, (uint32_t)set, &p->descriptor_plans[set]);
#endif
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
#if defined(__ANDROID__) || defined(__OHOS__)
    char path[1100];  // (in the data folder, where adb reads it: <external files>/build/glsl)
    snprintf(path, sizeof path, "%s/build", rt_data_root());
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/build/glsl", rt_data_root());
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/build/glsl/%llx_%s.glsl", rt_data_root(), (unsigned long long)addr, suffix);
#else
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
#endif
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

#if defined(__ANDROID__) || defined(__OHOS__)
// LARECOMP_SHADER_SUBST=<folder>: a translated shader replaced by <folder>/<code address>_<vs|fs>.glsl when there is
// one (the names build/glsl uses), for measuring a hand-edited variant in the game (GPU times, LARECOMP_SHADER_STATS)
static void subst_glsl(ShaderInfo *si, uint64_t addr, const char *suffix) {
    const char *dir = getenv("LARECOMP_SHADER_SUBST");
    if (!dir || !si || !si->msl) return;
    char path[512];
    snprintf(path, sizeof path, "%s/%llx_%s.glsl", dir, (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = n > 0 ? malloc((size_t)n + 1) : NULL;
    if (s && fread(s, 1, (size_t)n, f) == (size_t)n) {
        s[n] = 0;
        free(si->msl);
        si->msl = s;
        LOG("[shader] %s substituted\n", path);
    } else free(s);
    fclose(f);
}
#endif

#if defined(__ANDROID__) || defined(__OHOS__)
static bool fs_const_hit(uint64_t h) {
    const char *e = getenv("LARECOMP_FS_CONST");
    if (!e || !*e) return false;
    while (*e) {
        while (*e == ',' || *e == '+' || *e == ' ' || *e == ':') e++;
        if (!*e) break;
        char *end = NULL;
        unsigned long long v = strtoull(e, &end, 16);
        if (end == e) break;
        if ((uint64_t)v == h) return true;
        e = end;
    }
    return false;
}
// LARECOMP_FS_CONST=<fs hash list> (G3 diagnostic): replace the fragment shader body with constant zero writes to every
// declared colour output. This bounds the best possible gain from rewriting that shader (the frame is visually wrong).
static void fs_const_replace(ShaderInfo *fi, uint64_t h) {
    if (!fi || !fi->msl) return;
    const char *src = fi->msl, *m = strstr(src, "void main() {");
    if (!m) return;
    const char *body = m + strlen("void main() {");
    char decls[2048];
    int dl = 0;
    for (const char *p = src; p < m;) {
        const char *o = strstr(p, " out ");
        if (!o || o >= m) break;
        const char *ts = o + 5, *q = ts;
        while ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9')) q++;
        const char *ns = q;
        while (*ns == ' ') ns++;
        const char *ne = ns;
        while ((*ne >= 'a' && *ne <= 'z') || (*ne >= 'A' && *ne <= 'Z') || (*ne >= '0' && *ne <= '9') || *ne == '_') ne++;
        if (q > ts && ne > ns && *ne == ';' && (size_t)(ne - ns) < 24 && (size_t)(q - ts) < 24) {
            char nm[24], ty[24];
            memcpy(nm, ns, (size_t)(ne - ns)); nm[ne - ns] = 0;
            memcpy(ty, ts, (size_t)(q - ts)); ty[q - ts] = 0;
            if (nm[0] == 'c' && nm[1] >= '0' && nm[1] <= '7')
                dl += snprintf(decls + dl, sizeof decls - (size_t)dl, "  %s = %s(0);\n", nm, ty);
        }
        p = o + 5;
    }
    if (!dl) { LOG("[diag] fs %016llx const output: no declared outputs found\n", (unsigned long long)h); return; }
    size_t pre = (size_t)(body - src), cap = pre + (size_t)dl + 8;
    char *n = malloc(cap);
    if (!n) return;
    memcpy(n, src, pre);
    memcpy(n + pre, decls, (size_t)dl);
    n[pre + dl] = '\n'; n[pre + dl + 1] = '}'; n[pre + dl + 2] = '\n'; n[pre + dl + 3] = 0;
    free(fi->msl);
    fi->msl = n;
    LOG("[diag] fs %016llx replaced with constant outputs (%d lines)\n", (unsigned long long)h, dl);
}
#endif

// Persist Maxwell translation metadata (.smeta) beside .spv so warm restarts skip maxwell_translate and shaderc (LARECOMP_META_CACHE=0: off).
#if defined(__ANDROID__) || defined(__OHOS__)
static pthread_once_t meta_cache_env_once = PTHREAD_ONCE_INIT;
static bool meta_cache_env_on;
static void init_meta_cache_env(void) {
    const char *e = getenv("LARECOMP_META_CACHE");
    meta_cache_env_on = !(e && atoi(e) == 0) &&
                        !getenv("LARECOMP_VK_NO_SPIRV_CACHE") && !getenv("LARECOMP_SAVE_MSL") &&
                        !getenv("LARECOMP_DUMP_FS") && !getenv("LARECOMP_SHADER_SUBST") &&
                        !getenv("LARECOMP_SHADER_PATCH") && !getenv("LARECOMP_FS_CONST");
}
#endif

static bool meta_cache_on(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    pthread_once(&meta_cache_env_once, init_meta_cache_env);
    return meta_cache_env_on && !maxwell_dbg_code && !maxwell_dbg_vs;
#else
    return false;
#endif
}

static pthread_once_t trans_env_once = PTHREAD_ONCE_INIT;
static uint32_t trans_env_tf;
#if defined(__ANDROID__) || defined(__OHOS__)
static bool trans_qcom_local;
static unsigned trans_gmiss_stages = ~0u;
#endif
static void init_trans_env(void) {
    uint32_t tf = 0;
    if (getenv("LARECOMP_NO_VS_SNAP") != NULL) tf |= MW_TF_NO_VS_SNAP;
    if (getenv("LARECOMP_FS_SNAP") != NULL) tf |= MW_TF_FS_SNAP;
    if (getenv("LARECOMP_NO_GATHER_SNAP") != NULL) tf |= MW_TF_NO_GATHER_SNAP;
    if (getenv("LARECOMP_NO_BANK2") != NULL) tf |= MW_TF_NO_BANK2;
    if (getenv("LARECOMP_NO_DISCARD") != NULL) tf |= MW_TF_NO_DISCARD;
    if (getenv("LARECOMP_NO_STEP_CLAMP") != NULL) tf |= MW_TF_NO_STEP_CLAMP;
    if (getenv("LARECOMP_NO_UNORM_ROUND") != NULL) tf |= MW_TF_NO_UNORM_ROUND;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (getenv("LARECOMP_VK_INT32") != NULL) tf |= MW_TF_NO_INT64;
    if (!getenv("LARECOMP_BRX_ALL_LABELS")) tf |= MW_TF_BRX_WINDOW;
    if (!getenv("LARECOMP_DYN_STACKS")) tf |= MW_TF_STATIC_STACKS;
    if (!getenv("LARECOMP_NO_STRUCT_SKIPS")) tf |= MW_TF_STRUCT_SKIPS;
    trans_qcom_local = getenv("LARECOMP_QCOM_LOCAL") != NULL;
    if (!getenv("LARECOMP_BITWISE_HALF")) tf |= MW_TF_NATIVE_HALF;
    if (!getenv("LARECOMP_SAFE_MATH")) tf |= MW_TF_FAST_MINMAX;
    if (getenv("LARECOMP_VK_OPT") != NULL) tf |= MW_TF_VK_OPT;
    if (getenv("LARECOMP_GMISS_STAGES"))
        trans_gmiss_stages = (unsigned)strtoul(getenv("LARECOMP_GMISS_STAGES"), NULL, 0);
#else
    if (getenv("LARECOMP_VK_OPT") != NULL) tf |= MW_TF_VK_OPT;
#endif
    trans_env_tf = tf;
}

// (Arm erratum 3787671, Mali r42-r47: shader.h maxwell_cb1_opaque) hide `(x << c0) >> c1` in cbuf 1 jump-table reads.
// On by default on Arm proprietary r42-r47; LARECOMP_CB1_OPAQUE=0/1 overrides on any GPU.
static bool cb1_opaque_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_CB1_OPAQUE");
        if (e && *e) on = atoi(e) != 0;
        else {
#if defined(__ANDROID__) || defined(__OHOS__)
            extern int vk_driver_arm_major(void);
            int r = vk_driver_arm_major();
            on = r >= 42 && r <= 47;
#else
            on = 0;
#endif
        }
        if (on) LOG("[vk] Mali r42-r47 erratum 3787671 workaround: cbuf 1 offsets opaque (%s)\n", e && *e ? "LARECOMP_CB1_OPAQUE" : "driver default");
    }
    return on != 0;
}

// (maxwell_finite_position, shader.h) LARECOMP_FINITE_POSITION=1: on (any GPU). Off by default.
static bool finite_position_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_FINITE_POSITION");
        on = e ? atoi(e) != 0 : 0;
        if (on) LOG("[vk] shaders: vertex positions with a NaN moved out of the view (LARECOMP_FINITE_POSITION)\n");
    }
    return on != 0;
}

static uint32_t current_trans_flags(int stage) {
    pthread_once(&trans_env_once, init_trans_env);
    uint32_t tf = trans_env_tf;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (!g_vk.shader_int64 || __atomic_load_n(&g_settings.shader_int32, __ATOMIC_RELAXED)) tf |= MW_TF_NO_INT64;
    if (gcopy_mode || gwin_mode) tf |= MW_TF_GMEM_MAP_ALL;
    if (gmem_miss_log_on()) tf |= MW_TF_GMEM_MISS_LOG;
    if (structure_on()) tf |= MW_TF_STRUCTURED;
    if (qcom_no_switch()) {
        tf |= MW_TF_NO_SWITCH;
        if (!trans_qcom_local) tf |= MW_TF_NO_LOCAL_STRUCT;
    }
    if (cbwin_wanted()) tf |= MW_TF_CB_WINDOW;
    if (cb1_opaque_on()) tf |= MW_TF_CB1_OPAQUE;
    if (finite_position_on()) tf |= MW_TF_FINITE_POS;
    uint32_t api = g_vk.api ? g_vk.api : VK_API_VERSION_1_3;
    if (api < VK_API_VERSION_1_2) tf |= MW_TF_API_11;
    else if (api < VK_API_VERSION_1_3) tf |= MW_TF_API_12;
    if ((unsigned)stage < 32u && ((trans_gmiss_stages >> stage) & 1u)) tf |= MW_TF_GMISS_STAGE;
#else
    if (cb1_opaque_on()) tf |= MW_TF_CB1_OPAQUE;
    if (finite_position_on()) tf |= MW_TF_FINITE_POS;
    (void)stage;
#endif
    return tf;
}

static void compile_program_from_spirv(Prog *p, uint32_t *sv, size_t nv, uint32_t *sf, size_t nf, bool from_meta) {
    if (!sv || !sf || atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        free(sv);
        free(sf);
        signal_build_done(&p->state, 2);
        return;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (prewarm_enabled()) {
        p->pw_id.nv = (uint32_t)nv;
        p->pw_id.nf = (uint32_t)nf;
        uint64_t vh = hash_words(0xcbf29ce484222325ull, sv, nv * sizeof *sv);
        p->pw_id.vs_h = vh ? vh : 1;
        p->pw_id.fs_h = hash_words(0xcbf29ce484222325ull, sf, nf * sizeof *sf);
        uint64_t kh = hash_words(0xcbf29ce484222325ull, &p->vkey, sizeof p->vkey);
        p->pw_id.key_h = hash_words(kh, &p->fkey, sizeof p->fkey);
    }
#endif
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    free(sv);
    free(sf);
    if (!p->vs || !p->fs) {
        if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
        p->vs = p->fs = VK_NULL_HANDLE;
        signal_build_done(&p->state, 2);
        return;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    {   // Dynamic uniform buffers: every draw copies its constant buffers to a new place in transient memory, and with
        // the offsets inside the sets hardly any set matched the previous draw's - one allocated and written per stage
        // per draw (Qualcomm's driver: ~18% of the render thread). With the offsets given at bind time (stage_set),
        // draws of the same buffers and textures share their sets. The game's constant buffers first, then the
        // runtime's tables, up to the device's limit. LARECOMP_NO_DYN_UBO=1: off.
        static _Atomic int off = -1;
        int is_off = atomic_load_explicit(&off, memory_order_relaxed);
        if (is_off < 0) {
            is_off = getenv("LARECOMP_NO_DYN_UBO") != NULL;
            atomic_store_explicit(&off, is_off, memory_order_relaxed);
        }
        uint32_t lim = is_off ? 0 : g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, used = 0;
        if (lim > 64) lim = 64;  // (draw_'s offset arrays)
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < p->nbinds && used < lim; i++) {
                VkBindingInfo *b = &p->binds[i];
                bool game = b->binding >= 1 && b->binding < 17;
                if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || game != (pass == 0)) continue;
                b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                used++;
            }
    }
#endif
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    atomic_fetch_add(&stat_compiles, 1);
    atomic_fetch_add(&live_programs, 1);
    bool ok = p->vs && p->fs;
    if (from_meta && ok) atomic_fetch_add_explicit(&stat_meta_hits, 1, memory_order_relaxed);
    signal_build_done(&p->state, ok ? 1 : 2);
}

static void compile_program(void *arg) {
    Prog *p = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        if (p->vi) { free(p->vi->msl); p->vi->msl = NULL; }
        if (p->fi) { free(p->fi->msl); p->fi->msl = NULL; }
        signal_build_done(&p->state, 2);
        return;
    }
    BENCH_BUILD();
    size_t nv = 0, nf = 0;
    uint64_t vs_spv_h = 0, fs_spv_h = 0;
    uint32_t *sv = vk_glsl_to_spirv_ex(p->vi->msl, STAGE_VERTEX, "vs", &nv, &vs_spv_h);
    uint32_t *sf = sv ? vk_glsl_to_spirv_ex(p->fi->msl, STAGE_FRAGMENT, "fs", &nf, &fs_spv_h) : NULL;
    // Translation metadata and Vulkan modules remain cached, but their source is no longer needed.
    free(p->vi->msl); p->vi->msl = NULL;
    free(p->fi->msl); p->fi->msl = NULL;
    if (sv && sf && !atomic_load_explicit(&jobs_abort, memory_order_acquire) && meta_cache_on() && vs_spv_h && fs_spv_h) {
        vk_shader_cache_ensure_dirs();
        if (p->meta_key_ok[0])
            mw_meta_store("cache/spirv", p->meta_h1[0], p->meta_h2[0], STAGE_VERTEX, p->vi, vs_spv_h, p->vs_uses_vid, 0);
        if (p->meta_key_ok[1])
            mw_meta_store("cache/spirv", p->meta_h1[1], p->meta_h2[1], STAGE_FRAGMENT, p->fi, fs_spv_h, false, p->fs_gather);
    }
    compile_program_from_spirv(p, sv, nv, sf, nf, false);
}

#if defined(__ANDROID__) || defined(__OHOS__)
static uint64_t hmix(uint64_t h, const void *p, size_t n);  // (below; LARECOMP_DUMP_FS)
#endif

#if defined(__ANDROID__) || defined(__OHOS__)
// The structured control flow (maxwell_structured) unless LARECOMP_NO_STRUCTURE - and not on Qualcomm's own driver,
// whose shader compiler crashed on it inside vkCreateGraphicsPipelines (libllvm-qgl, 2026-10-16: the overworld) -
// LARECOMP_STRUCTURE=1 there anyway
static pthread_once_t structure_once = PTHREAD_ONCE_INIT;
static bool structure_cached;
static void init_structure_on(void) {
    extern bool vk_driver_is_qualcomm(void);
    structure_cached = !getenv("LARECOMP_NO_STRUCTURE") && (!vk_driver_is_qualcomm() || getenv("LARECOMP_STRUCTURE"));
    if (!structure_cached && vk_driver_is_qualcomm())
        LOG("[vk] Qualcomm's driver: shaders keep their branch state machine (its compiler)\n");
}
static bool structure_on(void) {
    pthread_once(&structure_once, init_structure_on);
    return structure_cached;
}
#endif

// Qualcomm's driver with the structured control flow (LARECOMP_STRUCTURE=1): its compiler crashed on a shader whose
// structured form has a GLSL switch (a jump table) - those keep their state machine there. LARECOMP_QCOM_SWITCH=1: not.
static pthread_once_t qcom_switch_once = PTHREAD_ONCE_INIT;
static bool qcom_switch_cached;
static void init_qcom_no_switch(void) {
    extern bool vk_driver_is_qualcomm(void);
    qcom_switch_cached = vk_driver_is_qualcomm() && !getenv("LARECOMP_QCOM_SWITCH");
}
static bool qcom_no_switch(void) {
    pthread_once(&qcom_switch_once, init_qcom_no_switch);
    return qcom_switch_cached;
}

#if defined(__ANDROID__) || defined(__OHOS__)
static bool cbwin_wanted(void);  // (below gmem_placed)
#endif

static void translate_program(void *arg) {
    Prog *p = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        signal_build_done(&p->state, 2);
        return;
    }
    pthread_mutex_lock(&translate_lock);
    uint32_t vs_tf = current_trans_flags(STAGE_VERTEX), fs_tf = current_trans_flags(STAGE_FRAGMENT);
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
#if defined(__ANDROID__) || defined(__OHOS__)
    maxwell_no_int64 = (vs_tf & MW_TF_NO_INT64) != 0;
    maxwell_gmem_map_all = gcopy_mode || gwin_mode;
    maxwell_gmem_miss_log = gmem_miss_log_on();
    if (getenv("LARECOMP_GMISS_STAGES"))  // (a test: which stages log misses - 1 vertex, 2 fragment, 32 compute)
        maxwell_gmem_miss_stages = (unsigned)strtoul(getenv("LARECOMP_GMISS_STAGES"), NULL, 0);
    maxwell_brx_window = !getenv("LARECOMP_BRX_ALL_LABELS");
    maxwell_static_stacks = !getenv("LARECOMP_DYN_STACKS");
    maxwell_structured = structure_on();
    maxwell_struct_skips = !getenv("LARECOMP_NO_STRUCT_SKIPS");
    maxwell_no_switch = qcom_no_switch();
    maxwell_no_local_struct = qcom_no_switch() && !getenv("LARECOMP_QCOM_LOCAL");
    maxwell_native_half = !getenv("LARECOMP_BITWISE_HALF");
    maxwell_fast_minmax = !getenv("LARECOMP_SAFE_MATH");
    maxwell_cb_window = cbwin_wanted();
#endif
    maxwell_cb1_opaque = cb1_opaque_on();
    maxwell_finite_position = finite_position_on();
    p->vi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1], STAGE_FRAGMENT, &p->fkey);
        p->fs_out_mask = p->fi ? p->fi->out_mask : 0;
        if (p->fi && p->fi->msl && p->fi->linear_input_mask) {
            p->vkey.linear_output_mask = p->fi->linear_input_mask;
            maxwell_free(p->vi);
            p->vi = maxwell_translate_bounded((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0],
                                              p->const_bytes[0], STAGE_VERTEX, &p->vkey);
        }
    }
    pthread_mutex_unlock(&translate_lock);
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        signal_build_done(&p->state, 2);
        return;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        signal_build_done(&p->state, 2);
        return;
    }
    if (p->vkey.perf & MW_PERF_VSTRIM) maxwell_trim_outputs(p->vi, p->fi->attr_mask);  // (what the fragment shader reads)
#if defined(__ANDROID__) || defined(__OHOS__)
    if (getenv("LARECOMP_FS_CONST")) {
        uint64_t fsh_diag = hmix(1469598103934665603ull, (const void *)(uintptr_t)(p->code[1] + 0x30), 0x200);
        if (fs_const_hit(fsh_diag)) fs_const_replace(p->fi, fsh_diag);
    }
#endif
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        free(p->vi->msl); p->vi->msl = NULL;
        free(p->fi->msl); p->fi->msl = NULL;
        signal_build_done(&p->state, 2);
        return;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    {   // LARECOMP_DUMP_FS=<fs hash, as [gpuprof] / [fshash] print it>: that fragment shader's GLSL (and its vertex
        // shader's) to build/fs_<hash>.glsl, for looking at a slow one
        const char *want = getenv("LARECOMP_DUMP_FS");
        uint64_t h = hmix(1469598103934665603ull, (const void *)(uintptr_t)(p->code[1] + 0x30), 0x200);
        bool hit = false;  // (several: "+"-separated)
        for (const char *e = want; e && *e && !hit;) {
            hit = strtoull(e, (char **)&e, 16) == h;
            while (*e == '+' || *e == ',') e++;
        }
        if (hit) {
            char path[1100];  // (one file per vertex shader: an effect's fragment shader is shared by many)
#if defined(__ANDROID__) || defined(__OHOS__)
            char dir[1024];
            snprintf(dir, sizeof dir, "%s/build", rt_data_root());
            mkdir(dir, 0755);
            snprintf(path, sizeof path, "%s/build/fs_%016llx_vs%llx.glsl", rt_data_root(),
                     (unsigned long long)h, (unsigned long long)p->code[0]);
#else
            mkdir("build", 0755);
            snprintf(path, sizeof path, "build/fs_%016llx_vs%llx.glsl", (unsigned long long)h, (unsigned long long)p->code[0]);
#endif
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "// fragment shader %016llx (code %llx)\n%s\n// ---- vertex shader (code %llx)\n%s\n",
                        (unsigned long long)h, (unsigned long long)p->code[1], p->fi->msl, (unsigned long long)p->code[0], p->vi->msl);
                fclose(f);
                LOG("[shader] dumped %s\n", path);
            } else {
                LOG("[shader] dump failed: %s\n", path);
            }
        }
    }
    subst_glsl(p->vi, p->code[0], "vs");
    subst_glsl(p->fi, p->code[1], "fs");
    {   // LARECOMP_SHADER_PATCH=<file> (diagnosis): lines "<fs hash> <vs|fs> <old text>\t<new text>" - every first
        // occurrence of the old text replaced in that stage of the programs with that fragment shader. The effects
        // that share one (BOTW's particles) each have their own vertex shader, at addresses that change from frame to
        // frame: LARECOMP_SHADER_SUBST's files can't name them.
        const char *pf = getenv("LARECOMP_SHADER_PATCH");
        FILE *f = pf ? fopen(pf, "rb") : NULL;
        uint64_t h = f ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(p->code[1] + 0x30), 0x200) : 0;
        char line[1024];
        while (f && fgets(line, sizeof line, f)) {
            unsigned long long lh;
            char st[4];
            int at = 0;
            if (sscanf(line, "%llx %3s %n", &lh, st, &at) != 2 || lh != h || !at) continue;
            char *from = line + at, *tab = strchr(from, '\t'), *to;
            if (!tab) continue;
            *tab = 0, to = tab + 1;
            to[strcspn(to, "\r\n")] = 0;
            ShaderInfo *si = !strcmp(st, "vs") ? p->vi : p->fi;
            char *hit = strstr(si->msl, from);
            if (!hit) { LOG("[shader] patch %llx %s: \"%s\" not found\n", lh, st, from); continue; }
            size_t nf = strlen(from), nt = strlen(to), n = strlen(si->msl);
            char *s = malloc(n - nf + nt + 1);
            memcpy(s, si->msl, (size_t)(hit - si->msl));
            memcpy(s + (hit - si->msl), to, nt);
            strcpy(s + (hit - si->msl) + nt, hit + nf);
            free(si->msl);
            si->msl = s;
            LOG("[shader] patch %llx %s (code %llx): \"%s\" -> \"%s\"\n", lh, st, (unsigned long long)p->code[0], from, to);
        }
        if (f) fclose(f);
    }
#endif
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    const char *gather = strstr(p->fi->msl, "textureGather(t");
    int gather_slot = gather ? atoi(gather + 15) : -1;
    p->fs_gather = gather_slot >= 0 && gather_slot < p->fi->ntex && gather_slot < 64 ? (uint8_t)(2 + gather_slot) : 1;
    if (p->fetch_n) {  // (LARECOMP_FEEDBACK_INPUT_ATT: the variant - those textures read as input attachments)
        char why[200];
        char *g = glsl_input_att(p->fi->msl, p->fetch_slot, p->fetch_att, p->fetch_n, why, sizeof why);
        if (!g) {
            LOG("[shader] fs %llx: not readable as input attachments: %s\n", (unsigned long long)p->code[1], why);
            signal_build_done(&p->state, 2);
            return;
        }
        free(p->fi->msl);
        p->fi->msl = g;
    }
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    // (MW_PERF_VSTRIM / input-attachment variants: don't store .smeta under standalone stage keys)
    if (meta_cache_on() && !p->fkey.emulate_linear_inputs && !(p->vkey.perf & MW_PERF_VSTRIM) && !p->fetch_n) {
        p->meta_key_ok[0] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0],
                                          STAGE_VERTEX, &p->vkey, vs_tf,
                                          HEAP_BASE, HEAP_MAX, MW_META_BUILD_ID, &p->meta_h1[0], &p->meta_h2[0]);
        p->meta_key_ok[1] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1],
                                          STAGE_FRAGMENT, &p->fkey, fs_tf,
                                          HEAP_BASE, HEAP_MAX, MW_META_BUILD_ID, &p->meta_h1[1], &p->meta_h2[1]);
    }
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        free(p->vi->msl); p->vi->msl = NULL;
        free(p->fi->msl); p->fi->msl = NULL;
        signal_build_done(&p->state, 2);
        return;
    }
    run_job_ex(compile_program, p, atomic_load_explicit(&p->urgent, memory_order_relaxed) != 0);
}

static bool prog_load_from_meta_cache(Prog *p, bool have_fs_key, uint32_t expected_vs_out_mask, uint64_t opt_fs_h1,
                                      uint64_t opt_fs_h2) {
    ShaderInfo *vi = NULL, *fi = NULL;
    uint32_t *sv = NULL, *sf = NULL;
    size_t nv = 0, nf = 0;
    uint64_t vs_spv_h = 0, fs_spv_h = 0;
    bool vs_uses_vid = false;
    uint8_t fs_gather = 1;

    if (!p->meta_key_ok[0]) {
        p->meta_key_ok[0] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0],
                                          STAGE_VERTEX, &p->vkey, current_trans_flags(STAGE_VERTEX),
                                          HEAP_BASE, HEAP_MAX, MW_META_BUILD_ID, &p->meta_h1[0], &p->meta_h2[0]);
    }
    if (p->meta_key_ok[0])
        vi = mw_meta_load("cache/spirv", p->meta_h1[0], p->meta_h2[0], STAGE_VERTEX, &vs_spv_h, &vs_uses_vid, NULL);
    if (vi) {
        uint64_t fs_h1 = 0, fs_h2 = 0;
        bool fs_key_ok = false;
        if (have_fs_key && vi->out_mask == expected_vs_out_mask) {
            fs_h1 = opt_fs_h1;
            fs_h2 = opt_fs_h2;
            fs_key_ok = true;
        } else {
            ShaderKey fkey = p->fkey;
            fkey.vs_out_mask = vi->out_mask;
            fs_key_ok = mw_stage_key((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1], STAGE_FRAGMENT,
                                     &fkey, current_trans_flags(STAGE_FRAGMENT), HEAP_BASE, HEAP_MAX, MW_META_BUILD_ID,
                                     &fs_h1, &fs_h2);
        }
        if (fs_key_ok) {
            fi = mw_meta_load("cache/spirv", fs_h1, fs_h2, STAGE_FRAGMENT, &fs_spv_h, NULL, &fs_gather);
            if (fi) {
                sv = vk_spirv_load_cached(vs_spv_h, &nv);
                sf = sv ? vk_spirv_load_cached(fs_spv_h, &nf) : NULL;
                if (sv && sf) {
                    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
                        free(sv);
                        free(sf);
                        maxwell_free(vi);
                        maxwell_free(fi);
                        return false;
                    }
                    p->meta_key_ok[1] = true;
                    p->meta_h1[1] = fs_h1;
                    p->meta_h2[1] = fs_h2;
                    p->vi = vi;
                    p->fi = fi;
                    p->fkey.vs_out_mask = vi->out_mask;
                    p->fs_out_mask = fi->out_mask;
                    p->vs_uses_vid = vs_uses_vid;
                    p->fs_gather = fs_gather;
                    compile_program_from_spirv(p, sv, nv, sf, nf, true);
                    return true;
                }
            }
        }
    }
    free(sv);
    free(sf);
    maxwell_free(vi);
    maxwell_free(fi);
    return false;
}

static void prog_fast_or_translate(void *arg) {
    Prog *p = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        signal_build_done(&p->state, 2);
        return;
    }
    BENCH_BUILD();
    if (prog_load_from_meta_cache(p, false, 0, 0, 0)) return;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        signal_build_done(&p->state, 2);
        return;
    }
    atomic_fetch_add_explicit(&stat_meta_misses, 1, memory_order_relaxed);
    run_translate_ex(translate_program, p, atomic_load_explicit(&p->urgent, memory_order_relaxed) != 0);
}

static VkObjectCache prog_cache;
static _Atomic size_t program_keys;
static Prog *last_prog;  // (get_program's: the previous draw's - file scope, cleared when programs are freed)

static Prog *prog_used(Prog *p) {
    p->used_s = g_exec_s, p->used_seq = vk_pending_seq();
    return p;
}

static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey, bool urgent) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    // (the previous draw's program and keys again - most draws: no hashing; the code addresses are part of it, as
    // the program object can be reused for other code)
    static NvnProgram *last_np;
    static uint64_t last_code[2];
    static ShaderKey last_vkey, last_fkey;
    if (last_prog && np == last_np && last_code[0] == np->stages[0].code_addr && last_code[1] == np->stages[1].code_addr &&
        !memcmp(vkey, &last_vkey, sizeof *vkey) && !memcmp(fkey, &last_fkey, sizeof *fkey)) {
        if (urgent && !atomic_load_explicit(&last_prog->state, memory_order_acquire))
            atomic_store_explicit(&last_prog->urgent, 1, memory_order_relaxed);
        return prog_used(last_prog);
    }
    last_np = np, last_code[0] = np->stages[0].code_addr, last_code[1] = np->stages[1].code_addr;
    last_vkey = *vkey, last_fkey = *fkey;
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    h = hash_words(h, vkey, sizeof *vkey);  // (8 bytes a step: the table is in memory only)
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (fkey->no_ds_write) { h ^= 0xE1; h *= 0x100000001B3ull; }  // (keys without it hash as before)
#endif
    if (fkey->soft_linear) h = hash_words(h, &fkey->soft_linear, 4 * sizeof(uint64_t));
    if (!h) h = 1;
    VkObjectEntry *entry = vk_object_slot(&prog_cache, h);
    if (entry->object) {
        Prog *hit_p = entry->object;
        if (urgent && !atomic_load_explicit(&hit_p->state, memory_order_acquire))
            atomic_store_explicit(&hit_p->urgent, 1, memory_order_relaxed);
        return prog_used(last_prog = hit_p);
    }
    atomic_store(&program_keys, prog_cache.count);
    Prog *p = calloc(1, sizeof *p);
    if (urgent) atomic_store_explicit(&p->urgent, 1, memory_order_relaxed);
    last_prog = prog_used(p);
    entry->object = p;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
        p->const_bytes[i] = np->stages[i].const_offset ? np->stages[i].const_size : 0;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
#if defined(__ANDROID__) || defined(__OHOS__)
    // Proprietary Mali G1-Ultra r54p1: native noperspective corrupted the UI color
    // interpolation in 64-pixel regions. Use the equivalent weighted varying for every
    // affected graphics program, comparing exact translated GLSL in the SPIR-V cache.
    p->fkey.emulate_linear_inputs = vk_driver_is_mali() && strstr(g_vk.props.deviceName, "Mali-G1-Ultra") &&
            maxwell_screen_linear_mask((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1]);
#endif
    // For these pairs the emitted vertex code depends on the translated fragment inputs,
    // so a metadata cache keyed by either stage alone cannot serve the unweighted vertex.
    // (MW_PERF_VSTRIM: the vertex stage's text depends on the fragment stage it goes with - not under its own key)
    if (meta_cache_on() && !p->fkey.emulate_linear_inputs && !(p->vkey.perf & MW_PERF_VSTRIM)) {
        p->meta_key_ok[0] = mw_stage_key((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], p->const_bytes[0],
                                          STAGE_VERTEX, &p->vkey, current_trans_flags(STAGE_VERTEX),
                                          HEAP_BASE, HEAP_MAX, MW_META_BUILD_ID, &p->meta_h1[0], &p->meta_h2[0]);
        if (p->meta_key_ok[0] && mw_meta_exists("cache/spirv", p->meta_h1[0])) {
#if defined(__ANDROID__) || defined(__OHOS__)
            // Try bounded inline cache load so warm SPIR-V hits do not skip depth-buffered draws for a frame.
            if (g_vk.pipe_cache_ctrl && g_vk.pcache && !urgent && !sync_shaders() && !g_inline_steal) {
                uint64_t frame = renderer_present_count();
                warm_inline_budget_refresh(frame);
                if (vk_warm_budget_allow(&warm_budget, frame)) {
                    WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, p->code[1]);
                    uint64_t bench_t0 = bench_clock();
                    uint64_t t0 = plat_now_ns();
                    uint32_t vs_out_mask = 0;
                    uint64_t fs_h1 = 0, fs_h2 = 0;
                    ShaderKey fs_key = p->fkey;
                    bool fs_meta_ready =
                        mw_meta_peek_out_mask("cache/spirv", p->meta_h1[0], p->meta_h2[0], &vs_out_mask) &&
                        (fs_key.vs_out_mask = vs_out_mask,
                         mw_stage_key((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], p->const_bytes[1],
                                      STAGE_FRAGMENT, &fs_key, current_trans_flags(STAGE_FRAGMENT), HEAP_BASE, HEAP_MAX,
                                      MW_META_BUILD_ID, &fs_h1, &fs_h2)) &&
                        mw_meta_exists("cache/spirv", fs_h1);
                    bool hit = fs_meta_ready && prog_load_from_meta_cache(p, true, vs_out_mask, fs_h1, fs_h2);
                    uint64_t dt = plat_now_ns() - t0;
                    vk_warm_budget_account(&warm_budget, frame, dt);
                    account_build_wait(dt);
                    if (hit && bench_t0) {
                        bench_elapsed(BP_BUILD_NS, bench_t0);
                        bench_record(BP_BUILDS, 1);
                    }
                    vk_wd_leave(wm);
                    if (hit) {
                        if (atomic_load_explicit(&p->state, memory_order_acquire) == 1)
                            atomic_fetch_add_explicit(&stat_warm_prog_hits, 1, memory_order_relaxed);
                        return p;
                    }
                    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
                        signal_build_done(&p->state, 2);
                        return p;
                    }
                    atomic_fetch_add_explicit(&stat_meta_misses, 1, memory_order_relaxed);
                    render_dispatch_program(translate_program, p, urgent, true, p->code[1]);
                    return p;
                }
            }
#endif
            render_dispatch_program(prog_fast_or_translate, p, urgent, false, p->code[1]);
            return p;
        }
        atomic_fetch_add_explicit(&stat_meta_misses, 1, memory_order_relaxed);
    }
    render_dispatch_program(translate_program, p, urgent, true, p->code[1]);
    return p;
}

static uint64_t g_cur_fs_hash;

// (LARECOMP_FEEDBACK_INPUT_ATT) base's variant that reads its fragment textures slot[0..n) as input attachments of the
// colour targets att[0..n): in prog_cache under a hash of its own, always translated (no .smeta), never urgent.
static Prog *get_program_fetch(Prog *base, const uint8_t slot[4], const uint8_t att[4], int n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = base->code[i]; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    h = hash_words(h, &base->vkey, sizeof base->vkey);
    for (int i = 0; i < 8; i++) { h ^= base->fkey.rt_kind[i]; h *= 0x100000001B3ull; }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (base->fkey.no_ds_write) { h ^= 0xE1; h *= 0x100000001B3ull; }
#endif
    h = (h ^ 0x1F3D5B79A4C6E8F1ull) * 0x100000001B3ull;  // (a variant's)
    for (int i = 0; i < n; i++) h = (h ^ ((uint64_t)slot[i] | (uint64_t)att[i] << 8 | (uint64_t)(i + 1) << 16)) * 0x100000001B3ull;
    if (!h) h = 1;
    VkObjectEntry *entry = vk_object_slot(&prog_cache, h);
    if (entry->object) {
        Prog *hit = entry->object;
        if (hit->fetch_n != n || memcmp(hit->fetch_slot, slot, (size_t)n) || memcmp(hit->fetch_att, att, (size_t)n) ||
            hit->code[0] != base->code[0] || hit->code[1] != base->code[1])
            return NULL;
        return prog_used(hit);
    }
    Prog *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    entry->object = p;
    prog_used(p);
    for (int i = 0; i < 2; i++) p->code[i] = base->code[i], p->cmax[i] = base->cmax[i], p->const_bytes[i] = base->const_bytes[i];
    p->vkey = base->vkey;
    p->fkey = base->fkey;
    p->fetch_n = (uint8_t)n;
    memcpy(p->fetch_slot, slot, (size_t)n);
    memcpy(p->fetch_att, att, (size_t)n);
    char pairs[64] = "";
    for (int i = 0, l = 0; i < n && l < (int)sizeof pairs; i++)
        l += snprintf(pairs + l, sizeof pairs - (size_t)l, "%s%u->%u", i ? ", " : "", slot[i], att[i]);
    LOG("[vk] fs %016llx (code %llx): a variant reading %d texture%s as input attachment%s (slot->colour: %s)\n",
        (unsigned long long)g_cur_fs_hash, (unsigned long long)p->code[1], n, n > 1 ? "s" : "", n > 1 ? "s" : "", pairs);
    render_dispatch_program(translate_program, p, false, true, p->code[1]);
    return p;
}

// ================================================================== vertex formats / fixed function tables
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

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    // integer-to-float (NVN *_UI2F / *_I2F: the integer's value as a float, the shader reads floats) - Vulkan's
    // USCALED / SSCALED; none at 32 bits there: those are read as the integer's bits (none seen in BOTW)
    case 0x51: return VK_FORMAT_R8_USCALED;
    case 0x52: return VK_FORMAT_R8_SSCALED;
    case 0x53: return VK_FORMAT_R16_USCALED;
    case 0x54: return VK_FORMAT_R16_SSCALED;
    case 0x55: return VK_FORMAT_R32_UINT;
    case 0x56: return VK_FORMAT_R32_SINT;
    case 0x57: return VK_FORMAT_R8G8_USCALED;
    case 0x58: return VK_FORMAT_R8G8_SSCALED;
    case 0x59: return VK_FORMAT_R16G16_USCALED;
    case 0x5A: return VK_FORMAT_R16G16_SSCALED;
    case 0x5B: return VK_FORMAT_R32G32_UINT;
    case 0x5C: return VK_FORMAT_R32G32_SINT;
    case 0x5D: return VK_FORMAT_R8G8B8_USCALED;
    case 0x5E: return VK_FORMAT_R8G8B8_SSCALED;
    case 0x5F: return VK_FORMAT_R16G16B16_USCALED;
    case 0x60: return VK_FORMAT_R16G16B16_SSCALED;
    case 0x61: return VK_FORMAT_R32G32B32_UINT;
    case 0x62: return VK_FORMAT_R32G32B32_SINT;
    case 0x63: return VK_FORMAT_R8G8B8A8_USCALED;
    case 0x64: return VK_FORMAT_R8G8B8A8_SSCALED;
    case 0x65: return VK_FORMAT_R16G16B16A16_USCALED;
    case 0x66: return VK_FORMAT_R16G16B16A16_SSCALED;
    case 0x67: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x68: return VK_FORMAT_R32G32B32A32_SINT;
    default: {
        static uint8_t told[256];
        if (!told[f & 255]++) LOG("[vk] vertex format nvn %#x not mapped: read as RGBA32F\n", f);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    case VK_FORMAT_R8G8B8_USCALED: return VK_FORMAT_R8G8B8A8_USCALED;
    case VK_FORMAT_R8G8B8_SSCALED: return VK_FORMAT_R8G8B8A8_SSCALED;
    case VK_FORMAT_R16G16B16_USCALED: return VK_FORMAT_R16G16B16A16_USCALED;
    case VK_FORMAT_R16G16B16_SSCALED: return VK_FORMAT_R16G16B16A16_SSCALED;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkFormat dyn_vi_fmt(uint32_t fmt) { return vertex_format_supported(vertex_format(fmt)); }

static VkBlendFactor blend_factor(uint8_t f) {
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
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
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

static VkStencilOp stencil_op(uint8_t o) {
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

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// The shader key's kind for an output into format f: rt_kind's, and on a Mali 5 / 6 (unsigned) and 7 / 8 (signed) for
// 16 / 8-bit integer components, so the fragment shader writes the register's low bits (translate.c) as NVIDIA's
// hardware stores them. Mali saturates a wider value instead: BOTW draws BC4 blocks through an RGBA16_UINT view with
// bits above 16 left over (SavageWindRecomp 9950b9e: NPC speech bubbles came out 0xFFFF). Other GPUs: as before (their
// shaders and pipeline keys unchanged). LARECOMP_RT_NARROW=0 / 1: off / on any GPU.
static int rt_kind_key(uint32_t f) {
    int k = rt_kind(f);
    if (!k) return 0;
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_RT_NARROW");
        on = e ? atoi(e) != 0 : vk_driver_is_mali();
    }
    if (!on) return k;
    switch (vk_format(f)) {
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16A16_UINT: return 5;
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8A8_UINT: return 6;
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R16G16B16A16_SINT: return 7;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_SINT: return 8;
    default: return k;
    }
}

// Colour target i's format as the draws write it: its view's, when the view names one. BOTW draws its BC4 noise volume
// through a view as RGBA16_UINT (a texel a block); typed by the texture's own format (BC: float), the fragment shader
// wrote floats to an integer target - zero blocks on Mali.
static uint32_t rt_format(int i) {
    return st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) ? st.rt.cview[i].format : st.rt.color[i]->format;
}

// ================================================================== graphics pipelines
// The draw's states set dynamically with extended dynamic state, baked into the pipeline where the driver lacks it
// (g_vk.eds false: Mali's older drivers); all zero otherwise, so the keys stay as they were. (Depth bias and primitive
// restart: as without extended dynamic state 2, PipeKey.prim_restart.) From LAS Recomp for Android (exec.c PipeFx).
typedef struct {
    uint8_t on, cull, ff, topo, dt, dw, dop, sten;
    uint8_t sop[2][4];  // per face: fail, pass, depth fail, compare
} PipeFx;

// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill, depth_clamp;
    uint8_t prim_restart;  // (no extended dynamic state 2 only: primitive restart is pipeline state then)
    uint32_t write_mask[8];
    PipeFx fx;
} PipeKey;

typedef struct {
    PipeKey k;
    uint64_t hash;
    VkPipeline pipe;
    _Atomic int state;   // 0 building, 1 ready, 2 failed
    uint32_t used_s;     // when it was last bound (g_exec_s: no clock read per draw)
    uint64_t seq;        // and that submission (pipe_evict)
    bool evicted;        // its VkPipeline destroyed by pipe_evict: built again at its next use
    uint32_t bump_frame; // (build_bump) the frame its queued build last moved to the queue head
    uint32_t retry_s;    // (failed for lack of memory) built again at its first use from then on (g_exec_s), 0: never
    uint8_t oom_tries;   // how often it failed so, one after the other
#if defined(__ANDROID__) || defined(__OHOS__)
    bool prewarmed;
#endif
} Pipe;
// A pipeline that failed for lack of memory (build_pipeline): pipe_evict frees the unused ones at once, whatever
// pipe_keep says. Before, the failure was for good - its draws dropped for the rest of the session: 15 failed with
// VK_ERROR_OUT_OF_DEVICE_MEMORY and ~25k draws skipped every 2 s until the game crashed a few seconds later (#520).
static _Atomic int pipe_oom;
// The vertex binding of a stream in a pipeline that reads the streams `used`: its number, or its place among them where
// the driver wants no gaps (g_vk.vb_compact).
static inline uint32_t vb_slot(uint32_t used, uint32_t s) {
    return g_vk.vb_compact ? (uint32_t)__builtin_popcount(used & ((1u << s) - 1)) : s;
}
static VkObjectCache pipe_cache;
static _Atomic size_t pipeline_keys;
static Pipe *last_pipeline;  // (draw_'s: the previous draw's, reused when nothing changed)

// Pipelines kept: on a Mali (and on low RAM) at most this many, the ones unused longest destroyed. Its driver keeps
// ~0.4 MB of the process's memory and a GPU mapping for each, and BOTW makes thousands over a long session: 5500
// pipelines, 2.3 GB of malloc and 61k memory mappings when a Mali-G720 crashed after ~30 minutes (#310, #316; the
// "fps drops after a while" reports). One unused for 30 s goes; built again (from the pipeline cache) at its next
// use, its draws skipped meanwhile as for a new one. LARECOMP_PIPE_KEEP=<n> (0: never).
static int pipe_keep(void) {
    static int keep = -1;
    if (keep < 0) {
        extern bool vk_low_ram(void);
        const char *e = getenv("LARECOMP_PIPE_KEEP");
        // (every GPU but Adreno's: an Xclipse 530 reached 8165 pipelines and 1.6 GB of malloc in an hour, an Xclipse 540
        // 4375 in 10 minutes, killed for low memory - #327 #345; Turnip's cost little each)
        keep = e ? atoi(e) : (g_vk.props.vendorID != 0x5143 || vk_low_ram()) ? 1500 : 0;
        if (keep > 0) LOG("[vk] pipelines kept: at most %d (the least recently used ones destroyed)\n", keep);
    }
    return keep;
}

static void pipe_evict(void) {
    static uint32_t next;
    int keep = pipe_keep();
    bool oom = atomic_exchange(&pipe_oom, 0) != 0;  // (out of memory: now, and down to 3/4 of the live ones)
    if (!oom && (keep <= 0 || g_exec_s < next)) return;
    next = g_exec_s + 10;  // (every 10 s)
    uint64_t evict_start = bench_clock();
    int live = 0;
    for (size_t i = 0; i < pipe_cache.capacity; i++) {
        Pipe *p = pipe_cache.entries[i].object;
        if (p && !p->evicted && atomic_load(&p->state) == 1) live++;
    }
    if (!oom && live <= keep) { bench_elapsed(BP_EVICT_NS, evict_start); return; }
    uint64_t done = vk_completed_seq();
    int target = oom ? live * 3 / 4 : keep * 4 / 5, gone = 0;
    if (live > target) mlnCmdCacheInvalidateAll("pipeline evict");
    // oldest first: two passes, the unused for 2 minutes, then for 30 s
    static const uint32_t ages[2] = {120, 30};  // (s)
    for (int pass = 0; pass < 2 && live > target; pass++) {
        uint32_t age = ages[pass];
        for (size_t i = 0; i < pipe_cache.capacity && live > target; i++) {
            Pipe *p = pipe_cache.entries[i].object;
            if (!p || p->evicted || p == last_pipeline || atomic_load(&p->state) != 1) continue;
            if (g_exec_s - p->used_s < age || p->seq > done) continue;
            long long mg0 = vk_mnow();
            vkDestroyPipeline(g_vk.dev, p->pipe, NULL);
            vk_mgrow_add(MG_GPIPE, mg0);  // (given back)
            p->pipe = VK_NULL_HANDLE;
            atomic_store(&p->state, 0);
            p->evicted = true;
            atomic_fetch_sub(&live_gpipes, 1);  // (built again: counted again)
            live--, gone++;
        }
    }
    bench_elapsed(BP_EVICT_NS, evict_start);
    if (evict_start) bench_add(BP_EVICTED, gone);
    static int nlog;
    if (gone && nlog++ < 20) LOG("[vk] pipelines: %d unused ones destroyed, %d kept\n", gone, live);
}

#if defined(__ANDROID__) || defined(__OHOS__)
static Pipe *pw_pending;
#define PW_PENDING_DECLARED
#endif

// ---- freeing programs and their pipelines (render thread; nothing building with them, the GPU done with them)
extern void mlnCmdCacheInvalidateAll(const char *why);
static void pipe_free(Pipe *pp) {
    mlnCmdCacheInvalidateAll("pipeline freed");
    if (pp == last_pipeline) last_pipeline = NULL;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (pp == pw_pending) pw_pending = NULL;
#endif
    if (pp->pipe) {
        long long mg0 = vk_mnow();
        vkDestroyPipeline(g_vk.dev, pp->pipe, NULL);
        vk_mgrow_add(MG_GPIPE, mg0);
        if (!pp->evicted && atomic_load(&pp->state) == 1) atomic_fetch_sub(&live_gpipes, 1);
    }
    free(pp);
}

// (a graphics program; compute ones: cs_free)
static void prog_free(Prog *p) {
    mlnCmdCacheInvalidateAll("program freed");
    if (p == last_prog) last_prog = NULL;
    long long mg0 = vk_mnow();
    if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
    if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
    vk_mgrow_add(MG_MODULE, mg0);  // (given back)
    if (p->layout) {
        vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
        atomic_fetch_sub(&live_programs, 1);  // (counted where compile_program made it)
    }
    for (int i = 0; i < 2; i++)
        if (p->set_layout[i]) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[i], NULL);
    maxwell_free(p->vi);
    maxwell_free(p->fi);
    free(p);
}

// Drops the entries whose object gone() says goes (the index rebuilt: lookups only on the render thread)
static void cache_drop(VkObjectCache *c, bool (*gone)(void *)) {
    VkObjectCache n = {0};
    for (size_t i = 0; i < c->capacity; i++) {
        VkObjectEntry e = c->entries[i];
        if (!e.key || (e.object && gone(e.object))) continue;
        vk_object_slot(&n, e.key)->object = e.object;
    }
    free(c->entries);
    *c = n;
}
static bool pipe_gone(void *o) { Pipe *pp = o; if (pp->k.prog->evict != 1) return false; pipe_free(pp); return true; }
static bool prog_gone(void *o) { Prog *p = o; if (p->evict != 1) return false; prog_free(p); return true; }

// Programs kept: like the pipelines (pipe_keep), on a Mali and on low RAM the ones unused for minutes are freed once
// more than this many are alive - their shader modules, layouts, translation and every pipeline made from them -
// and built again at their next use (its draws skipped meanwhile, as for a new one). They were never freed: 1513
// after 30 minutes when a Mali-G720 closed at Android's memory mappings limit (#450), 3757 after 3.5 hours (#420).
// Checked with the pipelines, every 10 s. LARECOMP_PROG_KEEP=<n> (0: never).
static int prog_keep(void) {
    static int keep = -1;
    if (keep < 0) {
        const char *e = getenv("LARECOMP_PROG_KEEP");
        keep = e ? atoi(e) : pipe_keep() > 0 ? 1000 : 0;
        if (keep > 0) LOG("[vk] programs kept: at most %d (the ones unused for minutes freed)\n", keep);
    }
    return keep;
}

static void prog_evict(void) {
    static uint32_t next;
    int keep = prog_keep(), live = atomic_load(&live_programs);
    if (keep <= 0 || g_exec_s < next || live <= keep) return;
    next = g_exec_s + 10;  // (every 10 s)
    uint64_t done = vk_completed_seq();
    int target = keep * 4 / 5, freed = 0, fpipes = 0;
    static uint32_t ages[2];  // (s: oldest first, the unused for 10 minutes, then for 3 - LARECOMP_PROG_AGE=<s>: the
                              // second, a test of freeing and building again)
    if (!ages[0]) {
        const char *e = getenv("LARECOMP_PROG_AGE");
        ages[1] = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 180;
        ages[0] = ages[1] > 600 ? ages[1] : 600;
        if (e) ages[0] = ages[1];
    }
    for (int pass = 0; pass < 2 && live > target; pass++) {
        int want = live - target, marked = 0;
        for (size_t i = 0; i < prog_cache.capacity; i++) {
            Prog *p = prog_cache.entries[i].object;
            if (!p) continue;
            p->evict = atomic_load(&p->state) == 1 && p != last_prog && g_exec_s - p->used_s >= ages[pass] && p->used_seq <= done;
        }
        // (a pipeline of its still building, or still in the GPU's hands, keeps it)
        for (size_t i = 0; i < pipe_cache.capacity; i++) {
            Pipe *pp = pipe_cache.entries[i].object;
            if (!pp || !pp->k.prog->evict) continue;
            if ((atomic_load(&pp->state) == 0 && !pp->evicted) || pp->seq > done) pp->k.prog->evict = 0;
        }
        for (size_t i = 0; i < prog_cache.capacity; i++) {  // (no more than needed)
            Prog *p = prog_cache.entries[i].object;
            if (p && p->evict) { if (marked < want) marked++; else p->evict = 0; }
        }
        if (!marked) continue;
        size_t np = pipe_cache.count;
        cache_drop(&pipe_cache, pipe_gone);
        fpipes += (int)(np - pipe_cache.count);
        cache_drop(&prog_cache, prog_gone);
        atomic_store(&pipeline_keys, pipe_cache.count);
        atomic_store(&program_keys, prog_cache.count);
        freed += marked, live -= marked;
    }
    static int nlog;
    if (freed && nlog++ < 20) LOG("[vk] programs: %d unused ones freed with %d pipeline keys, %d kept\n", freed, fpipes, live);
}

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

static bool build_pipeline_ex(Pipe *pp, bool cache_only) {
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        if (!cache_only) signal_build_done(&pp->state, 2);
        return false;
    }
    uint64_t bench_t0 = bench_clock();
    PipeKey *k = &pp->k;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->prog->fs, .pName = "main"}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (!g_vk.dyn_vi) {
        uint32_t na = 0, nb = 0, nd = 0;
        for (int i = 0; i < 32; i++)
            if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, vb_slot(k->used_streams, k->attr_bind[i]), k->attr_fmt[i], k->attr_off[i]};
        for (uint32_t s = 0; s < 17; s++) {
            if (!(k->used_streams & (1u << s))) continue;
            bool inst = k->divisor[s] != 0;
            uint32_t slot = vb_slot(k->used_streams, s);
            vb[nb++] = (VkVertexInputBindingDescription){slot, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){slot, k->divisor[s]};
        }
        dvi.vertexBindingDivisorCount = nd;
        dvi.pVertexBindingDivisors = vd;
        vi.pNext = nd ? &dvi : NULL;
        vi.vertexBindingDescriptionCount = nb;
        vi.pVertexBindingDescriptions = vb;
        vi.vertexAttributeDescriptionCount = na;
        vi.pVertexAttributeDescriptions = va;
    }
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class), .primitiveRestartEnable = k->prim_restart};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    // (no extended dynamic state 2: depth bias always on, "off" being a bias of zero - draw_ sets it either way)
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1,
                                                 .depthClampEnable = k->depth_clamp, .depthBiasEnable = !g_vk.eds2};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkDynamicState gdyn[20];
    uint32_t ngdyn = dyn_states(gdyn);
    if (g_vk.dyn_vi) gdyn[ngdyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = ngdyn, .pDynamicStates = gdyn};
    if (k->fx.on) {  // (no extended dynamic state: the draw's own, PipeFx)
        const PipeFx *x = &k->fx;
        ia.topology = (VkPrimitiveTopology)x->topo;
        rs.cullMode = x->cull;
        rs.frontFace = (VkFrontFace)x->ff;
        ds.depthTestEnable = x->dt;
        ds.depthWriteEnable = x->dw;
        ds.depthCompareOp = (VkCompareOp)x->dop;
        ds.stencilTestEnable = x->sten;
        ds.front = (VkStencilOpState){(VkStencilOp)x->sop[0][0], (VkStencilOp)x->sop[0][1], (VkStencilOp)x->sop[0][2], (VkCompareOp)x->sop[0][3]};
        ds.back = (VkStencilOpState){(VkStencilOp)x->sop[1][0], (VkStencilOp)x->sop[1][1], (VkStencilOp)x->sop[1][2], (VkCompareOp)x->sop[1][3]};
    }
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = g_vk.dyn_vi ? NULL : &vi, .pInputAssemblyState = &ia,
                                       .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                       .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
                                       .layout = k->prog->layout};
    if (!g_vk.dyn_render) {  // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat_ex(k->ncolor, k->color, k->depth, k->stencil, ms.rasterizationSamples, true);
        if (!crp) {
            if (cache_only) return false;
            pp->retry_s = g_exec_s + 5;
            atomic_store(&pipe_oom, 1);
            signal_build_done(&pp->state, 2);
            return false;
        }
        pi.pNext = ri.pNext, pi.renderPass = crp;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (cache_only) pi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    if (g_vk.exec_stats && !cache_only) pi.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    if (!cache_only) {  // LARECOMP_LOG_PIPE=1: each pipeline's shaders before the driver compiles them (a crash in its compiler: the
        // last line names the pair; their sources with LARECOMP_SAVE_MSL, build/glsl/<address>_vs|fs.glsl)
        static int logp = -1;
        if (logp < 0) logp = getenv("LARECOMP_LOG_PIPE") != NULL;
        if (logp) LOG("[pipe] compiling vs %llx fs %llx\n", (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1]);
    }
#endif
    long long mg0 = vk_mnow();
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = pcache_create_graphics(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipe);
    if (cache_only && r != VK_SUCCESS) {
        if (pipe != VK_NULL_HANDLE) vkDestroyPipeline(g_vk.dev, pipe, NULL);
        return false;
    }
    if (r == VK_SUCCESS) pp->pipe = pipe;
    else if (pipe != VK_NULL_HANDLE) vkDestroyPipeline(g_vk.dev, pipe, NULL);
    vk_mgrow_add(MG_GPIPE, mg0);
    if (!cache_only) {  // LARECOMP_PIPE_FAIL_OOM=<n>: the n-th to (n+19)-th pipelines built fail once as out of device memory (a test of
        // the retry, #520; twenty, so some of them are drawn again)
        static long fail_at = -1;
        static _Atomic long built;
        if (fail_at < 0) fail_at = getenv("LARECOMP_PIPE_FAIL_OOM") ? atol(getenv("LARECOMP_PIPE_FAIL_OOM")) : 0;
        long nth = fail_at > 0 && r == VK_SUCCESS ? atomic_fetch_add(&built, 1) + 1 : 0;
        if (nth && nth >= fail_at && nth < fail_at + 20) {
            vkDestroyPipeline(g_vk.dev, pp->pipe, NULL);
            pp->pipe = VK_NULL_HANDLE;
            r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    if (bench_t0) {
        bench_elapsed(BP_BUILD_NS, bench_t0);
        bench_record(BP_BUILDS, 1);
    }
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (r == VK_SUCCESS && g_vk.exec_stats && !cache_only) {  // (LARECOMP_SHADER_STATS) one line per compiled stage
        uint64_t fsh = hmix(1469598103934665603ull, (const void *)(uintptr_t)(k->prog->code[1] + 0x30), 0x200);
        VkPipelineInfoKHR pinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pp->pipe};
        VkPipelineExecutablePropertiesKHR props[4];
        uint32_t ne = 4;
        for (uint32_t e = 0; e < 4; e++) props[e] = (VkPipelineExecutablePropertiesKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR};
        if (vkGetPipelineExecutablePropertiesKHR(g_vk.dev, &pinfo, &ne, props) >= 0) {
            for (uint32_t e = 0; e < ne; e++) {
                VkPipelineExecutableInfoKHR ei = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = pp->pipe, .executableIndex = e};
                VkPipelineExecutableStatisticKHR sts[32];
                uint32_t ns = 32;
                for (uint32_t q = 0; q < 32; q++) sts[q] = (VkPipelineExecutableStatisticKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR};
                if (vkGetPipelineExecutableStatisticsKHR(g_vk.dev, &ei, &ns, sts) < 0) continue;
                char line[1024];
                int o = snprintf(line, sizeof line, "[stats] fs %016llx vs %llx fs %llx %s:", (unsigned long long)fsh,
                                 (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1], props[e].name);
                for (uint32_t q = 0; q < ns && o < (int)sizeof line - 64; q++) {
                    if (sts[q].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR)
                        o += snprintf(line + o, sizeof line - o, " %s=%llu", sts[q].name, (unsigned long long)sts[q].value.u64);
                    else if (sts[q].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR)
                        o += snprintf(line + o, sizeof line - o, " %s=%lld", sts[q].name, (long long)sts[q].value.i64);
                }
                LOG("%s\n", line);
            }
        }
    }
#endif
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS) {
        atomic_fetch_add(&live_gpipes, 1);
        pp->oom_tries = 0;
    }
    if (r != VK_SUCCESS) {  // (each failing key once: its draws are dropped - for lack of memory, until a retry)
        static int n;
        // Out of host memory again after the unused pipelines were freed: some drivers say it of a pipeline they can't
        // build at all (Maleoon, #636). It is tried again later and later, and frees nothing more.
        bool host = r == VK_ERROR_OUT_OF_HOST_MEMORY, mem = host || r == VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if (mem && pp->oom_tries < 8) pp->oom_tries++;
        uint32_t wait = host ? 5u << (pp->oom_tries - 1) : 5;  // (s: 5, 10 ... 640)
        bool free_unused = mem && !(host && pp->oom_tries > 1);
        char what[96] = "";
        if (mem) snprintf(what, sizeof what, " - out of memory%s, built again in %u s",
                          free_unused ? ": unused pipelines freed" : "", wait);
        if (n++ < 20) LOG("[vk] graphics pipeline failed (%d): vs %llx fs %llx%s\n", (int)r,
                          (unsigned long long)k->prog->code[0], (unsigned long long)k->prog->code[1], what);
        if (mem) pp->retry_s = g_exec_s + wait;
        if (free_unused) atomic_store(&pipe_oom, 1);
    }
    signal_build_done(&pp->state, r == VK_SUCCESS ? 1 : 2);
    return r == VK_SUCCESS;
}

static void build_pipeline(void *arg) {
    (void)build_pipeline_ex((Pipe *)arg, false);
}

// A draw skipped because its pipeline or program is still queued moves that job to the head of its queue (at most
// once every 15 frames per object; Mali by default, LARECOMP_BUILD_BUMP=1/0 overrides, LARECOMP_AB=<n>:bump).
static bool build_bump_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_BUILD_BUMP");
        on = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
    }
    extern int vk_ab(const char *what);
    int ab = vk_ab("bump");
    return ab >= 0 ? ab == 1 : on;
}
static bool bump_due(uint32_t *bump_frame) {
    uint32_t f = (uint32_t)renderer_present_count();
    if (*bump_frame && f - *bump_frame < 15) return false;
    *bump_frame = f ? f : 1;
    return true;
}
static bool bump_queue(pthread_mutex_t *lock, pthread_cond_t *cond, Job **head, Job **tail, void *arg) {
    Job *j = mw_job_steal(lock, head, tail, arg);
    if (!j) return false;
    pthread_mutex_lock(lock);
    j->next = *head;
    *head = j;
    if (!*tail) *tail = j;
    pthread_cond_signal(cond);
    pthread_mutex_unlock(lock);
    return true;
}
static void build_bump(Pipe *pp) {
    if (!build_bump_on() || !bump_due(&pp->bump_frame)) return;
    bump_queue(&jobs_lock, &jobs_cond, &jobs_head, &jobs_tail, pp);
}
static void prog_bump(Prog *p) {
    if (!p || !build_bump_on() || !bump_due(&p->bump_frame)) return;
    atomic_store_explicit(&p->urgent, 1, memory_order_relaxed);
    if (!bump_queue(&jobs_lock, &jobs_cond, &jobs_head, &jobs_tail, p))
        bump_queue(&tjobs_lock, &tjobs_cond, &tjobs_head, &tjobs_tail, p);
}

static void build_pipeline_urgent(Pipe *pp) {
#if defined(__ANDROID__) || defined(__OHOS__)
    WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, pp->k.prog ? pp->k.prog->code[1] : 0);
#endif
    uint64_t t0 = plat_now_ns();
    build_pipeline(pp);
    account_build_wait(plat_now_ns() - t0);
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_wd_leave(wm);
#endif
}

static void schedule_pipeline_build(Pipe *pp, bool keep) {
    if (sync_shaders()) {
#if defined(__ANDROID__) || defined(__OHOS__)
        if (!g_inline_steal) {
            WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, pp->k.prog ? pp->k.prog->code[1] : 0);
            run_job_ex(build_pipeline, pp, false);
            vk_wd_leave(wm);
            return;
        }
#endif
        run_job_ex(build_pipeline, pp, false);
        return;
    }
    if (keep && urgent_shaders_on()) {
        build_pipeline_urgent(pp);
        return;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (g_vk.pipe_cache_ctrl && g_vk.pcache && !g_vk.exec_stats && !g_inline_steal) {
        uint64_t frame = renderer_present_count();
        warm_inline_budget_refresh(frame);
        if (vk_warm_budget_allow(&warm_budget, frame)) {
            WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, pp->k.prog ? pp->k.prog->code[1] : 0);
            uint64_t t0 = plat_now_ns();
            bool hit = build_pipeline_ex(pp, true);
            uint64_t dt = plat_now_ns() - t0;
            vk_warm_budget_account(&warm_budget, frame, dt);
            account_build_wait(dt);
            vk_wd_leave(wm);
            if (hit) {
                atomic_fetch_add_explicit(&stat_warm_pipe_hits, 1, memory_order_relaxed);
                return;
            }
            if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
                signal_build_done(&pp->state, 2);
                return;
            }
            atomic_fetch_add_explicit(&stat_warm_pipe_misses, 1, memory_order_relaxed);
        }
    }
#endif
    run_job_ex(build_pipeline, pp, false);
}

static int job_queue_len(const Job *j) {
    int n = 0;
    while (j && n < 100000) { n++; j = j->next; }
    return n;
}
#if defined(__ANDROID__) || defined(__OHOS__)
#include "pipeline_prewarm.inc"
// Running/queued background jobs and the age of the longest running one. Locks are taken one queue at a time (never
// nested, as jobs_lock -> tjobs_lock is the workers' order) so this cannot deadlock with worker sign-off.
void vk_bg_compile_info(int *active, int *queued, int *max_age_ms) {
    int aj = 0, qj = 0, at = 0, qt = 0, aw = 0, qw = 0, age = 0;
    pthread_mutex_lock(&jobs_lock);
    aj = jobs_active, qj = job_queue_len(jobs_head);
    pthread_mutex_unlock(&jobs_lock);
    pthread_mutex_lock(&tjobs_lock);
    at = tjobs_active, qt = job_queue_len(tjobs_head);
    pthread_mutex_unlock(&tjobs_lock);
    pthread_mutex_lock(&wjobs_lock);
    aw = wjobs_active, qw = job_queue_len(wjobs_head);
    pthread_mutex_unlock(&wjobs_lock);
    int wa = 0, wage = 0;
    vk_wd_jobs_info(&wa, &wage);
    if (wa > aj + at + aw) aj += wa - (aj + at + aw);  // (a thread between pop and begin: still running)
    if (wage > age) age = wage;
    if (active) *active = aj + at + aw;
    if (queued) *queued = qj + qt + qw;
    if (max_age_ms) *max_age_ms = age;
}
// Overlay (perf_overlay.mm): 1 while shader translation, pipeline compilation or prewarm seeding is still running.
int vk_bg_compile_busy(void) {
    if (!jobs_all_idle()) return 1;
    return pw_pending && !pw_pending->evicted && atomic_load(&pw_pending->state) == 0;
}
#else
void vk_bg_compile_info(int *active, int *queued, int *max_age_ms) {
    int aj = 0, qj = 0, at = 0, qt = 0;
    pthread_mutex_lock(&jobs_lock);
    aj = jobs_active, qj = job_queue_len(jobs_head);
    pthread_mutex_unlock(&jobs_lock);
    pthread_mutex_lock(&tjobs_lock);
    at = tjobs_active, qt = job_queue_len(tjobs_head);
    pthread_mutex_unlock(&tjobs_lock);
    if (active) *active = aj + at;
    if (queued) *queued = qj + qt;
    if (max_age_ms) *max_age_ms = 0;
}
#endif

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static TexBackend *feedback_snap[4];  // (the snapshot copy itself: array views of it are made at binding)
static int nfeedback;
static int g_inplace_copy = -1;  // (those targets copied instead; -1: not decided yet this boot - vk_exec_reset)
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static bool snap_fb_dirty[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++)
        if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_fb_dirty[i] = false; snap_why[i] = snap_reason; }
}
static void snapshots_invalidate_for(NvnTexture *t, const char *why) {
    snap_reason = why;
    snapshots_invalidate(t);
}
static void snapshots_mark_fb_dirty(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if (snap_tex[i] == t && snap_ok[i]) snap_fb_dirty[i] = true;
}
static void snapshots_flush_fb_dirty(const char *why) {
    for (int i = 0; i < 8; i++)
        if (snap_fb_dirty[i]) { snap_fb_dirty[i] = false; if (snap_ok[i]) { snap_ok[i] = false; snap_why[i] = why; } }
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

// A shader texture's handle: the bound texture's (64-bit handles from cbuf offset 0x20), or for a bindless access the
// 32-bit handle the shader reads from a constant buffer (translate.c: the cbuf load that defines the handle register)
static uint64_t shader_texture_handle(int stage, const ShaderTexture *st_) {
    if (st_->bindless) {
        const Range *u = st_->bindless_cbuf >= 3 && st_->bindless_cbuf < 21 ? &st.ubuf[stage][st_->bindless_cbuf - 3] : NULL;  // (cbuf_base 3)
        if (!u || !u->addr || (uint64_t)st_->bindless_offset + 4 > u->size) return 0;
        return *(const uint32_t *)(uintptr_t)(u->addr + st_->bindless_offset);
    }
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    return (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
}

static NvnTexEntry *shader_texture_entry(int stage, ShaderTexture *st_) {
    uint64_t h = shader_texture_handle(stage, st_);
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return &((NvnTexEntry *)st.tpool->entries)[tic];
}

// The 3D scene upscaled for this draw (scene_upscale): sampled instead of the scene texture, at its scale.
static struct { NvnTexture *t; TexBackend *img; VkImageView view; float sx, sy; } scene_up;

// That upscaled image seen through the game's own swizzle for the scene texture. BOTW's quick menu (weapons, shields)
// draws its 1280x720 copy of the world full-screen like a scene composite, through a view forcing alpha to one; the
// copy's alpha is 0, so the plain view drew it transparent - a black background.
static VkImageView scene_up_view(const NvnTexEntry *e) {
    const uint8_t *s = e->has_view && (e->view.setmask & 8) ? e->view.swizzle : e->tex->swizzle;
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) c[0] = 2, c[1] = 3, c[2] = 4, c[3] = 5;  // (never set: identity)
    if (vk_format_alpha_one(e->tex->format))
        for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
    if (c[0] == 2 && c[1] == 3 && c[2] == 4 && c[3] == 5) return scene_up.view;
    // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
    VkComponentMapping sw = {(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                             (VkComponentSwizzle)(c[3] + 1)};
    return vk_image_view(scene_up.img, VK_IMAGE_VIEW_TYPE_2D, scene_up.img->format, 0, 1, 0, 1, sw, VK_IMAGE_ASPECT_COLOR_BIT);
}
static void scene_upscale(Prog *pr, CmdRec *r);

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    NvnTexEntry *e = shader_texture_entry(stage, st_);
    return e ? e->tex : NULL;
}

static bool view_overlaps_rt(const NvnTexEntry *e, const NvnTextureView *rv, bool has_rv) {
    uint32_t r_lv = has_rv && (rv->setmask & 1) ? rv->base_level : 0;
    uint32_t r_ly = has_rv && (rv->setmask & 2) ? rv->min_layer : 0;
    if (r_lv != 0 || r_ly != 0) return false;
    uint32_t lv0 = e->has_view && (e->view.setmask & 1) ? e->view.base_level : 0;
    uint32_t nlv = e->has_view && (e->view.setmask & 1) && e->view.num_levels ? e->view.num_levels : (e->tex->levels > lv0 ? e->tex->levels - lv0 : 1);
    uint32_t ly0 = e->has_view && (e->view.setmask & 2) ? e->view.min_layer : 0;
    uint32_t nly = e->has_view && (e->view.setmask & 2) && e->view.num_layers ? e->view.num_layers : 1;
    return r_lv >= lv0 && r_lv < lv0 + nlv && r_ly >= ly0 && r_ly < ly0 + nly;
}

static bool is_attachment_entry(const NvnTexEntry *e) {
    if (!e || !e->tex) return false;
    {   // LARECOMP_FEEDBACK_ANY_LAYER=1 (test): an array / mipmapped target sampled at any of its layers or levels
        static int any = -1;
        if (any < 0) any = getenv("LARECOMP_FEEDBACK_ANY_LAYER") != NULL;
        if (any && (e->tex->layout.layers > 1 || e->tex->levels > 1))
            for (int i = 0; i < st.rt.ncolor; i++) if (e->tex == st.rt.color[i]) return true;
    }
    if (e->tex == st.rt.depth && view_overlaps_rt(e, &st.rt.dview, st.rt.has_dview != 0)) return true;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (e->tex == st.rt.color[i] && view_overlaps_rt(e, &st.rt.cview[i], st.rt.has_cview[i] != 0)) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        for (int i = 0; i < nsnaps; i++) if (!snaps[i].key) { s = &snaps[i]; break; }
        if (!s) {
            if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        }
        s->key = t;
    }
    TexBackend *d = &s->copy;
    // Every layer and level of a 2D / array texture. BOTW's terrain builds its height array (1024x1024x8 R16, 4 levels)
    // by sampling the array while it renders into it: each layer from the previous one (fs 91fe757c), each level from
    // the level above (fs 35da1c5a), both through a sampler2DArray. A one-layer copy can't be bound there - those
    // reads got an empty dummy, layers 3-7 and the mips stayed zero, and that ground was drawn flat and low
    // (forests floating below the plateau, Link sunk into the grass).
    uint32_t nl = src->depth > 1 ? 1 : (src->layers ? src->layers : 1), nm = src->levels ? src->levels : 1;
#if defined(__ANDROID__) || defined(__OHOS__)
    uint8_t src_bc_astc = src->bc_astc_mode;
#endif
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format || d->layers != nl ||
                     d->levels != nm ||
#if defined(__ANDROID__) || defined(__OHOS__)
                     d->bc_astc_mode != src_bc_astc ||
#endif
                     false)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = nm, .arrayLayers = nl,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = nl; d->levels = nm;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = nl > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
#if defined(__ANDROID__) || defined(__OHOS__)
        d->bc_astc_mode = src_bc_astc;
#endif
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ||
        (b->format != VK_FORMAT_D32_SFLOAT_S8_UINT && b->format != VK_FORMAT_D32_SFLOAT)) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_ready((uint64_t)n * 4);
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first, and feedback caches forget dead pointers
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
    for (int i = 0; i < 8; i++)
        if (snap_tex[i] == t) { snap_tex[i] = NULL; snap_ok[i] = false; snap_fb_dirty[i] = false; }
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) snaps[i].key = NULL;
    for (int i = 0; i < ninplace; i++) if (inplace_tex[i] == t) inplace_tex[i] = NULL;
}
void vk_alias_reset(void) {
    naliases = 0;
    ninplace = 0;
    for (int i = 0; i < 8; i++) { snap_tex[i] = NULL; snap_ok[i] = false; snap_fb_dirty[i] = false; }
    for (int i = 0; i < nsnaps; i++) snaps[i].key = NULL;
}  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

// The attachments a draw writes: bit i color target i (its shader outputs it and its channel mask lets it through),
// bit 8 depth / stencil.
static uint32_t draw_writes(const Prog *pr) {
    uint32_t w = 0;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((pr->fs_out_mask >> (i * 4)) & 0xF) && ((st.channel_mask >> (i * 4)) & 0xF)) w |= 1u << i;
    if (st.rt.depth && ((st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)))) w |= 1u << 8;
    return w;
}

// LARECOMP_FEEDBACK_SNAP_LARGE=1 (Turnip default; =0 disables): a large depth-writing draw (>= 256 vertices/indices)
// that samples a color target it also writes reads a fresh snapshot copy instead of sampling in place (up to 8/frame).
static uint32_t fb_draw_count;
static Prog *fetch_base;  // (the normal program of the variant this draw was given: draw_ falls back if the new pass lacks a view)
static void resolve_feedback(Prog **ppr, uint32_t draw_written) {
    Prog *pr = *ppr;
    nfeedback = 0;
    bool snap_synced = false;  // (GBUF_SNAP_FUSE: one full barrier for all snapshots of this draw)
    ninplace = 0;
    fetch_base = NULL;
    inplace_att_due = false;
    uint64_t fa_mask = 0;  // (the fragment textures - bit per slot - the variant reads as input attachments)
    static int snap_large = -1;
    if (snap_large < 0) {
        const char *e = getenv("LARECOMP_FEEDBACK_SNAP_LARGE");
#if defined(__ANDROID__) || defined(__OHOS__)
        snap_large = e ? atoi(e) != 0 : g_vk.is_turnip;
#else
        snap_large = e && atoi(e) != 0;
#endif
        if (snap_large) LOG("[vk] large depth-writing draws that sample their own colour targets read copies (%s)\n",
                            e ? "LARECOMP_FEEDBACK_SNAP_LARGE" : "Turnip default");
    }
    static uint64_t large_frame;
    static int large_draws;
    if (snap_large && renderer_present_count() != large_frame) large_frame = renderer_present_count(), large_draws = 0;
    bool large = snap_large && fb_draw_count >= 256 && st.rt.depth && st.ds[0] && st.ds[1] && large_draws < 8;
    bool large_taken = false;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    static int always = -1;
    if (always < 0) always = getenv("LARECOMP_FEEDBACK_ALWAYS") != NULL;
    if (!always && pr->vi->ntex == 0 && pr->fi->ntex == 0) return;  // (nothing can sample an attachment)
    uint32_t written = draw_written | (in_pass && !st.rt_dirty ? pass_written : 0);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    // LARECOMP_FEEDBACK_INPUT_ATT: where the loop below would end the pass for a colour target this pass wrote, a
    // fragment shader that reads it at its own pixel gets its input-attachment variant after a BY_REGION barrier.
    if (!always && g_inplace_copy == 0 && in_pass && !st.rt_dirty && !pr->fetch_n && vk_feedback_input_att() &&
        AB("copy") != 1 && AB("fbnobreak") != 1 && AB("inatt") != 0) {
        uint8_t fa_slot[4], fa_att[4];
        int fa_n = 0;
        bool fa_ok = true;
        for (int sg = 0; sg < 2 && fa_ok; sg++)
            for (int i = 0; i < infos[sg]->ntex && fa_ok; i++) {
                NvnTexEntry *e = shader_texture_entry(sg, &infos[sg]->tex[i]);
                if (!is_attachment_entry(e)) continue;
                NvnTexture *t = e->tex;
                uint32_t bit = 0;
                if (t == st.rt.depth) bit |= 1u << 8;
                for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) bit |= 1u << k;
                if (!bit || !(pass_written & bit)) continue;
                const ShaderTexture *tx = &infos[sg]->tex[i];
                int k = __builtin_ctz(bit);
                const char *why = (bit & (1u << 8)) ? "depth" : sg != 1 ? "vertex stage" : (bit & (bit - 1)) ? "several targets" :
                                  fa_n == 4 ? "more than 4" : tx->type != TEXTYPE_2D || tx->shadow || tx->is_array || tx->is_image ? "not a plain 2D texture" :
                                  !pass_cview_vk[k] ? "target not in the pass" :
                                  (large && (draw_written & bit)) ? "SNAP_LARGE" : i >= 64 ? "slot" : NULL;
                if (why) {
                    fa_ok = false;
                    static uint64_t told[16];
                    static int ntold;
                    bool seen = false;
                    for (int q = 0; q < ntold; q++) seen |= told[q] == g_cur_fs_hash;
                    if (!seen && ntold < 16) {
                        told[ntold++] = g_cur_fs_hash;
                        LOG("[vk] fs %016llx: no input attachment variant (slot %d of %s %d: %s) - the pass ends\n",
                            (unsigned long long)g_cur_fs_hash, i, sg ? "fragment" : "vertex", k, why);
                    }
                    continue;
                }
                fa_slot[fa_n] = (uint8_t)i, fa_att[fa_n] = (uint8_t)k, fa_n++;
            }
        if (fa_ok && fa_n > 0) {
            Prog *v = get_program_fetch(pr, fa_slot, fa_att, fa_n);
            if (v && atomic_load_explicit(&v->state, memory_order_acquire) == 1) {
                for (int k = 0; k < fa_n; k++) fa_mask |= 1ull << fa_slot[k];
                fetch_base = pr;
                *ppr = v;
            }
        }
    }
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexEntry *e = shader_texture_entry(sg, &infos[sg]->tex[i]);
            if (!is_attachment_entry(e)) continue;
            NvnTexture *t = e->tex;
            bool fresh = false;
            if (!always) {
                uint32_t bit = 0;
                if (t == st.rt.depth) bit |= 1u << 8;
                for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) bit |= 1u << k;
                if (bit && !(written & bit)) {
                    stat_feedback_reads++;
                    if (g_debug_frame && t == st.rt.depth) {  // (debug frames: the depth sampled in place, as it is now)
                        static int nd;
                        char path[128];
                        snprintf(path, sizeof path, "build/fbdepth_%03d_inplace.pgm", nd++);
                        vk_end_pass();
                        debug_save_depth(vk_tex(t, true), path);
                    }
                    continue;
                }
                // A color target the draw writes, sampled in place too (LARECOMP_FEEDBACK_COPY=1: copied, as before).
                // BOTW's terrain decals (fs f984e489, in the G-buffer pass) read and write two of its targets, a
                // barrier every one or two: 32 pairs of 1280x720 copies a frame on the Great Plateau, 11 of its 40 ms
                // of GPU. In place, where a copy was made the pass ends instead, if it wrote the target - begin_pass's
                // barrier makes those writes visible, as the copy had them - and the draws that would have shared the
                // copy (until a barrier, a change of targets or a write by a draw not reading it: the snapshot
                // bookkeeping) share that pass. Those passes of a few draws run in system memory on Turnip (~0.02 ms).
                // Only the writes before the game's last barrier (NVN's rule) left the ground dark: its draws don't
                // fence every write they then read. Sampling a target the pass writes is a feedback loop Vulkan leaves
                // undefined (without VK_EXT_attachment_feedback_loop_layout): Automatic is on for Adreno 8xx Turnip and
                // for ARM's Mali driver (#549: a Mali-G615 r44p1 drew it right, 27.6 -> 29.7 fps and 25% -> 88% of the
                // time at 30, the copies gone; TOTKRecompAndroid's G720 likewise), off elsewhere; settings.h
                // inplace_reads On / Off over it, LARECOMP_FEEDBACK_INPLACE=1 / 0 too; LARECOMP_FEEDBACK_COPY=1 forces
                // copies on any driver.
                if (g_inplace_copy < 0) {
                    const char *fi_raw = getenv("LARECOMP_FEEDBACK_INPLACE");
                    const char *fi = (fi_raw && *fi_raw) ? fi_raw : NULL;
                    bool inplace = fi ? atoi(fi) != 0 : false;
                    bool fb_copy = getenv("LARECOMP_FEEDBACK_COPY") != NULL;
                    const char *why = fb_copy ? "LARECOMP_FEEDBACK_COPY" : fi ? "LARECOMP_FEEDBACK_INPLACE" : "automatic";
#if defined(__ANDROID__) || defined(__OHOS__)
                    extern bool vk_driver_is_turnip(void);
                    extern bool vk_driver_is_mali(void);
                    extern bool vk_turnip_path_on(int setting);
                    int ir_set = g_settings.inplace_reads;
                    if (!fi) {
#if defined(__OHOS__)
                        // Baseline: in-place feedback reads on by default on OHOS (validated on Maleoon: copy mode
                        // +2.8ms GPU / -1.56 fps). LARECOMP_FEEDBACK_INPLACE=0 still forces copies.
                        inplace = true;
                        why = "baseline";
#else
                        bool mali_on = vk_driver_is_mali() && ir_set != 0;  // (Automatic or On: #549)
                        inplace = (vk_driver_is_turnip() && vk_turnip_path_on(ir_set)) || mali_on;
                        if (!fb_copy)
                            why = ir_set < 0 ? "automatic" : "settings";
#endif
                    }
#endif
                    g_inplace_copy = fb_copy || !inplace;
                    LOG("[vk] targets a draw writes, sampled by it: %s (%s)\n", g_inplace_copy ? "copies" : "in place", why);
                }
                extern int vk_ab(const char *what);
                if (!g_inplace_copy && large && bit && bit < 1u << 8 && (draw_written & bit)) fresh = true;
                if (!g_inplace_copy && !fresh && bit && bit < 1u << 8 && AB("copy") != 1) {
                    TexBackend *b0 = t->backend;
                    if (!b0 || !b0->gpu_owned) {
                        for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t) snaps[k].key = NULL;
                        snapshots_invalidate_for(t, "unowned");
                    }
                    int si = -1;
                    for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
                    if (sg == 1 && ((fa_mask >> i) & 1)) inplace_att_due = true;
                    else if (in_pass && !st.rt_dirty && (pass_written & bit) && (pass_att_used & bit) && si >= 0 && snap_ok[si] &&
                             AB("fbnobreak") != 1)
                        st.rt_dirty = true, stat_inplace_breaks++, prof_dirty[0]++;
                    if (si < 0 || !snap_ok[si]) {
                        if (in_pass && !st.rt_dirty && (pass_written & bit) && AB("fbnobreak") != 1) {
                            if (sg == 1 && ((fa_mask >> i) & 1)) inplace_att_due = true;
                            else if (AB("fbbar") == 1) inplace_bar_due = true;
                            else st.rt_dirty = true, stat_inplace_breaks++, prof_dirty[0]++;
                        }
                        if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
                        snap_ok[si] = true;
                        snap_fb_dirty[si] = false;
                    }
                    if (ninplace < 4) inplace_tex[ninplace++] = t;
                    stat_feedback_reads++;
                    continue;
                }
            }
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            if (fresh) large_taken = true;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            TexBackend *b0 = t->backend;
            bool was_unowned = !b0 || !b0->gpu_owned;
            TexBackend *src = vk_tex(t, true);
            if (was_unowned) {
                bool uploaded_sync = false;
                for (int k = 0; k < st.rt.ncolor; k++) {
                    if (st.rt.color[k] != t) continue;
                    uint32_t lv = st.rt.has_cview[k] && (st.rt.cview[k].setmask & 1) ? st.rt.cview[k].base_level : 0;
                    if (!lv && wb_eligible(t, src, 0)) {
                        uploaded_sync = vk_tex_upload_for_load(t);
                        break;
                    }
                }
                for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t) snaps[k].key = NULL;
                snapshots_invalidate_for(t, uploaded_sync ? "cpu-upload" : "unowned");
            }
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && !fresh && si >= 0 && snap_ok[si] && existing) {
                feedback_tex[nfeedback] = t;
                feedback_snap[nfeedback] = &existing->copy;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            if (!gbuf_snap_fuse_on() || !snap_synced) {
                vk_full_barrier(cb);
                snap_synced = true;
            }
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            for (uint32_t lv = 0; lv < dst->levels; lv++) {
                uint32_t w = src->width >> lv, h = src->height >> lv;
                VkImageCopy rg = {.srcSubresource = {src->aspect, lv, 0, dst->layers}, .dstSubresource = {src->aspect, lv, 0, dst->layers},
                                  .extent = {w ? w : 1, h ? h : 1, 1}};
                vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            }
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
                snap_synced = false;
            }
            feedback_tex[nfeedback] = t;
            feedback_snap[nfeedback] = dst;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (!fresh) {
                if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
                snap_ok[si] = true;
                snap_fb_dirty[si] = false;
            }
            if (in_pass && !st.rt_dirty) prof_dirty[1]++;
            st.rt_dirty = true;
        }
    if (large_taken) large_draws++;
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

#if defined(__ANDROID__) || defined(__OHOS__)
// Constant buffers read in place (LARECOMP_UBO_DIRECT=1): with the guest heap placed in GPU memory (vk_heap_place) a
// constant buffer there can be bound as it is, at its offset in the heap buffer, instead of copied for every draw
// (~3 ms of a 60 fps frame in BOTW 1.8.2's world, ~8000 copies). Not the ones the game rewrites inside a command list
// (nvnCommandBufferUpdateUniformBuffer, about one per draw: a draw before the update must not see it, which only a
// copy keeps): their 256-byte blocks are marked when the update is recorded (cmdbuf.c), before the render thread
// translates that list, and stay copied.
#include "ubo_marks.h"
enum { UBO_INLINE_SLOTS = 1 << 16 };
static _Atomic uint64_t ubo_inline[UBO_INLINE_SLOTS];  // block index + 1 (open addressing, capped at 3/4)
static _Atomic uint32_t ubo_inline_span[UBO_INLINE_SLOTS];
static UboMarks ubo_marks = {.blk = ubo_inline, .span = ubo_inline_span, .slots = UBO_INLINE_SLOTS, .shift = 48};
static int ubo_inline_slot(uint64_t blk) { return ubo_marks_slot(&ubo_marks, blk); }
static bool ubo_inline_has(uint64_t blk) { return ubo_marks_has(&ubo_marks, blk); }
void vk_ubo_inline_mark(uint64_t addr, uint64_t size) {
    if (ubo_marks_add(&ubo_marks, addr, size))
        LOG("[vk] ubo_inline table reached 3/4 (%u/%u): new blocks default to copied\n",
            ubo_marks_cap(&ubo_marks), (unsigned)UBO_INLINE_SLOTS);
}
static bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);  // (below gmem_buf)
static bool cbwin_bind(int stage, int k, uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);
static bool gmem_placed_(void);
static uint64_t cbwin_row_(uint64_t addr, uint64_t size);
#endif
// (cbwin) the patch buffers of the draw being bound, vertex and fragment: shader.h maxwell_cb_window
static CbpatchBuf cbw_patch[2];
static uint64_t cbw_patch_ver[2] = {1, 1};  // (CPU-2: CBP dedupe cache key; with patch stability: content hash, 0 = empty)
static int cbw_patch_stable_env = -1;
static int cbw_patch_stable_on(void) {
    if (cbw_patch_stable_env < 0) {
        const char *e = getenv("LARECOMP_CBWIN_PATCH_STABLE");
        cbw_patch_stable_env = e && *e && atoi(e) != 0;
        if (cbw_patch_stable_env) LOG("[vk] cbwin patch version stability: on (LARECOMP_CBWIN_PATCH_STABLE)\n");
    }
    return cbw_patch_stable_env;
}
static void cbw_patch_reset(int sg) {
    if (cbw_patch[sg].m[0]) {
        if (cbw_patch_stable_on()) cbw_patch_ver[sg] = 0;  // empty content has a fixed key
        else cbw_patch_ver[sg]++;
    }
    memset(cbw_patch[sg].m, 0, sizeof cbw_patch[sg].m);
}
static CbpatchDedupe g_cbpatch_dedupe;

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
// BOTW's half-size passes on a scaled scene (from SavageWindRecomp's up_fix, MIT): the draws that bring its half-size
// buffers (lighting, the sun's shadow mask, the clouds) back to the full image pick, per pixel, the half-size texel whose
// depth is nearest (the deferred lighting's fs 966dae9aeabc743a and its variants, the clouds' fs c233c59930c7a676:
// textureGather of the half-size depth, then the sample point moved toward the best texel). The gather reads the scaled
// image's texels; the move is in the game's: the vertex shader takes the texel grid from a constant row (c[3] row 18 =
// 1600, 900, 1/1600, 1/900), the clouds their step from a fragment constant (1/800, 1/450). Scaled - Video > Internal
// resolution above the game's 1600x900 (75% or 100% of a 3200x1440 screen) - each pixel's lighting came from texels off
// at every depth edge: a dark mesh of dotted lines over the ground and along edges, gone at 50% (players, 2026-10-28).
// In draws that gather from a texture at their target's scale, a vertex constant row (w, h, 1/w, 1/h) with (w, h) the
// target's size times 1/4 .. 4 becomes that size times the gathered texture's own scale, and a fragment constant pair
// (1/w, 1/h) of the gathered texture's size its allocated texel. At the game's own size nothing changes.
// LARECOMP_NO_UPSAMPLE_FIX=1: as before.
static struct { uint32_t gw, gh; float sx, sy; uint32_t tw, th, aw, ah; } up_fix;  // (the draw in progress; sx 0: not one)

static bool up_patch(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {  // the vertex stage's texel grid
    const float *g = (const float *)(uintptr_t)addr;
    static float buf[0x10000 / 4];
    static int nlog;
    bool found = false;
    uint64_t nw = (size < sizeof buf ? size : sizeof buf) / 4;
    for (uint64_t i = 0; i + 3 < nw; i += 4) {  // (a vec4: 16-byte aligned)
        float w = g[i], h = g[i + 1];
        if (!(w >= 16 && h >= 16) || fabsf(w * g[i + 2] - 1) > 1e-5f || fabsf(h * g[i + 3] - 1) > 1e-5f) continue;
        bool match = false;
        for (int k = -2; k <= 2 && !match; k++) {
            float f = k < 0 ? 1.0f / (float)(1 << -k) : (float)(1 << k);
            match = w == (float)up_fix.gw * f && h == (float)up_fix.gh * f;
        }
        if (!match) continue;
        if (!found) memcpy(buf, g, nw * 4);
        found = true;
        buf[i] = w * up_fix.sx, buf[i + 1] = h * up_fix.sy;
        buf[i + 2] = g[i + 2] / up_fix.sx, buf[i + 3] = g[i + 3] / up_fix.sy;
        if (nlog < 4) {
            nlog++;
            LOG("[upsample] %ux%u target at %.2fx%.2f: texel grid %gx%g -> %gx%g (vertex constant buffer row %llu)\n", up_fix.gw,
                up_fix.gh, up_fix.sx, up_fix.sy, w, h, buf[i], buf[i + 1], (unsigned long long)(i / 4));
        }
    }
    if (found) *out = ubo_span(vk_transient_copy(buf, nw * 4, 256), nw * 4);
    return found;
}

static bool up_patch_frag(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {  // the fragment stage's step
    if (!up_fix.tw || !up_fix.th || (up_fix.tw == up_fix.aw && up_fix.th == up_fix.ah)) return false;
    const float *g = (const float *)(uintptr_t)addr;
    float tx = 1.0f / (float)up_fix.tw, ty = 1.0f / (float)up_fix.th;
    static float buf[0x10000 / 4];
    static int nlog;
    bool found = false;
    uint64_t nw = (size < sizeof buf ? size : sizeof buf) / 4;
    for (uint64_t i = 0; i + 1 < nw; i += 2) {  // (a vec2: 8-byte aligned)
        if (fabsf(g[i] - tx) > tx * 1e-5f || fabsf(g[i + 1] - ty) > ty * 1e-5f) continue;
        if (!found) memcpy(buf, g, nw * 4);
        found = true;
        buf[i] = 1.0f / (float)up_fix.aw, buf[i + 1] = 1.0f / (float)up_fix.ah;
        if (nlog < 4) {
            nlog++;
            LOG("[upsample] %ux%u texture at %ux%u: fragment texel size %g %g -> %g %g (word %llu)\n", up_fix.tw, up_fix.th,
                up_fix.aw, up_fix.ah, tx, ty, buf[i], buf[i + 1], (unsigned long long)i);
        }
    }
    if (found) *out = ubo_span(vk_transient_copy(buf, nw * 4, 256), nw * 4);
    return found;
}

// nn::ui2d: a pane (its vertex constants f, cb3, at least 0x230 bytes) at the layout's middle in x whose rectangle is
// as wide as the 1280-unit layout, centred - at any height and y (a full screen's black, a band across it). The
// rectangle drawn: cb3[33] (size, then origin), in the textured panes' vertex shaders and the window panes' alike (a
// window's frame pieces each; cb3[11] is the whole window's size - by it, every piece of the menu's 4590-wide windows
// counted, the hearts and the rupee too, and moved out g times farther: they jumped when the menu's page turned).
// Off the middle too when it still covers the wide screen there (half its width past the offset by the wide screen's
// half, 640 g units: a menu's dark bands, 4590 wide, slide with its pages - clipped as narrower panes, they left lighter
// strips each side). A fixed 960 (g up to 1.5) clipped them too early on a 20:9 screen: its sides flashed lighter as
// the inventory's pages turned (#195).
static float wide_half(void) {
    extern float widescreen_factor(void);
    return 640.0f * fmaxf(1.0f, widescreen_factor()) + 1.0f;
}
static bool full_width_pane(const float *f) {
    float ax = fabsf(f[19]);
    return f[132] >= 1279.5f && fabsf(f[134] + f[132] * 0.5f) < 0.5f && (ax < 1.0f || f[132] * 0.5f - ax >= wide_half());
}

// A layout pane whose transformed bounds cover the full 720-unit height and at least a full screen width overlapping
// the viewport (full-screen fades, blurred world backdrops, and 4542-wide sliding pause menu dimmers).
static bool tall_full_cover(const float *f) {
    if (!(f[132] > 0.0f && f[132] < 100000.0f && f[133] > 0.0f && f[133] < 100000.0f)) return false;
    if (!(fabsf(f[17]) < 0.01f && fabsf(f[18]) < 0.01f && fabsf(f[20]) < 0.01f && fabsf(f[22]) < 0.01f))
        return false;
    float x0 = f[19] + f[16] * f[134], x1 = f[19] + f[16] * (f[134] + f[132]);
    if (x0 > x1) { float t = x0; x0 = x1; x1 = t; }
    float y0 = f[23] + f[21] * (f[135] - f[133]), y1 = f[23] + f[21] * f[135];
    if (y0 > y1) { float t = y0; y0 = y1; y1 = t; }
    if (!isfinite(x0) || !isfinite(x1) || !isfinite(y0) || !isfinite(y1)) return false;
    return (x1 - x0) >= 1279.5f && x0 < 639.5f && x1 > -639.5f && y0 <= -359.5f && y1 >= 359.5f;
}

static void tall_fit_proj(float *m, float g, bool vert_plus, bool fixed) {
    if (vert_plus) {
        if (fixed) { for (int i = 4; i < 8; i++) m[i] *= g; }
    } else {
        if (!fixed) { for (int i = 0; i < 4; i++) m[i] *= g; }
        for (int i = 4; i < 8; i++) m[i] *= g;
    }
}

// ... or a piece of a window that is (cb3[11]: the window's size): not clipped to the 16:9 part in the menus - the
// menu's dimming is such a window, drawn in pieces (clipped, the cutout at its sides came back). Not moved by it.
// A narrow piece wholly past the layout's side is no part of the screen's cover, though: the inventory's black box
// (x 716, y -170, every other frame), a piece of one of its 4590-wide windows, flickered at the screen's right edge (#195).
static bool full_width_window(const float *f) {
    float ax = fabsf(f[19]);
    if (!full_width_pane(f) && ax - f[132] * 0.5f > 640.0f && f[132] < 400.0f && !ENV("LARECOMP_WINDOW_PIECES_WIDE"))
        return false;
    // Its own rectangle across the whole wide screen: the inventory's dark layer (x 0, 4542 wide from -2295) - by the
    // window's size alone, which that pane's constants held only in some frames (4590, then 0), it was clipped to the
    // 16:9 part every few frames and the screen's sides flashed lighter (#195)
    if (f[132] >= 1279.5f && f[132] < 100000.0f && f[19] + f[134] <= -wide_half() && f[19] + f[134] + f[132] >= wide_half())
        return true;
    return full_width_pane(f) || (f[44] >= 1279.5f && f[44] < 100000.0f && f[45] > 0 && f[46] == 0 && f[47] == 0 &&
                                  (ax < 1.0f || f[44] * 0.5f - ax >= wide_half()));
}

// LARECOMP_LOG_PANEFIX=1 (diagnosis): each layout draw cbuf_info changes for the wide screen, and why
static void panefix_log(const char *why, const float *f) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_PANEFIX") != NULL;
    if (!on) return;
    extern bool framepace_in_menu(void);
    extern bool widescreen_in_menu(void);
    LOG("[panefix] frame %llu fs %016llx %s x %.1f r33 %.0f %.0f r11 %.0f %.0f menu %d/%d\n", (unsigned long long)renderer_present_count(),
        (unsigned long long)g_cur_fs_hash, why, f[19], f[132], f[133], f[44], f[45], framepace_in_menu(), widescreen_in_menu());
}

// (Batch 5 LARECOMP_CBUF_MEMO) Plain guest-cbuf path memo: skips the up_fix/ubo_direct/widescreen/cbwin/diagnostic
// checks and guest_copy's own hash lookup when the same (addr, size) was resolved in this submission and no inline
// write (gcopy_gen) happened since. Anything that can transform the buffer takes the normal path and is not cached.
typedef struct { uint64_t seq, gen, addr, rsize, size, ver; VkDescriptorBufferInfo d; } CbufMemo;
#define CBUF_MEMO_SLOTS 1024
static CbufMemo cbuf_memo[CBUF_MEMO_SLOTS];
static int cbuf_memo_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("LARECOMP_CBUF_MEMO");
        m = e && *e && atoi(e) != 0;
        if (m && (getenv("LARECOMP_UBO_DIRECT") && atoi(getenv("LARECOMP_UBO_DIRECT")))) m = 0;
        if (m && (getenv("LARECOMP_AB") || getenv("LARECOMP_LOG_CBUF") || getenv("LARECOMP_LOG_FS_CB") ||
                  getenv("LARECOMP_DEBUG_ON_FS_CB") || getenv("LARECOMP_DUMP_CBUF_FS"))) m = 0;
    }
    return m;
}
static int fast_diag_on(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("LARECOMP_FAST_DIAG"); m = e && *e && atoi(e) != 0; }
    return m;
}
static int cbuf_diag_on(void) {
    static int m = -1;
    if (m < 0) {
        m = getenv("LARECOMP_DUMP_CBUF_FS") || getenv("LARECOMP_LOG_FS_CB") || getenv("LARECOMP_DEBUG_ON_FS_CB") ||
            getenv("LARECOMP_LOG_CBUF") ? 1 : 0;
    }
    return m;
}
static VkDescriptorBufferInfo cbuf_info_full(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        // OHOS: reuse the driver-constants copy when this stage's sbuf table (and compute ubuf/gx..gz) is identical to
        // the previous draw of the same submission (most draws). LARECOMP_DRV_CACHE=0 disables it for A/B.
        static struct {
            uint64_t seq, size;
            int stage;
            uint32_t gx, gy, gz;
            Range ub[16], sb[16];
            VkDescriptorBufferInfo d;
        } dcache[3];
        uint64_t dsize = si->cbuf_size[0] > 0x800 ? 0x800 : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (dsize < 0x500 && stage == 5) dsize = 0x500;
        static int drv_cache = -1;
        if (drv_cache < 0) drv_cache = getenv("LARECOMP_DRV_CACHE") ? atoi(getenv("LARECOMP_DRV_CACHE")) != 0 : 1;
        int cslot = stage == 5 ? 2 : stage == 1 ? 1 : stage == 0 ? 0 : -1;
        if (drv_cache && cslot >= 0) {
            uint64_t seq = vk_pending_seq();
            typeof(dcache[0]) *c = &dcache[cslot];
            bool same = c->seq == seq && c->stage == stage && c->size == dsize && c->d.buffer != VK_NULL_HANDLE;
            if (same && stage == 5) same = c->gx == gx && c->gy == gy && c->gz == gz;
            for (int i = 0; same && i < 16; i++)
                same = c->sb[i].addr == st.sbuf[stage][i].addr && c->sb[i].size == st.sbuf[stage][i].size;
            if (same && stage == 5)
                for (int i = 0; same && i < 16; i++)
                    same = c->ub[i].addr == st.ubuf[5][i].addr && c->ub[i].size == st.ubuf[5][i].size;
            if (same) { if (cpu_probe_on()) cp.cbuf_k0_hit++; return c->d; }
            uint32_t drv[0x800 / 4] = {0};
            if (stage == 5) {
                drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
                for (int i = 0; i < 16; i++) {
                    uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                    u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                    uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                    e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
                }
            } else {
                uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
                for (int i = 0; i < 16; i++) {
                    uint32_t *e = &drv[(base + 16 * i) / 4];
                    e[0] = (uint32_t)st.sbuf[stage][i].addr;
                    e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                    e[2] = (uint32_t)st.sbuf[stage][i].size;
                }
            }
            VkDescriptorBufferInfo d = ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, dsize, 256), dsize);
            c->seq = seq; c->size = dsize; c->stage = stage; c->gx = gx; c->gy = gy; c->gz = gz;
            memcpy(c->sb, st.sbuf[stage], sizeof c->sb);
            if (stage == 5) memcpy(c->ub, st.ubuf[5], sizeof c->ub);
            c->d = d;
            return d;
        }
        uint32_t drv[0x800 / 4] = {0};
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[stage][i].addr;
                e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                e[2] = (uint32_t)st.sbuf[stage][i].size;
            }
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        // (Batch 1) same shader stage + same submission: identical span, skip guest_copy/hash
        static struct { uint64_t seq, addr, size; VkDescriptorBufferInfo d; } k1c[3];
        int cs = stage == 5 ? 2 : stage == 1 ? 1 : stage == 0 ? 0 : -1;
        uint64_t addr = ss->code_addr + ss->const_offset, seq = vk_pending_seq();
        if (cs >= 0 && k1c[cs].seq == seq && k1c[cs].addr == addr && k1c[cs].size == size) {
            if (cpu_probe_on()) cp.cbuf_k1_hit++;
            return k1c[cs].d;
        }
        if (cpu_probe_on()) cp.cbuf_k1_miss++;
        VkDescriptorBufferInfo d = ubo_span(guest_copy(addr, size), size);
        if (cs >= 0) k1c[cs] = (typeof(k1c[cs])){seq, addr, size, d};
        return d;
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    CbufMemo *cbuf_memo_e = NULL;
    if (cbuf_memo_mode() && (stage == 0 || stage == 1) && !g_debug_frame && !(up_fix.sx > 0) &&
        !((si->cbwin_mask >> k) & 1u) &&
        !(stage == 0 && idx == 0 && st.rt.ncolor && st.rt.color[0] &&
          vk_texture_scale_group(st.rt.color[0]) == RS_OUT)) {
        uint64_t hm = (r.addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
        CbufMemo *cm = &cbuf_memo[(hm ^ (hm >> 32)) & (CBUF_MEMO_SLOTS - 1)];
        uint64_t seq = vk_pending_seq(), gen = gcopy_gen;
        uint64_t ver = cbuf_range_ver(r.addr, size);
        if (cm->seq == seq && cm->gen == gen && cm->ver == ver && cm->addr == r.addr && cm->rsize == r.size && cm->size == size) {
            if (cpu_probe_on()) cp.cbuf_memo_hits++;
            return cm->d;
        }
        if (cpu_probe_on()) cp.cbuf_memo_misses++;
        cbuf_memo_e = cm;
        cm->seq = seq; cm->gen = gen; cm->ver = ver; cm->addr = r.addr; cm->rsize = r.size; cm->size = size;
    }
    if (!fast_diag_on() || g_debug_frame || cbuf_diag_on()) {
    if (g_debug_frame && getenv("LARECOMP_DUMP_CBUF_FS")) {
        // (diagnosis) LARECOMP_DUMP_CBUF_FS=<fs hash>+<fs hash>...: in debug frames, every constant buffer of those
        // fragment shaders' draws, as floats (the first 0x400 bytes)
        static uint64_t want[16];
        static int nwant = -1;
        if (nwant < 0) {
            nwant = 0;
            for (const char *e = getenv("LARECOMP_DUMP_CBUF_FS"); *e && nwant < 16;) {
                want[nwant++] = strtoull(e, (char **)&e, 16);
                while (*e == '+' || *e == ',') e++;
            }
        }
        bool hit = false;
        for (int i = 0; i < nwant; i++) hit |= want[i] == g_cur_fs_hash;
        if (hit) {
            const float *f = (const float *)(uintptr_t)r.addr;
            uint64_t n = size < 0x400 ? size / 4 : 0x100;
            LOG("[cbdump] frame %llu fs %016llx stage %d cb%d size %llx:", (unsigned long long)renderer_present_count(),
                (unsigned long long)g_cur_fs_hash, stage, k, (unsigned long long)size);
            for (uint64_t i = 0; i < n; i++) LOG(" %g", f[i]);
            LOG("\n");
        }
    }
    {   // LARECOMP_LOG_FS_CB=<fs hash>:<stage 0 vs / 1 fs>:<cbuf>:<first row>:<rows> (diagnosis): that cbuf of the first
        // draw of that fragment shader each frame, as floats - a value that jumps for one frame shows here
        static uint64_t want = ~0ull, last_frame = ~0ull;
        static int wstage, wk, wrow, wrows;
        if (want == ~0ull) {
            const char *e = getenv("LARECOMP_LOG_FS_CB");
            want = 0;
            if (e) {
                unsigned long long h;
                if (sscanf(e, "%llx:%d:%d:%d:%d", &h, &wstage, &wk, &wrow, &wrows) == 5) want = h;
            }
        }
        if (want && g_cur_fs_hash == want && stage == wstage && k == wk && renderer_present_count() != last_frame) {
            last_frame = renderer_present_count();
            char line[2048];
            int n = 0;
            const float *f = (const float *)(uintptr_t)r.addr;
            for (int i = wrow * 4; i < (wrow + wrows) * 4 && (uint64_t)(i * 4) < size && n < (int)sizeof line - 32; i++)
                n += snprintf(line + n, sizeof line - n, "%s%g", i % 4 ? " " : " | ", f[i]);
            LOG("[fscb] frame %llu cb%d:%s\n", (unsigned long long)last_frame, k, line);
        }
    }
    {   // LARECOMP_DEBUG_ON_FS_CB=<fs hash>:<stage>:<cbuf>:<float index>:<below> (diagnosis): a debug frame (as F9) the
        // frame after that float of the first draw of that fragment shader drops under <below> - the moment a hit-stop
        // starts (cb10's time step), caught without timing a key press. Three times a run at most.
        static uint64_t want = ~0ull, last_frame = ~0ull;
        static int wstage, wk, wi, fired;
        static float below, prev = 1e30f;
        if (want == ~0ull) {
            const char *e = getenv("LARECOMP_DEBUG_ON_FS_CB");
            want = 0;
            if (e) {
                unsigned long long h;
                if (sscanf(e, "%llx:%d:%d:%d:%f", &h, &wstage, &wk, &wi, &below) == 5) want = h;
            }
        }
        if (want && g_cur_fs_hash == want && stage == wstage && k == wk && renderer_present_count() != last_frame &&
            (uint64_t)(wi * 4 + 4) <= size) {
            last_frame = renderer_present_count();
            float v = ((const float *)(uintptr_t)r.addr)[wi];
            if (v < below && prev >= below && fired < 3) {
                extern volatile int g_debug_frame_request;
                g_debug_frame_request = 1;
                fired++;
                LOG("[fscb] frame %llu cb%d[%d] %g -> %g: debug frame next\n", (unsigned long long)last_frame, k, wi, prev, v);
            }
            prev = v;
        }
    }
    {   // LARECOMP_LOG_CBUF=<fs hash>: the first floats of the draws of that fragment shader get in cb3 (its stage's
        // first game buffer), as copied - a race with the game's writes shows here without a debug frame's timing
        static uint64_t want = ~0ull;
        if (want == ~0ull) want = getenv("LARECOMP_LOG_CBUF") ? strtoull(getenv("LARECOMP_LOG_CBUF"), NULL, 16) : 0;
        if (want && g_cur_fs_hash == want && k == 3 && stage != 0) {
            const float *f = (const float *)(uintptr_t)r.addr;
            LOG("[cbuf] %llx: %.3f %.3f %.3f %.3f + %.3f %.3f %.3f %.3f\n", (unsigned long long)r.addr, f[0], f[1], f[2],
                f[3], f[4], f[5], f[6], f[7]);
        }
        if (want && g_cur_fs_hash == want && k == 3 && stage == 0) {  // (and the vertex stage's, 40 floats)
            const float *f = (const float *)(uintptr_t)r.addr;
            char line[640];
            int n = 0;
            for (int i = 0; i < 40 && i * 4 < (int)size; i++) n += snprintf(line + n, sizeof line - n, "%s%.3f", i % 4 ? " " : " | ", f[i]);
            LOG("[cbuf] vs %llx size %llx:%s\n", (unsigned long long)r.addr, (unsigned long long)size, line);
        }
    }
    }
    if (up_fix.sx > 0 && (stage == 0 || stage == 1)) {  // (a scaled scene's half-size upsample: up_fix - before the
        VkDescriptorBufferInfo d;                       //  in-place reads, which would bind the game's own values)
        if (stage == 0 ? up_patch(r.addr, size, &d) : up_patch_frag(r.addr, size, &d)) return d;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    {
        VkDescriptorBufferInfo d;
        if (ubo_direct(r.addr, size, &d)) return d;
    }
#endif
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    // (Batch 1) every branch below is gated on the colour target being an RS_OUT (HUD/UI) target: keep world scene
    // draws (RS_SCENE) out of the whole block instead of checking its constants on every vertex cbuf.
    if (stage == 0 && idx == 0 && size >= 64 && st.rt.ncolor && st.rt.color[0] &&
        vk_texture_scale_group(st.rt.color[0]) == RS_OUT) {
        // Widescreen: what the HUD's layouts draw through the widened camera moves out towards the screen's edge
        // (widescreen.c widescreen_hud_shift), in its own copy. nn::ui2d's panes: the layout camera's projection in
        // cb3[0..3], the pane's matrix in cb3[4..6] (its x at [4][3]); its text: one matrix, projection times the pane's,
        // whose origin (the text's start) shows where it is - its rows 0 plus a share of row 3 move it on the screen.
        extern float widescreen_hud_shift(float x, float y);
        extern float widescreen_factor(void);
        extern bool widescreen_ui_centred(void);
        const float *f = (const float *)(uintptr_t)r.addr;
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        {   // LARECOMP_LOG_PANES=n (finding the HUD's pieces: widescreen.c widescreen_hud_top): every nth frame (1: 600th), the
            // layouts' panes (x, y in layout units) and texts (their matrix)
            static int lp = -1;
            if (lp < 0) {
                const char *e = getenv("LARECOMP_LOG_PANES");
                lp = e ? atoi(e) > 1 ? atoi(e) : 600 : 0;
            }
            uint64_t pf = renderer_present_count();
            if (lp && pf % lp == 0 && t0 && f[12] == 0 && f[13] == 0 && f[14] == -1.0f && f[1] == 0 && f[2] == 0)
                LOG("[panes] frame %llu fs %016llx size %#llx %s x %.1f y %.1f sx %.3f sy %.3f proj %.4f %.4f row0 %.3f %.3f %.3f %.3f row1 %.3f %.3f %.3f %.3f centre %d a %.4f w %.3f\n",
                    (unsigned long long)pf, (unsigned long long)g_cur_fs_hash, (unsigned long long)size, f[15] == 0 ? "pane" : "text",
                    size >= 0x230 ? f[19] : 0, size >= 0x230 ? f[23] : 0, size >= 0x230 ? f[16] : 0, size >= 0x230 ? f[21] : 0, f[0], f[5],
                    f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], widescreen_ui_centred(), f[0] != 0.0f ? fabsf(f[5] / f[0]) : 0.0f, f[15]);
        }
        if (t0 && vk_texture_scale_group(t0) == RS_OUT && f[12] == 0 && f[13] == 0 && f[14] == -1.0f && f[1] == 0 && f[2] == 0 &&
            f[0] > 0) {
            // The minimap group up top with the on-screen controls (widescreen.c widescreen_hud_top): a pane's y (f[23],
            // layout units) and a text's origin (its rows 1 plus a share of row 3: 360 layout units an NDC unit) - and
            // the widescreen move out to the edge below, done here too
            extern float widescreen_hud_top(float x, float y);
            extern float widescreen_hud_shift(float x, float y);
            extern bool widescreen_narrow_vert_plus(void);
            extern bool widescreen_in_menu(void);
            extern bool widescreen_cropped(void);
            bool centred = widescreen_ui_centred();
            float g = centred ? widescreen_factor() : 1.0f, a = fabsf(f[5] / f[0]);
            bool tall = centred && g >= 9.0f / 16.0f && g < 0.999f;
            bool vert_plus = tall && widescreen_narrow_vert_plus();
            bool adapted = fabsf(a - 16.0f / 9.0f * g) < 0.01f, fixed = fabsf(a - 16.0f / 9.0f) < 0.01f;
            bool pane = size >= 0x230 && f[15] == 0 && (adapted || fixed);
            bool text = !pane && f[15] > 1.0f;
            float lx = pane ? f[19]
                     : text ? (vert_plus ? f[3] / f[15] * 640.0f
                                         : f[3] / f[15] * (tall && fixed ? 1.0f : g) * 640.0f)
                            : 0;
            float ly = pane ? f[23]
                     : text ? (vert_plus && !fixed ? f[7] / f[15] * 360.0f / g : f[7] / f[15] * 360.0f)
                            : 0;
            // (the disc itself, at 510, -240: the same shader draws another piece of the group at 328, -302 - in a shrine,
            // with no minimap, it came and went and took the group up and down with it every second, #261)
            if (pane && g_cur_fs_hash == 0xd1d87dfe0c81ad63ull && fabsf(lx - 510.0f) < 30.0f && fabsf(ly + 240.0f) < 30.0f) {
                extern void widescreen_minimap_seen(void);  // (the minimap's disc, at 510, -240: it's on screen)
                widescreen_minimap_seen();
            }
            if (pane && g_cur_fs_hash == 0x9b989759db6e6606ull && fabsf(lx) < 1.0f &&
                ((ly < -200.0f && ly > -270.0f) || fabsf(ly) < 80.0f)) {
                // (a talk's box, at 0, -235; or the same box in the middle - a sign's text, a message: its rounded ends
                // moved out to the screen's edges, #304)
                extern void widescreen_talk_seen(void);
                widescreen_talk_seen();
                static bool told;
                if (!told && fabsf(ly) < 80.0f) told = true, LOG("[widescreen] a message box in the middle (y %.0f)\n", ly);
            }
            if (tall) {
                if (pane && g_cur_fs_hash == 0x3911f651724ed296ull && fabsf(lx) < 1.0f &&
                    fabsf(fabsf(ly) - 304.0f) < 1.0f) {
                    extern void widescreen_scope_seen(void);  // (the scope's frame bars: keep 16:9 crop with bars)
                    widescreen_scope_seen();
                }
                if (pane && g_cur_fs_hash == 0xe91b1fb6e1eb920bull && full_width_pane(f) && widescreen_in_menu())
                    widescreen_map_seen();  // (the map's terrain)
                bool cropped = widescreen_cropped();
                if (!cropped && widescreen_in_menu() && pane && g_cur_fs_hash == 0xe91b1fb6e1eb920bull && full_width_pane(f)) {
                    // Stretch map terrain vertically to fill the narrow display (matching map_open markers/headers).
                    panefix_log("tall-map-terrain", f);
                    if (adapted) {
                        VkSpan c = vk_transient_copy(f, size, 256);
                        float *m = (float *)c.ptr;
                        if (vert_plus) { for (int i = 4; i < 8; i++) m[i] /= g; }
                        else { for (int i = 0; i < 4; i++) m[i] *= g; }
                        return ubo_span(c, size);
                    }
                } else {
                    // Preserve full-height covers (fades, blurred pause world, 4542-wide sliding dimmers) while
                    // leaving title/scope unstretched so present_crop letterboxes them cleanly.
                    bool is_backdrop = pane && g_wide_backdrop && fabsf(f[19]) < 1.0f &&
                                       (g_cur_fs_hash == 0xc94630386244616eull || g_cur_fs_hash == 0xd4fa32dabc35066cull);
                    bool is_cover = !cropped && pane && tall_full_cover(f);
                    // Full-width edge bands (e.g. loading screen 1280x275 cream header) extend their outer screen-touching
                    // edge to +-360/g while pinning their interior seam in place.
                    float y_lo = 0, y_hi = 0, e_need = 0;
                    bool band_cand = !cropped && !widescreen_map_open(g) && pane && (adapted || fixed) && full_width_pane(f) &&
                                     fabsf(f[20]) < 0.01f && f[21] > 0.01f && fabsf(f[22]) < 0.01f &&
                                     f[133] >= 16.0f && f[133] < 719.5f;
                    if (band_cand) {
                        y_lo = f[23] + f[21] * (f[135] - f[133]);
                        y_hi = f[23] + f[21] * f[135];
                    }
                    bool top_band = band_cand && isfinite(y_lo) && isfinite(y_hi) && y_hi >= 359.5f &&
                                    y_lo > -359.5f && y_lo < 359.5f;
                    bool bot_band = band_cand && isfinite(y_lo) && isfinite(y_hi) && y_lo <= -359.5f &&
                                    y_hi < 359.5f && y_hi > -359.5f;
                    if (top_band || bot_band) e_need = 360.0f / g - (top_band ? y_hi : -y_lo);
                    if (pane && (adapted || fixed) && (is_backdrop || is_cover)) {
                        panefix_log(is_cover ? "tall-full-cover" : "tall-backdrop", f);
                        if (is_cover && !widescreen_in_menu()) {
                            extern void widescreen_band_seen(void);
                            widescreen_band_seen();
                        }
                        if (adapted) {
                            VkSpan c = vk_transient_copy(f, size, 256);
                            float *m = (float *)c.ptr;
                            if (vert_plus) { for (int i = 4; i < 8; i++) m[i] /= g; }
                            else { for (int i = 0; i < 4; i++) m[i] *= g; }
                            return ubo_span(c, size);
                        }
                    } else if (top_band || bot_band) {
                        if (!widescreen_in_menu()) {
                            extern void widescreen_band_seen(void);
                            widescreen_band_seen();
                        }
                        if (e_need > 0.5f || !vert_plus || fixed) {
                            if (e_need > 0.5f) panefix_log(top_band ? "tall-top-band" : "tall-bot-band", f);
                            VkSpan c = vk_transient_copy(f, size, 256);
                            float *m = (float *)c.ptr;
                            tall_fit_proj(m, g, vert_plus, fixed);
                            if (e_need > 0.5f) {
                                float s = 1.0f + e_need / (f[21] * f[133]);
                                float pivot = top_band ? (f[135] - f[133]) : f[135];
                                m[21] = f[21] * s;
                                m[23] = f[23] - (pivot / f[133]) * e_need;
                            }
                            return ubo_span(c, size);
                        }
                    } else if (!cropped && widescreen_map_open(g) && ((pane && (adapted || fixed)) || text)) {
                        // Spread map panes/markers/texts vertically to match full-height terrain, keeping full-width
                        // map headers/bars (height >= 607.5 or y beyond +-360.5) stretched with the terrain.
                        panefix_log(pane ? "tall-map-pane" : "tall-map-text", f);
                        VkSpan c = vk_transient_copy(f, size, 256);
                        float *m = (float *)c.ptr;
                        if (pane) {
                            tall_fit_proj(m, g, vert_plus, fixed);
                            bool stretch_y = full_width_pane(f) ||
                                             (fabsf(f[23]) < 1.0f &&
                                              (f[133] >= 607.5f || f[135] - f[133] < -360.5f || f[135] > 360.5f));
                            if (stretch_y) {
                                for (int i = 20; i < 24; i++) m[i] /= g;
                            } else {
                                m[23] = fabsf(f[23]) <= 360.0f ? f[23] / g
                                                               : f[23] + copysignf(360.0f * (1.0f / g - 1.0f), f[23]);
                            }
                        } else {
                            if (vert_plus) {
                                if (fixed) { for (int i = 4; i < 7; i++) m[i] *= g; }
                                else m[7] /= g;
                            } else {
                                if (!fixed) { for (int i = 0; i < 4; i++) m[i] *= g; }
                                for (int i = 4; i < 7; i++) m[i] *= g;
                            }
                        }
                        return ubo_span(c, size);
                    } else if (pane || text) {
                        // Fit regular 2D UI (including condensed !fixed text) and anchor perimeter HUD groups to edges.
                        extern float widescreen_hud_anchor(float x, float y), widescreen_hud_anchor_text(float x, float y);
                        float dy = widescreen_hud_top(lx, ly) +
                                   (text ? widescreen_hud_anchor_text(lx, ly) : widescreen_hud_anchor(lx, ly));
                        if (vert_plus) {
                            if (!fixed) {
                                if (dy != 0) {
                                    VkSpan c = vk_transient_copy(f, size, 256);
                                    float *m = (float *)c.ptr;
                                    if (pane) m[23] += dy;
                                    else for (int i = 0; i < 4; i++) m[4 + i] += dy * g / 360.0f * m[12 + i];
                                    return ubo_span(c, size);
                                }
                            } else {
                                VkSpan c = vk_transient_copy(f, size, 256);
                                float *m = (float *)c.ptr;
                                if (pane && dy != 0) m[23] += dy;
                                if (text && dy != 0) for (int i = 0; i < 4; i++) m[4 + i] += dy / 360.0f * m[12 + i];
                                for (int i = 4; i < 8; i++) m[i] *= g;
                                return ubo_span(c, size);
                            }
                        } else {
                            VkSpan c = vk_transient_copy(f, size, 256);
                            float *m = (float *)c.ptr;
                            if (pane && dy != 0) m[23] += dy;
                            if (text && dy != 0) for (int i = 0; i < 4; i++) m[4 + i] += dy / 360.0f * m[12 + i];
                            tall_fit_proj(m, g, false, fixed);
                            return ubo_span(c, size);
                        }
                    }
                }
            } else {
                float dy = pane || text ? widescreen_hud_top(lx, ly) : 0;
                if (dy != 0) {
                    VkSpan c = vk_transient_copy(f, size, 256);
                    extern float widescreen_hud_shift_text(float x, float y);
                    float *m = (float *)c.ptr, dx = !centred ? 0 : pane ? widescreen_hud_shift(lx, ly) : widescreen_hud_shift_text(lx, ly);
                    if (pane) m[23] += dy, m[19] += dx;
                    else {
                        for (int i = 0; i < 4; i++) m[4 + i] += dy / 360.0f * m[12 + i];
                        for (int i = 0; dx != 0 && i < 4; i++) m[i] += dx / (640.0f * g) * m[12 + i];
                    }
                    return ubo_span(c, size);
                }
            }
        }
        if (widescreen_ui_centred() && widescreen_factor() > 1.001f && t0 && vk_texture_scale_group(t0) == RS_OUT &&
            f[12] == 0 && f[13] == 0 && f[14] == -1.0f && f[1] == 0 && f[2] == 0) {
            float g = widescreen_factor();
            float a = f[0] != 0.0f ? fabsf(f[5] / f[0]) : 0.0f;  // (the layout camera's aspect: a text's is y-flipped)
            extern bool framepace_in_menu(void);
            if (g_debug_frame && size >= 0x230 && f[15] == 0)
                LOG("[pane] fs %016llx x %.1f y %.1f m %.3f %.3f proj %.3f %.3f wide %d\n", (unsigned long long)g_cur_fs_hash, f[19],
                    f[23], f[16], f[21], f[0], f[5], g_wide_backdrop);
            {   // LARECOMP_LOG_MAP=1 (#620): the full-width panes drawn in a menu, every 30th frame - is the map's terrain
                // (fs e91b1fb6) among them, with the aspect this branch expects (adapted: proj y/x = 16/9 * g)?
                extern bool widescreen_in_menu(void);
                static int lm = -1;
                if (lm < 0) lm = getenv("LARECOMP_LOG_MAP") != NULL;
                if (lm && size >= 0x230 && f[15] == 0 && f[0] > 0 && renderer_present_count() % 30 == 0 && widescreen_in_menu() &&
                    full_width_pane(f))
                    LOG("[widescreen] full-width pane fs %016llx proj %.4f %.4f (want %.4f) x %.1f y %.1f%s\n",
                        (unsigned long long)g_cur_fs_hash, f[0], f[5], 16.0f / 9.0f * g, f[19], f[23],
                        g_cur_fs_hash == 0xe91b1fb6e1eb920bull ? " MAP TERRAIN" : "");
            }
            if (size >= 0x230 && f[15] == 0 && g_cur_fs_hash == 0x3911f651724ed296ull && fabsf(f[19]) < 1.0f &&
                fabsf(fabsf(f[23]) - 304.0f) < 1.0f) {
                extern void widescreen_scope_seen(void);  // (the scope's frame bars: the view keeps 16:9 with bars)
                widescreen_scope_seen();
            }
            if (size >= 0x230 && f[15] == 0 && f[0] > 0 && fabsf(a - 16.0f / 9.0f * g) < 0.01f && g_wide_backdrop &&
                fabsf(f[19]) < 1.0f && (g_cur_fs_hash == 0xd4fa32dabc35066cull || g_cur_fs_hash == 0xc94630386244616eull)) {
                // (the blurred world: nn::ui2d's textured pane shader, centred; and the pause menu's layer over it that
                // holds the 3D Link and the menu's darkening, c9463038 - left in the middle 16:9 part, it darkened only
                // that part: an edge each side, 2026-10-28)
                VkSpan c = vk_transient_copy(f, size, 256);  // (the pane's x row, about the layout's middle)
                for (int i = 16; i < 20; i++) ((float *)c.ptr)[i] *= g;
                return ubo_span(c, size);
            } else if (size >= 0x230 && f[15] == 0 && f[0] > 0 && fabsf(a - 16.0f / 9.0f * g) < 0.01f &&
                       full_width_pane(f)) {
                panefix_log("full-width", f);
                extern void widescreen_band_seen(void);  // (a screen of its own: the HUD stays put, widescreen_hud_shift)
                widescreen_band_seen();
                // A pane as wide as the layout, about its middle (the Game Over screen's black, a menu's dimming, a
                // loading screen's band) covers the widened screen, not only its middle 16:9 part (the world showed at
                // the sides, 2026-10-28), at any scale (the Game Over fade animates it)
                VkSpan c = vk_transient_copy(f, size, 256);
                if (g_cur_fs_hash == 0xe91b1fb6e1eb920bull) widescreen_map_seen();  // (the map's terrain)
                // (Center world map at 16:9 on a wide screen: the map stays in the middle 16:9 part, shown with bars by the
                // present's crop - nothing of it stretched across the screen)
                if (!widescreen_map_centred(g)) for (int i = 16; i < 20; i++) ((float *)c.ptr)[i] *= g;
                return ubo_span(c, size);
            } else if (widescreen_map_open(g) && !widescreen_map_centred(g) && size >= 0x230 && f[15] == 0 && f[0] > 0 &&
                       (fabsf(a - 16.0f / 9.0f * g) < 0.01f || fabsf(a - 16.0f / 9.0f) < 0.01f)) {
                // The map (map_open): its terrain is stretched g times across the wide screen (full-width above), so
                // everything placed on it - markers, names, the frame's pieces - goes g times farther from the middle,
                // keeping its own shape. In the middle 16:9 part they drifted off their places as the map moved
                // sideways, and the frame stopped short of the screen's sides (2026-11-02). (A layout through its own
                // 16:9 camera: narrowed to the widened camera's first, as below.)
                VkSpan c = vk_transient_copy(f, size, 256);
                float *m = (float *)c.ptr;
                if (fabsf(a - 16.0f / 9.0f) < 0.01f) for (int i = 0; i < 4; i++) m[i] /= g;
                // (A piece of a layout-wide window, or of the map's dark frame - four panes about the middle, their
                // rectangles reaching +-750, past the layout's sides: stretched whole, or they stopped 50 units short
                // of the screen's edges. A pane past the layout's side - the frame's side pillars, at +-699: moved by
                // the margin it gained, as far over the screen's edge as it was over the 16:9 part's.)
                bool past = fabsf(f[19]) < 1.0f && (f[134] < -640.5f || f[134] + f[132] > 640.5f);
                if (full_width_window(f) || past) for (int i = 16; i < 20; i++) m[i] *= g;
                else m[19] = fabsf(f[19]) <= 640.0f ? f[19] * g : f[19] + copysignf(640.0f * (g - 1), f[19]);
                return ubo_span(c, size);
            } else if (widescreen_map_open(g) && !widescreen_map_centred(g) && f[15] > 1.0f && f[0] > 0) {  // (the map's texts: their origin, the same)
                VkSpan c = vk_transient_copy(f, size, 256);
                float *m = (float *)c.ptr;
                if (fabsf(a - 16.0f / 9.0f) < 0.01f) for (int i = 0; i < 3; i++) m[i] /= g;  // (narrowed, its
                else m[3] *= g;                                                              // origin kept)
                return ubo_span(c, size);
            } else if (size >= 0x230 && f[15] == 0 && f[0] > 0 && g > 1.001f && fabsf(a - 16.0f / 9.0f) < 0.01f) {
                // A layout drawn through a camera of its own left at 16:9 - the inventory's cursor, the loading
                // screens - would stretch across the wide image (the cursor g times farther from the middle than the
                // rest): its projection's x row as the widened camera's, so it lands in the middle 16:9 part like the
                // others. A pane that is the whole layout (the loading screens' black) still covers the screen. The
                // loading screens were drawn stretched and squeezed back into 16:9 with bars by the present - the
                // image shrank to load and stretched back to the world (2026-10-28).
                panefix_log(full_width_pane(f) ? "16:9-cam full-width" : "16:9-cam", f);
                VkSpan c = vk_transient_copy(f, size, 256);
                float *m = (float *)c.ptr;
                for (int i = 0; i < 4; i++) m[i] /= g;
                if (full_width_pane(f)) {
                    for (int i = 16; i < 20; i++) m[i] *= g;
                    extern void widescreen_band_seen(void);
                    widescreen_band_seen();
                }
                return ubo_span(c, size);
            } else if (size >= 0x230 && f[15] == 0 && f[0] > 0 && fabsf(a - 16.0f / 9.0f * g) < 0.01f) {
                float d = widescreen_hud_shift(f[19], f[23]);
                if (d != 0) {
                    panefix_log("hud-shift", f);
                    VkSpan c = vk_transient_copy(f, size, 256);
                    ((float *)c.ptr)[19] += d;
                    return ubo_span(c, size);
                }
            } else if (f[15] > 1.0f && g > 1.001f && f[0] > 0 && fabsf(a - 16.0f / 9.0f) < 0.01f) {
                // Text through a layout camera left at 16:9 (a loading screen's tip): its x row narrowed like the
                // panes' projection above, or it sat apart from its box (2026-10-28). Its projection is y-flipped
                // (f[5] < 0), so the aspect is taken as fabsf(f[5] / f[0]): signed, 16:9 (-1.7778) never matched and a
                // loading screen's tip stayed stretched across the wide image, running off it (2026-11-08)
                VkSpan c = vk_transient_copy(f, size, 256);
                for (int i = 0; i < 4; i++) ((float *)c.ptr)[i] /= g;
                return ubo_span(c, size);
            } else if (f[15] > 1.0f) {
                extern float widescreen_hud_shift_text(float x, float y);
                float d = widescreen_hud_shift_text(f[3] / f[15] * g * 640.0f, f[7] / f[15] * 360.0f);  // (layout x, y of the origin)
                if (d != 0) {
                    VkSpan c = vk_transient_copy(f, size, 256);
                    float *m = (float *)c.ptr, k = d / (640.0f * g);  // (that many NDC units)
                    for (int i = 0; i < 4; i++) m[i] += k * m[12 + i];
                    return ubo_span(c, size);
                }
            }
        }
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (si->cbwin_mask >> k & 1u) {
        VkDescriptorBufferInfo d;
        if (cbwin_bind(stage, k, r.addr, size, &d)) { if (cpu_probe_on()) cp.cbuf_cbwin_ok++; return d; }
        if (cpu_probe_on()) cp.cbuf_cbwin_fail++;
    }
    static int log_cbwin = -1;
    if (log_cbwin < 0) log_cbwin = getenv("LARECOMP_LOG_CBWIN") != NULL;
    if (log_cbwin && (si->cbuf_dynamic >> k & 1u)) {  // (the dynamic ones left copied: why)
        static int n;
        if (n < 40 && !(renderer_present_count() % 97)) {
            n++;
            LOG("[cbwin] stage %d cb%d %llx+%llx mask %x placed %d row %llx\n", stage, k, (unsigned long long)r.addr,
                (unsigned long long)size, si->cbwin_mask, gmem_placed_(), (unsigned long long)cbwin_row_(r.addr, size));
        }
    }
#endif
    int dk = (si->cbuf_dynamic >> k) & 1;
    stat_cb_n[dk]++, stat_cb_bytes[dk] += size;
    if (dk && ct_on()) LOG("[ct] dyncbuf stage %d k %d addr %llx size %llx (bound %llx) fs %016llx\n", stage, k, (unsigned long long)r.addr,
                           (unsigned long long)size, (unsigned long long)r.size, (unsigned long long)g_cur_fs_hash);
    if (cpu_probe_on()) { cp.cbuf_guest_copy++; cp.cbuf_guest_bytes += size; }
    VkDescriptorBufferInfo cd = ubo_span(guest_copy(r.addr, size), size);
    if (cbuf_memo_e) cbuf_memo_e->d = cd;
    return cd;
}

static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    if (!cpu_probe_on()) return cbuf_info_full(stage, si, k, gx, gy, gz);
    int kk = k == 0 ? 0 : k == 1 ? 1 : 2;
    uint64_t t0 = plat_now_ns();
    VkDescriptorBufferInfo d = cbuf_info_full(stage, si, k, gx, gy, gz);
    cp.cbuf_calls[kk]++;
    cp.cbuf_ns[kk] += plat_now_ns() - t0;
    cp.cbuf_bytes[kk] += d.range;
    return d;
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;
#if defined(__ANDROID__) || defined(__OHOS__)
static _Atomic bool gmem_placed;  // (gmem_buf is the guest heap itself, usable as a uniform buffer: vk_heap_place)

static bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_UBO_DIRECT") && atoi(getenv("LARECOMP_UBO_DIRECT"));
    extern int vk_ab(const char *what);
    if (!(on || AB("ubo") == 1) || !atomic_load_explicit(&gmem_placed, memory_order_relaxed) ||
        addr < HEAP_BASE || addr + size > HEAP_BASE + gmem_size)
        return false;
    uint64_t off = addr - HEAP_BASE;
    if ((off & (g_vk.props.limits.minUniformBufferOffsetAlignment - 1)) || size > g_vk.props.limits.maxUniformBufferRange)
        return false;
    for (uint64_t blk = addr >> 8; blk <= (addr + size - 1) >> 8; blk++)
        if (ubo_inline_has(blk)) return false;
    *out = (VkDescriptorBufferInfo){gmem_buf, off, size};
    return true;
}

static CbwinBaseCache g_cbwin_cache;
static void cbwin_cache_drop(void) { cbwin_base_reset(&g_cbwin_cache); }
static _Atomic int cbwin_env = -2;
static _Atomic int cbwin_snap_env = -1;
static _Atomic int cbwin_on_cache = -1;  // cached cbwin_wanted(): reset on ubo_inline_reset / gmem_placed / gcopy_mode changes

// Constant buffers patched per draw (shader.h maxwell_cb_window). BOTW binds a 64 KB constant buffer, always at the
// same address and read with register indices, and rewrites 16 bytes of its first 656 (UpdateUniformBuffer, one row
// or another of them) before nearly every draw. Each draw receives a submission-scoped transient snapshot (or shares
// the submission's snapshot when UpdateUniformBuffer only writes inside the patched row window) plus the 16..1040-byte
// patch buffer for its rows, keeping sync_lag and CPU writes race-free on both placed-heap and copy-mode GPUs (Mali).
// LARECOMP_CB_WINDOW=1 / 0: force on / off; default on for copy-mode GPUs (ARM Mali and Huawei Maleoon, whose Vulkan
// driver has no host-visible heap import and copies constant buffers through CPU memory); LARECOMP_AB=<frames>:cbwin alternates it.
static bool cbwin_wanted(void) {
    int cached = atomic_load_explicit(&cbwin_on_cache, memory_order_relaxed);
    if (cached >= 0) return cached != 0;
    int cur = atomic_load_explicit(&cbwin_env, memory_order_relaxed);
    if (cur == -2) {
        const char *e = getenv("LARECOMP_CB_WINDOW");
        cur = e ? (atoi(e) != 0) : -1;
        atomic_store_explicit(&cbwin_env, cur, memory_order_relaxed);
    }
    bool gp = atomic_load_explicit(&gmem_placed, memory_order_relaxed);
    bool gc = atomic_load_explicit(&gcopy_mode, memory_order_relaxed);
    bool on = cur >= 0 ? (cur && (gp || gc)) : (!gp && gc && (vk_driver_is_mali() || vk_driver_is_maleoon()));
    atomic_store_explicit(&cbwin_on_cache, on ? 1 : 0, memory_order_relaxed);
    if (on) atomic_store_explicit(&cbwin_retire_armed, true, memory_order_release);
    return on;
}
// (the update marks are guest addresses: a reboot's game puts other things there)
RT_ON_RESET(ubo_inline_reset) {
    memset((void *)ubo_inline, 0, sizeof ubo_inline);
    memset((void *)ubo_inline_span, 0, sizeof ubo_inline_span);
    atomic_store_explicit(&ubo_marks.used, 0, memory_order_relaxed);
    atomic_store_explicit(&ubo_marks.full, 0, memory_order_relaxed);
    atomic_fetch_add(&ubo_marks.gen, 1);
    atomic_store_explicit(&cbwin_env, -2, memory_order_relaxed);
    atomic_store_explicit(&cbwin_on_cache, -1, memory_order_relaxed);
    atomic_store_explicit(&cbwin_snap_env, -1, memory_order_relaxed);
    cbwin_base_reset(&g_cbwin_cache);
}

// The rows updates write inside [addr, addr + size): the first one's guest address | (the row count (1..64) - 1) << 48,
// 0 without any (or more than 64 rows apart)
static uint64_t cbwin_rows(uint64_t addr, uint64_t size) {
    static struct { uint64_t addr, size, rows; uint32_t gen; } memo[64];
    uint32_t gen = atomic_load_explicit(&ubo_marks.gen, memory_order_acquire);
    uint32_t h = (uint32_t)((addr ^ size * 31) * 0x9E3779B97F4A7C15ull >> 58);
    if (memo[h].addr == addr && memo[h].size == size && memo[h].gen == gen) return memo[h].rows;
    uint64_t lo = ~0ull, hi = 0;
    bool ok = true;
    for (uint64_t blk = addr >> 8; ok && blk <= (addr + size - 1) >> 8; blk++) {
        int i = ubo_inline_slot(blk);
        if (i == -1) continue;
        uint32_t s = i >= 0 ? atomic_load_explicit(&ubo_inline_span[i], memory_order_acquire) : 0;
        if (!s) ok = false;
        uint64_t l = (blk << 8) + (s & 0xFFFF), e = (blk << 8) + (s >> 16);
        if (l < lo) lo = l;
        if (e > hi) hi = e;
    }
    lo &= ~15ull, hi = (hi + 15) & ~15ull;
    uint64_t rows = ok && hi > lo && hi - lo <= 1024 && lo >= addr && hi <= addr + size ? lo | ((hi - lo) / 16 - 1) << 48 : 0;
    static int nlog;
    if (getenv("LARECOMP_LOG_CBWIN") && nlog < 30 && hi)
        nlog++, LOG("[cbwin] %llx+%llx: updated %llx..%llx%s\n", (unsigned long long)addr, (unsigned long long)size,
                    (unsigned long long)lo, (unsigned long long)hi, rows ? "" : " - copied");
    memo[h].addr = addr, memo[h].size = size, memo[h].rows = rows, memo[h].gen = gen;
    return rows;
}

static VkSpan cbwin_base_copy(uint64_t addr, uint64_t size, uint64_t win_lo, uint64_t win_hi) {
    bool can_cache = false;
    uint64_t gen = cbwin_read_begin(&can_cache);
    uint64_t seq = cbwin_seq_key(gen);
    VkSpan s;
    if (can_cache && cbwin_base_lookup(&g_cbwin_cache, seq, addr, size, win_lo, win_hi, &s)) return s;
    s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    stat_cb_copied += size;
    if (cbwin_read_end_ok(gen, can_cache))
        cbwin_base_insert(&g_cbwin_cache, seq, addr, size, win_lo, win_hi, s);
    return s;
}

static bool cbwin_bind(int stage, int k, uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    if (cpu_probe_on()) cp.cbwin_bind_calls++;
    if ((stage != 0 && stage != 1) || !cbwin_wanted() || cbw_patch[stage].m[0] || AB("cbwin") == 1) {
        if (cpu_probe_on()) {
            cp.cbwin_bind_fail++;
            if (stage != 0 && stage != 1) cp.cbwin_fail_reason[0]++;
            else if (!cbwin_wanted()) cp.cbwin_fail_reason[1]++;
            else if (cbw_patch[stage].m[0]) cp.cbwin_fail_reason[2]++;
            else cp.cbwin_fail_reason[3]++;
        }
        return false;
    }
    if (!size || (addr & 15) || size > g_vk.props.limits.maxUniformBufferRange) {
        if (cpu_probe_on()) { cp.cbwin_bind_fail++; cp.cbwin_fail_reason[4]++; }
        return false;
    }
    uint64_t off = 0;
    bool placed_ok = false;
    if (atomic_load_explicit(&gmem_placed, memory_order_relaxed) &&
        addr >= HEAP_BASE && addr <= HEAP_BASE + gmem_size && size <= HEAP_BASE + gmem_size - addr) {
        off = addr - HEAP_BASE;
        uint64_t align_mask = g_vk.props.limits.minUniformBufferOffsetAlignment
                                  ? g_vk.props.limits.minUniformBufferOffsetAlignment - 1
                                  : 0;
        placed_ok = !(off & align_mask) && off <= 0xFFFFFFFFull;
    }
    if (!placed_ok && !atomic_load_explicit(&gcopy_mode, memory_order_relaxed)) {
        if (cpu_probe_on()) { cp.cbwin_bind_fail++; cp.cbwin_fail_reason[5]++; }
        return false;
    }
    // The rest of the buffer from one copy per submission (LARECOMP_CBWIN_SNAPSHOT=0: read in place when placed).
    int snap = atomic_load_explicit(&cbwin_snap_env, memory_order_relaxed);
    if (snap < 0) {
        const char *se = getenv("LARECOMP_CBWIN_SNAPSHOT");
        snap = !se || atoi(se) != 0;
        atomic_store_explicit(&cbwin_snap_env, snap, memory_order_relaxed);
    }
    bool use_snap = snap && AB("cbsnap") != 1;
    if (!use_snap && !placed_ok) {
        if (cpu_probe_on()) { cp.cbwin_bind_fail++; cp.cbwin_fail_reason[6]++; }
        return false;
    }
    uint64_t rows = cbwin_rows(addr, size), first = rows & ((1ull << 48) - 1), n = (rows >> 48) + 1;
    if (!rows) {
        if (cpu_probe_on()) { cp.cbwin_bind_fail++; cp.cbwin_fail_reason[7]++; }
        return false;
    }
    if (cbw_patch_stable_on()) {
        // (B2) Content-addressed patch version: the same CBP bytes keep the same version across draws and
        // cbw_patch_reset(), so cbp_span_cache and the descriptor hash stay stable; a different patch gets a new hash.
        CbpatchBuf np = {0};
        memcpy(np.rows, (const void *)(uintptr_t)first, n * 16);
        np.m[0] = (uint32_t)k + 1;
        np.m[1] = (uint32_t)((first - addr) >> 4);
        np.m[2] = (uint32_t)n;
        uint32_t act = 16u + (uint32_t)n * 16u;
        memcpy(&cbw_patch[stage], &np, act <= sizeof cbw_patch[stage] ? act : sizeof cbw_patch[stage]);
        uint64_t h = 1469598103934665603ull;
        const uint8_t *pb = (const uint8_t *)&cbw_patch[stage];
        for (uint32_t i = 0; i < act; i++) h = (h ^ pb[i]) * 1099511628211ull;
        if (!h) h = 1;
        static uint64_t last_h[2];
        bool same_patch = last_h[stage] == h;
        last_h[stage] = h;
        cbw_patch_ver[stage] = h;
        if (cpu_probe_on()) { if (same_patch) cp.cbwin_patch_same++; else cp.cbwin_patch_changed++; }
    } else {
        memcpy(cbw_patch[stage].rows, (const void *)(uintptr_t)first, n * 16);
        cbw_patch[stage].m[0] = (uint32_t)k + 1;
        cbw_patch[stage].m[1] = (uint32_t)((first - addr) >> 4);
        cbw_patch[stage].m[2] = (uint32_t)n;
        cbw_patch_ver[stage]++;
        if (cpu_probe_on()) cp.cbwin_patch_changed++;
    }
    if (cpu_probe_on()) cp.cbwin_bind_ok++;
    stat_cbwin++;
    if (use_snap) {
        *out = ubo_span(cbwin_base_copy(addr, size, first, first + n * 16), size);
        return true;
    }
    *out = (VkDescriptorBufferInfo){gmem_buf, off, size};
    return true;
}
static bool gmem_placed_(void) { return gmem_placed; }
static uint64_t cbwin_row_(uint64_t addr, uint64_t size) { return cbwin_rows(addr, size); }
#else
static void cbwin_cache_drop(void) {}
#endif

static bool gmem_import(uint64_t size) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)HEAP_BASE};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_wait_seq(submit_seq);
        ds_obj_epoch++;
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    LOG("[vk] guest heap imported for shader global memory: %llu MB\n", (unsigned long long)(size >> 20));
    return true;
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

#if defined(__ANDROID__) || defined(__OHOS__)
// Turnip (VK_EXT_map_memory_placed): the guest heap *is* GPU memory. When the game sets its heap size (kernel.c
// SetHeapSize, before it writes there), host-visible device memory is mapped over the heap's range at HEAP_BASE itself
// (replacing the window's anonymous pages) and becomes the global memory buffer: shaders read and write the guest's
// own bytes, as with the desktop's import - no CPU copies (gcopy_prepare), and what a compute pass writes the next
// draw reads (the game's lighting: lights listed by compute, read by the fragment shaders). Freed on reset (vkFreeMemory
// unmaps it; runtime/main.c then remaps the whole window). LARECOMP_VK_NO_PLACED=1: off (CPU copies).
bool vk_heap_file_possible(void) { return g_vk.mem_fd; }  // (the start screen's Driver compatibility)

// The heap through an exported file asked for (the setting, or LARECOMP_VK_MEMFD) and possible here (vk_heap_place)
// Not with RADV unless forced: on the Xclipse 530 / 540 its exported memory, mapped at the heap's address, took a SIGBUS
// at the game's first access (its first malloc, atomics on that memory: #234, #383, #387); the setting is ignored there
// and said so, and CPU copies run (as they did with RADV and the setting off, #393).
bool vk_heap_file_asked(void) {
    const char *e = getenv("LARECOMP_VK_MEMFD");
    extern bool vk_driver_is_radv(void);
    if (!e && g_settings.heap_file && g_vk.mem_fd && vk_driver_is_radv()) {
        static int told;
        if (!told++) LOG("[vk] game memory through a shared file: on in the settings, but not with RADV (the game crashed at "
                         "its first access to it) - shader global memory through CPU copies\n");
        return false;
    }
    return g_vk.mem_fd && (e ? atoi(e) != 0 : g_settings.heap_file);
}

bool vk_heap_place(uint64_t size) {
#if defined(__ANDROID__) || defined(__OHOS__)
    extern void vk_async_drain(void);
    vk_async_drain();  // (the render thread idle: vulkan/async.c)
#endif
    if (!size) return false;
    vk_wait_ready();
    if (gmem_buf) return true;
    // Not placed: the heap stays CPU memory copied for the GPU, and the vertex cache and the texture checks need the
    // OS's write tracking - vk_exec_init turns it on only without placed memory at all, so a Turnip that has it but
    // isn't an Adreno 8xx (Automatic) had neither: every vertex and index buffer copied each frame, ~150 MB, 7-9 fps
    // on an Adreno 730 (issue #31). A page not tracked yet counts as written, so turning it on late is safe.
#define NOT_PLACED() (gcopy_mode ? plat_write_tracking_enable(HEAP_BASE, HEAP_BASE + HEAP_MAX) : (void)0, false)
    // Without placed maps, the same through an exported file (VK_KHR_external_memory_fd, a dma-buf) mapped at the heap's
    // address by mmap (after legendszaonandroid's VULKAN_BACKEND.md, MIT; memfd_probe.c tests it): Mali and Xclipse
    // have neither the placed map nor the import, and their CPU copies with write tracking were slow and ran the
    // process out of memory mappings (#196). Off unless the start screen's Driver compatibility turns it on
    // (g_settings.heap_file) - untried on a Mali yet (the import there lost the menus' text and ran out of memory, #44
    // #118); on the POCO's Turnip, forced in place of the placed map, the world played as with it (2026-11-03).
    // LARECOMP_VK_MEMFD=1 / 0: on / off whatever the setting.
    extern bool vk_heap_file_asked(void);
    bool memfd = vk_heap_file_asked();
    if (g_settings.heap_file && !g_vk.mem_fd)  // (the setting on where it can't be: said, not silent - #249)
        LOG("[vk] game memory through a shared file: on in the settings, but this driver can't export its memory (no "
            "VK_KHR_external_memory_fd) - shader global memory through CPU copies\n");
    if ((!g_vk.map_placed && !memfd) || getenv("LARECOMP_VK_NO_PLACED")) return NOT_PLACED();
    extern bool vk_turnip_heap_on(int setting);
    if (memfd ? g_settings.gpu_heap == 0 : !vk_turnip_heap_on(g_settings.gpu_heap)) {
        // (the start screen's Driver compatibility: Automatic is on wherever Turnip places it - vulkan/device.c)
        extern bool vk_adreno_8xx(const char *name), vk_driver_is_turnip(void);
        LOG("[vk] guest heap as GPU memory: off (%s) - shader global memory through CPU copies\n",
            g_settings.gpu_heap >= 0 ? "settings" : !vk_driver_is_turnip() ? "automatic: not Turnip"
            : vk_adreno_8xx(g_vk.props.deviceName) ? "automatic" : "automatic: an Adreno 6xx with 8 GB of RAM or less, #520");
        return NOT_PLACED();
    }
    {   // The placed heap is committed at once (~3.1 GB for BOTW), where CPU copies commit only the pages the game
        // touches: on a 6 GB phone with it turned on by hand, Android killed the app as the world loaded (issue #83,
        // Adreno 640, 3.6 GB in use). Below ~7 GB of RAM (6 GB phones report ~5.5, 8 GB ones ~7.4): CPU copies whatever
        // the setting says. LARECOMP_HEAP_ANY_RAM=1: placed anyway.
        long total_kb = 0;
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) {
            if (fscanf(f, "MemTotal: %ld kB", &total_kb) != 1) total_kb = 0;
            fclose(f);
        }
        if (total_kb && total_kb < 7L * 1024 * 1024 && !getenv("LARECOMP_HEAP_ANY_RAM")) {
            LOG("[vk] guest heap as GPU memory: off (%ld MB of RAM: it would take %llu MB at once) - shader global memory "
                "through CPU copies\n", total_kb >> 10, (unsigned long long)(size >> 20));
            return NOT_PLACED();
        }
    }
    uint64_t align = g_vk.placed_align > 65536 ? g_vk.placed_align : 65536;
    size = (size + align - 1) & ~(align - 1);
    if ((HEAP_BASE & (align - 1)) || size > HEAP_MAX) {
        LOG("[vk] heap placement: %llx / %llu MB doesn't fit (alignment %llu)\n", (unsigned long long)HEAP_BASE,
            (unsigned long long)(size >> 20), (unsigned long long)align);
        return NOT_PLACED();
    }
    VkExternalMemoryBufferCreateInfo ebi = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = memfd ? &ebi : NULL, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};  // (ubo_direct)
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    // The exported file's kind: opaque first, a dma-buf where the opaque one takes no host-visible coherent memory (the
    // Xclipse 530's driver, #234) - or first with LARECOMP_VK_MEMFD_DMABUF=1 (a test)
    VkExternalMemoryHandleTypeFlagBits ht = memfd && g_vk.mem_dmabuf && getenv("LARECOMP_VK_MEMFD_DMABUF")
                                                ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkBuffer buf;
    VkMemoryRequirements mr;
    int type;
    const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (;;) {
        ebi.handleTypes = ht;
        VkResult cr = vkCreateBuffer(g_vk.dev, &bi, NULL, &buf);
        if (cr != VK_SUCCESS) {
            // Said, not silent: on the Mali-G720 / G78 / G68 the setting was on and the heap went back to CPU copies
            // with no line (#264 #277 #256 #268) - the buffer refused, the only quiet way out. The driver's limits
            // with it; an opaque file refused tries a dma-buf.
            VkPhysicalDeviceMaintenance4Properties m4 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
            VkPhysicalDeviceMaintenance3Properties m3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES, .pNext = &m4};
            VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &m3};
            vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
            LOG("[vk] heap placement: the %llu MB buffer refused (%d%s; the driver's largest buffer %llu MB, allocation "
                "%llu MB)\n", (unsigned long long)(size >> 20), cr,
                !memfd ? "" : ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? ", a dma-buf" : ", an exported file",
                (unsigned long long)(m4.maxBufferSize >> 20), (unsigned long long)(m3.maxMemoryAllocationSize >> 20));
            if (memfd && g_vk.mem_dmabuf && ht != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
                ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                continue;
            }
            return NOT_PLACED();
        }
        vkGetBufferMemoryRequirements(g_vk.dev, buf, &mr);
        type = -1;  // host-visible and coherent (the CPU writes, the GPU reads and writes); cached when there is one
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if (!(mr.memoryTypeBits & (1u << i)) || (f & need) != need) continue;
            if (type < 0 || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) type = (int)i;
            if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) break;
        }
        if (type >= 0 || !memfd || !g_vk.mem_dmabuf || ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) break;
        LOG("[vk] game memory through a shared file: the opaque file takes memory types 0x%x, none the CPU can use - "
            "trying a dma-buf\n", mr.memoryTypeBits);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    }
    {   // LARECOMP_VK_MEMFD_TYPE=<n> (a test): the exported file's memory type - which one a driver gives a map the CPU
        // runs fast in and the GPU sees, memfd_probe.c tells
        const char *e = getenv("LARECOMP_VK_MEMFD_TYPE");
        if (memfd && e && atoi(e) >= 0 && (uint32_t)atoi(e) < mp.memoryTypeCount && (mr.memoryTypeBits & (1u << atoi(e)))) type = atoi(e);
    }
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkExportMemoryAllocateInfo exi = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = ht};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = memfd ? &exi : NULL,
                               .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)type};
    VkResult r = type < 0 ? VK_ERROR_FEATURE_NOT_PRESENT : vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r == VK_SUCCESS) r = vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    void *p = NULL;
    if (r == VK_SUCCESS && memfd) {  // (the file mapped over the heap's anonymous pages; the map keeps it open)
        int fd = -1;
        VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem, .handleType = ht};
        r = vkGetMemoryFdKHR(g_vk.dev, &gi, &fd);
        if (r == VK_SUCCESS) {
            p = mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
            if (p == MAP_FAILED) p = NULL, r = VK_ERROR_MEMORY_MAP_FAILED;
            close(fd);
        }
    } else if (r == VK_SUCCESS) {
        VkMemoryMapPlacedInfoEXT pl = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)(uintptr_t)HEAP_BASE};
        VkMemoryMapInfoKHR mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &pl, .flags = VK_MEMORY_MAP_PLACED_BIT_EXT,
                                 .memory = mem, .offset = 0, .size = VK_WHOLE_SIZE};
        r = vkMapMemory2KHR(g_vk.dev, &mi, &p);
    }
    if (r != VK_SUCCESS || p != (void *)(uintptr_t)HEAP_BASE) {
        // (memory types the buffer takes: with an exported file on an Xclipse 530 none of them was host-visible and
        // coherent, -8, #234)
        LOG("[vk] heap placement failed (%d, mapped at %p, type %d, the buffer's memory types 0x%x%s): shader global memory "
            "through CPU copies\n", r, p, type, mr.memoryTypeBits, memfd ? ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? ", a dma-buf" : ", an exported file" : "");
        if (mem) vkFreeMemory(g_vk.dev, mem, NULL);  // (freeing a placed map unmaps it: the window gets its pages back)
        if (p == (void *)(uintptr_t)HEAP_BASE) plat_reset_guest(HEAP_BASE, HEAP_BASE + size);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return NOT_PLACED();
    }
    ds_obj_epoch++;
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_placed = true;
    gcopy_mode = false;
    atomic_store_explicit(&cbwin_on_cache, -1, memory_order_relaxed);
    gwin_mode = size > g_vk.props.limits.maxStorageBufferRange && !getenv("LARECOMP_VK_NO_GWIN");
    LOG("[vk] guest heap %llu MB is GPU memory (%s at %llx, memory type %d, flags 0x%x, storage range %llu MB)%s\n",
        (unsigned long long)(size >> 20), !memfd ? "placed" : ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? "a dma-buf mapped" : "an exported file mapped", (unsigned long long)HEAP_BASE, type,
        (unsigned)mp.memoryTypes[type].propertyFlags,
        (unsigned long long)(g_vk.props.limits.maxStorageBufferRange >> 20), gwin_mode ? "; draws reach global memory through windows" : "");
    return true;
}
#undef NOT_PLACED
#endif

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import;
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (!off && want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (gmem_buf) {  // (a storage buffer's range is limited: 2 GB on Adreno; the heap may be larger)
        uint64_t range = gmem_size < g_vk.props.limits.maxStorageBufferRange ? gmem_size : g_vk.props.limits.maxStorageBufferRange & ~3ull;
        return (VkDescriptorBufferInfo){gmem_buf, 0, range};
    }
#endif
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
// (a region of zero bytes: not allowed, and one reached vkCmdCopyBuffer about once in six validation runs on Mali-G925,
// from where isn't known: dropped and named here)
#define copy_buffer(cb, src, dst, n, regions) copy_buffer_(cb, src, dst, n, regions, __LINE__)
static void copy_buffer_(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy *regions, int line) {
    for (uint32_t i = 0; i < n; i++)
        if (!regions[i].size) {
            VkBufferCopy kept[n];
            uint32_t k = vk_copies_nonempty(regions, n, kept);
            static int told;
            if (told++ < 8) LOG("[vk] %u of %u buffer copy regions empty (exec.c:%d)\n", n - k, n, line);
            if (k) vkCmdCopyBuffer(cb, src, dst, k, kept);
            return;
        }
    vkCmdCopyBuffer(cb, src, dst, n, regions);
}

static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;

#if defined(__ANDROID__) || defined(__OHOS__)
static VkDescriptorBufferInfo gfast_win;  // (gfast_prepare, heap placed: a window of the heap instead of a copy)
#endif

static VkDescriptorBufferInfo gfast_info(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    if ((gcopy_mode || gwin_mode) && gc_size) return (VkDescriptorBufferInfo){gc_span.buf, gc_span.off, gc_size};
    if (gfast_win.buffer) return gfast_win;
#endif
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
#if defined(__ANDROID__) || defined(__OHOS__)
    gfast_win = (VkDescriptorBufferInfo){0};
    if (!gcopy_mode) gc_size = 0;  // (a draw's gsnap_prepare copy: not this dispatch's)
#endif
    gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || !gmem_buf) return;
    struct { uint64_t lo, hi; } r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers, 256-aligned
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    // The heap placed in GPU memory (vk_heap_place) is already where the GPU works best (one memory, no bus): a
    // copy of the ranges and back, with full barriers around each dispatch, only cost time (~3 ms a frame of the
    // overworld's light lists). Only its descriptor's reach is limited (maxStorageBufferRange, 2 GB on Adreno, the
    // heap is larger): the table points into a window of the heap that starts at the first range instead.
    if (gmem_buf && !g_vk.host_import && m && m <= GMAP_MAX) {
        uint64_t al = g_vk.props.limits.minStorageBufferOffsetAlignment ? g_vk.props.limits.minStorageBufferOffsetAlignment : 256;
        uint64_t base = r[0].lo / al * al;
        uint64_t reach = g_vk.props.limits.maxStorageBufferRange & ~3ull;
        if (reach > gmem_size - base) reach = gmem_size - base;
        if (r[m - 1].hi - base <= reach) {
            for (int i = 0; i < m; i++) {
                gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
                gmap_tab[i * 4 + 1] = (uint32_t)(r[i].hi - r[i].lo);
                gmap_tab[i * 4 + 2] = (uint32_t)((r[i].lo - base) >> 2);
            }
            gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
            gfast_win = (VkDescriptorBufferInfo){gmem_buf, base, reach};
            return;  // (gfast_n 0: nothing to copy back)
        }
    }
#endif
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    if (dchain_after) { vk_full_barrier(cb); dchain_after = false; }
    copy_buffer(cb, gmem_buf, gfast_buf, (uint32_t)m, cp);
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// Dispatches one after another with no barrier of the game's between them: NVN orders them only on
// nvnCommandBufferBarrier, so the game keeps them independent - and each full barrier around a small dispatch drains
// the GPU (from TOTKRecompAndroid: ~60 dispatches a frame there, most 1x1x1, GPU -1.3 ms). Between such dispatches no
// barrier then; the one owed after a storing dispatch comes before the next thing that isn't a dispatch, a bind or
// state. LARECOMP_VK_DISPATCH_CHAIN=0: a barrier before every dispatch, as before; LARECOMP_AB=<n>:dbar alternates.
static int dchain_env = -1;
static bool dchain_ok(void) {
    int ab = AB("dbar");
    if (ab >= 0) return ab == 1;
    if (dchain_env < 0) dchain_env = !getenv("LARECOMP_VK_DISPATCH_CHAIN") || atoi(getenv("LARECOMP_VK_DISPATCH_CHAIN")) != 0;
    return dchain_env;
}
static bool dchain_keeps(uint32_t op) {  // (records no GPU work: binds, state, the CPU's uniform updates, list jumps)
    return (op >= CMD_BIND_PROGRAM && op <= CMD_SET_RENDER_ENABLE) || op == CMD_END || op == CMD_JUMP || op == CMD_CALL ||
           op == CMD_UPDATE_UNIFORM_BUFFER || op == CMD_SET_COPY_STRIDES || op == CMD_SET_DEPTH_CLAMP ||
           op == CMD_BIND_TEXTURES_DEFERRED;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
#if defined(__ANDROID__) || defined(__OHOS__)
    if (gfast_win.buffer) {  // (stored into the heap itself: visible to what follows)
        if (dchain_ok()) dchain_after = true;
        else vk_full_barrier(cb);
        return;
    }
#endif
    if (!gfast_n) return;
    VkBufferCopy back[GMAP_MAX];
    for (int i = 0; i < gfast_n; i++) back[i] = (VkBufferCopy){gfast_cp[i].dstOffset, gfast_cp[i].srcOffset, gfast_cp[i].size};
    vk_full_barrier(cb);
    copy_buffer(cb, gfast_buf, gmem_buf, (uint32_t)gfast_n, back);
    vk_full_barrier(cb);
    dchain_after = false;
    gfast_n = 0;
}

#if defined(__ANDROID__) || defined(__OHOS__)
// ---- global memory without the heap import (Android: neither the Qualcomm driver nor Turnip has
// VK_EXT_external_memory_host). Every stage then reaches global memory through the GMap table (translate.c,
// maxwell_gmem_map_all): before a draw or dispatch whose shaders access it, the storage buffers bound to their stages
// are copied by the CPU into the transient ring (on Adreno the same memory as the CPU's) and the table points there.
// What a storing shader wrote goes back to guest memory once its submission is done (gcopy_retire: from vk_transient
// before the ring reuses a chunk, and after every wait). Without this, global loads read zero: the game's text is
// drawn by a vertex shader that reads its vertices that way (nothing of it showed).
// (shadow, bseq: the arena's; pre: outside it, the range as it was when copied for the GPU - gcopy_back_changed)
typedef struct { const uint8_t *src; uint64_t addr, len, seq; uint8_t *shadow; const uint64_t *bseq; uint8_t *pre; } GcBack;
static GcBack *gc_back;
static int gc_nback, gc_back_capacity;
static pthread_mutex_t gc_lock = PTHREAD_MUTEX_INITIALIZER;

// Called with gc_lock held. Every queued entry owns a store that must reach guest memory.
static void append_writeback(GcBack entry) {
    if (gc_nback == gc_back_capacity) {
        if (gc_back_capacity > INT_MAX / 2) FATAL("too many pending GPU writebacks\n");
        int capacity = gc_back_capacity ? gc_back_capacity * 2 : 1024;
        GcBack *larger = realloc(gc_back, (size_t)capacity * sizeof *gc_back);
        if (!larger) FATAL("cannot allocate %d pending GPU writebacks\n", capacity);
        gc_back = larger;
        gc_back_capacity = capacity;
    }
    gc_back[gc_nback++] = entry;
}

// Partial overlaps stay ordered. All exact repeats in the same submission share
// the final contents of the same resident slot, even with other entries in between.
static void append_resident_writeback(GcBack entry) {
    for (int i = gc_nback - 1; i >= 0 && gc_back[i].seq == entry.seq; i--) {
        if (gc_back[i].src == entry.src && gc_back[i].addr == entry.addr &&
            gc_back[i].len == entry.len && gc_back[i].shadow == entry.shadow)
            return;
    }
    append_writeback(entry);
}

// Opt-in (LARECOMP_VK_RESIDENT_LOOKUP_CACHE=1, off by default): cache resident slot lookups and skip unchanged 4 KB
// pages during gres_sync / gcopy_retire.
static bool resident_lookup_cache_on(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    static _Atomic int cached;
    int value = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!value) {
        const char *option = getenv("LARECOMP_VK_RESIDENT_LOOKUP_CACHE");
        value = option && atoi(option) ? 1 : -1;
        atomic_store_explicit(&cached, value, memory_order_relaxed);
    }
    return value > 0;
#else
    return false;
#endif
}

// One 256-byte block of the arena back into guest memory: only the 8-byte words the GPU changed (src against the
// shadow), each with a compare-and-swap that expects the shadow's value, so a word the game's threads wrote since -
// even while this runs - stays theirs. The check before (gcopy_retire: the CPU didn't write the block) and a plain
// memcpy after it left a window: a game thread writing the block in between lost that write. The ranges have a
// 4 KB margin before each bound buffer and gaps of up to 4 KB merged in (gcopy_ranges), where the game's heap keeps
// its block headers and free-list links: #401 (Mali-G1, copy mode, 0.4.9 with core turns on) hung walking a heap's
// free list that looped (main+0x4e824, a block of size x1 with alignment x2 from the list at heap+0x180), on core 2
// and in the effect system's frame start alike, after 5-20 minutes of fights with many effects. Turnip (the heap
// placed) never copies back, and never hung. LARECOMP_GA_BACK_WHOLE=1: the whole block, as before.
static void ga_back_block(uint8_t *g, const uint8_t *src, uint8_t *sh, uint64_t n) {
    static int whole = -1;
    if (whole < 0) whole = getenv("LARECOMP_GA_BACK_WHOLE") && atoi(getenv("LARECOMP_GA_BACK_WHOLE"));
    if (whole || ((uintptr_t)g & 7) || (n & 7)) {
        memcpy(g, src, n);
        return;
    }
    uint64_t *gw = (uint64_t *)g;
    const uint64_t *sw = (const uint64_t *)src, *hw = (const uint64_t *)sh;
    for (uint64_t w = 0; w < n / 8; w++) {
        uint64_t s = sw[w], expect = hw[w];
        if (s == expect) continue;  // (the GPU didn't change it: the game's, whatever it holds now)
        if (__atomic_compare_exchange_n(&gw[w], &expect, s, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
        // (the game wrote it since the check: kept. Before, this write was lost - logged, the evidence for #401)
        static int told;
        if (told < 20) {
            told++;
            LOG("[vk] arena copy-back: a word the game wrote meanwhile kept, at heap+%llx (GPU %016llx, game %016llx)\n",
                (unsigned long long)((uintptr_t)&gw[w] - HEAP_BASE), (unsigned long long)s, (unsigned long long)expect);
        }
    }
}

// Outside the arena (on a Mali whose driver offers the host import the arena is off: device.c), what a storing shader
// wrote went back as a whole-range memcpy of the copy it worked on, taken when the call was translated: every word the
// game's threads wrote since - in the 4 KB margin before each bound buffer and the gaps merged in (gcopy_ranges), where
// the game's heap keeps its block headers and free-list links - went back to its old value. #401 (Mali-G1, 0.4.10 and
// 0.4.11, Native and Recompiled alike) hung walking the heap's free list that looped, after a few minutes of fights;
// 0.4.10's fix was only in the arena, which never started on that phone. Now only the 8-byte words the GPU changed
// (src against pre, the range as it was copied) go back, each by compare-and-swap expecting pre's value: a word the game
// wrote meanwhile stays the game's (counted, the first ones logged). Unaligned ends byte by byte, the same rule.
// LARECOMP_GCOPY_WHOLE=1: the whole range, as before.
static void gcopy_back_changed(uint8_t *g, const uint8_t *src, const uint8_t *pre, uint64_t n) {
    static uint64_t kept, told;
    uint64_t k0 = kept, i = 0;
    for (; i < n && ((uintptr_t)(g + i) & 7); i++) {  // (the head, to 8-byte alignment)
        if (src[i] == pre[i]) continue;
        if (g[i] == pre[i]) g[i] = src[i]; else kept++;
    }
    for (; i + 8 <= n; i += 8) {
        uint64_t s, p;
        memcpy(&s, src + i, 8);
        memcpy(&p, pre + i, 8);
        if (s == p) continue;  // (the GPU didn't change it: the game's, whatever it holds now)
        uint64_t expect = p;
        if (__atomic_compare_exchange_n((uint64_t *)(g + i), &expect, s, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
        kept++;  // (the game wrote it since the copy: kept - the whole-range copy undid it)
        if (told < 20) {
            told++;
            LOG("[vk] copy-back: a word the game wrote meanwhile kept, at heap+%llx (GPU %016llx, game %016llx, before %016llx)\n",
                (unsigned long long)((uintptr_t)(g + i) - HEAP_BASE), (unsigned long long)s, (unsigned long long)expect,
                (unsigned long long)p);
        }
    }
    for (; i < n; i++) {  // (the tail)
        if (src[i] == pre[i]) continue;
        if (g[i] == pre[i]) g[i] = src[i]; else kept++;
    }
    static uint64_t next_log = 1;
    if (kept != k0 && kept >= next_log) {  // (1, 2, 4, 8... so far)
        next_log = kept * 2;
        LOG("[vk] copy-back: %llu game writes kept so far (the whole-range copy undid them)\n", (unsigned long long)kept);
    }
}

static void gcopy_retire(uint64_t done) {
    pthread_mutex_lock(&gc_lock);
    bool any_ready = false;
    for (int i = 0; i < gc_nback; i++)
        if (gc_back[i].seq <= done) { any_ready = true; break; }
#if defined(__ANDROID__) || defined(__OHOS__)
    bool cbwin_armed = any_ready && atomic_load_explicit(&cbwin_retire_armed, memory_order_acquire);
    if (cbwin_armed) cbwin_write_begin();
#endif
    int k = 0;
    for (int i = 0; i < gc_nback; i++) {
        if (gc_back[i].seq <= done) {
            if (!gc_back[i].shadow) {
                if (gc_back[i].pre) {
                    gcopy_back_changed((uint8_t *)(uintptr_t)gc_back[i].addr, gc_back[i].src, gc_back[i].pre, gc_back[i].len);
                    free(gc_back[i].pre);
                } else memcpy((void *)(uintptr_t)gc_back[i].addr, gc_back[i].src, gc_back[i].len);
                continue;
            }
            // (the arena: 256 bytes at a time, what the GPU changed since the last upload - the shadow - and the CPU
            // didn't: a block the CPU wrote meanwhile stays the CPU's (gres_sync uploads it); copying whole ranges
            // back undid the CPU's writes made since, for good - wrong shadows while moving)
            uint8_t *g = (uint8_t *)(uintptr_t)gc_back[i].addr, *sh = gc_back[i].shadow;
            const uint8_t *src = gc_back[i].src;
            ga_invalidate(src, gc_back[i].len);
            for (uint64_t b = 0; b < gc_back[i].len; b += 256) {
                if (resident_lookup_cache_on() && !(b & 4095) && gc_back[i].len - b >= 4096) {
                    int kk = 0;
                    while (kk < 16 && gc_back[i].bseq[b / 256 + kk] <= gc_back[i].seq) kk++;
                    if (kk == 16 && !memcmp(src + b, sh + b, 4096)) {
                        b += 4096 - 256;
                        continue;
                    }
                }
                uint64_t n = gc_back[i].len - b < 256 ? gc_back[i].len - b : 256;
                // (a block the CPU's newer data was uploaded into after this submission: the shadow is that data
                // already while the slot may not have it yet - comparing them took the slot's older bytes for the
                // GPU's and wrote them over the CPU's: the game's allocator lists looped, the game hung)
                if (gc_back[i].bseq[b / 256] > gc_back[i].seq) continue;
                if (!memcmp(src + b, sh + b, n) || memcmp(g + b, sh + b, n)) continue;  // (GPU unchanged / CPU wrote)
                ga_back_block(g + b, src + b, sh + b, n);
                memcpy(sh + b, src + b, n);
            }
        } else gc_back[k++] = gc_back[i];
    }
    gc_nback = k;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (cbwin_armed) cbwin_write_end();
#endif
    pthread_mutex_unlock(&gc_lock);
}


// ---- the arena: shader global memory that stays on the GPU (LARECOMP_VK_NO_GRES=1: off)
// The copies above are taken when a draw is translated, but a compute shader's output only reaches guest memory once
// its submission is done. The game's lighting is such a case: each frame a compute dispatch writes the light list
// (~34 KB) and then over a hundred draws' fragment shaders read it - from copies made before the dispatch had run:
// no lighting on Qualcomm's driver (Turnip reads the heap itself). So every draw and dispatch reaches global memory
// through one buffer, the arena: a range a shader stores to gets a slot there for good (resident), and everything
// after it that touches that range - the dispatch itself next frame, the draws - uses the slot, in GPU order; the
// other ranges are copied per draw into the arena's ring, as before. The CPU's writes to a resident range (the game
// clearing a counter each frame) are found by comparing the range with what was last uploaded, 256 bytes at a time,
// and copied into the slot by the GPU at the start of the submission. What a shader stored also goes back to guest
// memory once its submission is done (the game reads some of it as uniform buffers, vertices, textures), and to the
// range's last-uploaded copy, so that isn't taken for the CPU's write.
typedef struct { uint64_t lo, hi; bool store, learned; uint8_t age; } GcRange;  // heap offsets, 256-aligned; learned:
                                                                                // gres_learn (age 1: the newest)
#define GA_SIZE (128ull << 20)  // (the minimum maxStorageBufferRange)
#define GA_RES (48ull << 20)    // [0, GA_RES): resident slots; the rest: the ring
#define GA_SEG (8ull << 20)
#define GA_NRES 512
typedef struct {
    uint64_t lo, hi, off, checked;
    uint8_t *shadow;
    bool live;
    uint64_t *bseq;  // (per 256 B)
    bool learned, stored;  // (made by gres_learn; a shader has stored into it: never let go)
    bool spare;            // (a learned window out of gl_learned: let go when the space runs out - ga_res_alloc)
    uint64_t dead_seq;     // (let go: its space reusable once that submission is done - ga_free)
} GaRes;
static GaRes ga_res[GA_NRES];
static int ga_nres;
static uint64_t gres_gen = 1;
static VkBuffer ga_buf;
static VmaAllocation ga_mem;
static uint8_t *ga_ptr;
static uint64_t ga_res_top, ga_head = GA_RES, ga_seg_seq[GA_SIZE / GA_SEG];
static int gres_state = -1;
static uint64_t stat_gres_res, stat_gres_sync;  // (resident ranges used, CPU-changed bytes uploaded)

// The arena's memory not coherent (Mali: its cached type 0xb; no type is both cached and coherent): what the CPU
// writes there is flushed before the next submission (ga_wrote, ga_flush_dirty), what the GPU stored is invalidated
// before the CPU reads it (ga_invalidate). Without them the GPU read copies still in the CPU's cache and the CPU took
// stale lines for the GPU's results - null pointers, doubled text (#71); 0.2.3 used the coherent type instead, which
// on Mali is uncached: the CPU's reads and writes there crawled, 2-9 fps in the world (#88, #89, #93).
#define GA_NDIRTY 64
static bool ga_noncoherent;
static struct { uint64_t lo, hi; } ga_dirty[GA_NDIRTY];
static int ga_ndirty;

static void ga_flush_dirty(void) {
    if (!ga_ndirty) return;
    VmaAllocation a[GA_NDIRTY];
    VkDeviceSize o[GA_NDIRTY], sz[GA_NDIRTY];
    for (int i = 0; i < ga_ndirty; i++) a[i] = ga_mem, o[i] = ga_dirty[i].lo, sz[i] = ga_dirty[i].hi - ga_dirty[i].lo;
    vmaFlushAllocations(g_vk.vma, (uint32_t)ga_ndirty, a, o, sz);
    ga_ndirty = 0;
}

// The CPU wrote [off, off + len) of the arena (render thread): flushed with the next submission. The ring's copies
// follow each other, so they mostly extend the last range.
static void ga_wrote(uint64_t off, uint64_t len) {
    if (!ga_noncoherent || !len) return;
    if (ga_ndirty && ga_dirty[ga_ndirty - 1].hi == off) { ga_dirty[ga_ndirty - 1].hi = off + len; return; }
    if (ga_ndirty == GA_NDIRTY) ga_flush_dirty();
    ga_dirty[ga_ndirty].lo = off, ga_dirty[ga_ndirty].hi = off + len;
    ga_ndirty++;
}

// The GPU's stores in the arena at p, once their submission is done, before the CPU reads them
static void ga_invalidate(const void *p, uint64_t len) {
    if (ga_noncoherent) vmaInvalidateAllocation(g_vk.vma, ga_mem, (VkDeviceSize)((const uint8_t *)p - ga_ptr), len);
}
static uint64_t stat_gres_fail[5];  // (fell back to the plain copies: 0 no entry/space, 1 table full, 2 ring, 3 too big;
                                     // 4 not a fall-back: a learned range left out for lack of table slots)

static bool gres_init(void) {
    if (gres_state >= 0) return gres_state;
    gres_state = 0;
    if (getenv("LARECOMP_VK_NO_GRES")) return false;
    if (g_vk.props.limits.maxStorageBufferRange < GA_SIZE) return false;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GA_SIZE,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    // (cached: the CPU reads the GPU's stores back. Adreno's Turnip has a cached coherent type; Mali's cached one
    // isn't coherent - flushed and invalidated by hand, ga_noncoherent)
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = (getenv("LARECOMP_GA_UNCACHED") ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
                                                                           : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT) |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};  // (LARECOMP_GA_UNCACHED=1, a test)
    if (getenv("LARECOMP_GA_NONCOHERENT")) {  // (a test: Mali's case on an Adreno - a cached type that isn't coherent)
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
            if ((mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                ai.memoryTypeBits |= 1u << i;
    }
    VmaAllocationInfo inf;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &ga_buf, &ga_mem, &inf) != VK_SUCCESS || !inf.pMappedData) {
        LOG("[vk] global memory arena: not available\n");
        return false;
    }
    ga_ptr = inf.pMappedData;
    gres_state = 1;
    VkMemoryPropertyFlags mf;
    vmaGetMemoryTypeProperties(g_vk.vma, inf.memoryType, &mf);
    ga_noncoherent = !(mf & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    LOG("[vk] global memory arena: %llu MB (what shaders store stays on the GPU), memory type %u (flags 0x%x%s)\n",
        (unsigned long long)(GA_SIZE >> 20), inf.memoryType, (unsigned)mf, ga_noncoherent ? ": flushed and invalidated" : "");
    return true;
}

// A copy's place in the arena's ring (~0: none - too big, or the ring went round within one submission)
static uint64_t ga_ring(uint64_t size) {
    size = (size + 255) & ~255ull;
    if (size > GA_SEG) return ~0ull;
    if (ga_head / GA_SEG != (ga_head + size - 1) / GA_SEG || ga_head + size > GA_SIZE - 4096) {  // (the last 4 KB: GMISS)
        ga_head = (ga_head / GA_SEG + 1) * GA_SEG;
        if (ga_head >= GA_SIZE) ga_head = GA_RES;
        uint64_t q = ga_seg_seq[ga_head / GA_SEG];
        if (q >= vk_pending_seq()) return ~0ull;
        if (q) vk_wait_seq(q);  // (the segment's last readers done)
    }
    uint64_t off = ga_head;
    ga_head += size;
    ga_seg_seq[off / GA_SEG] = vk_pending_seq();
    return off;
}

// The CPU's writes to a resident range since its last upload, into its slot (by the GPU, first thing in the
// submission: once per frame - its first submission using the range - before any of its uses; once per submission
// compared the learned ranges, hundreds of KB, ~6 times a frame with the chunked submissions: memcmp was ~8% of
// the render thread)
static void gres_sync(GaRes *e) {
    uint64_t pend = vk_pending_seq(), frame = renderer_present_count() + 1;
    if (e->checked == frame) return;
    e->checked = frame;
    const uint8_t *g = (const uint8_t *)(uintptr_t)(HEAP_BASE + e->lo);
    uint64_t len = e->hi - e->lo;
    VkCommandBuffer barrier_cb = VK_NULL_HANDLE;
    for (uint64_t b = 0; b < len;) {
        if (resident_lookup_cache_on() && !(b & 4095) && len - b >= 4096 && !memcmp(g + b, e->shadow + b, 4096)) {
            b += 4096;
            continue;
        }
        if (!memcmp(g + b, e->shadow + b, 256)) { b += 256; continue; }
        uint64_t s0 = b;
        while (b < len && memcmp(g + b, e->shadow + b, 256)) b += 256;
        uint64_t n = b - s0;
        VkSpan sp = vk_transient(n, 256);
        memcpy(sp.ptr, g + s0, n);
        memcpy(e->shadow + s0, g + s0, n);
        for (uint64_t k = s0 / 256; k < (s0 + n + 255) / 256; k++) e->bseq[k] = pend;
        VkCommandBuffer up = vk_upload_cmd();
        if (up != barrier_cb) { vk_full_barrier(up); barrier_cb = up; }  // once per upload command buffer
        VkBufferCopy cp = {sp.off, e->off + s0, n};
        copy_buffer(up, sp.buf, ga_buf, 1, &cp);
        stat_gres_sync += n;
    }
}

// The resident part's space let go (merged slots, spare learned windows - gres_learn) and taken again: a slot only
// ever took new space, and a long session filled the 48 MB - every learned window stayed resident (114 in 6 minutes
// in Hateno, #89): new ranges no longer fit, the draws fell back to plain copies and the shaders' misses went
// unlearned, the frame rate falling until the game restarted. A dead slot's space and index come back once its
// submission is done and no write-back still points into it (gc_back).
static bool ga_backs_into(uint64_t off, uint64_t len) {  // (a write-back still to come reads arena [off, off + len))
    bool any = false;
    pthread_mutex_lock(&gc_lock);
    for (int i = 0; i < gc_nback && !any; i++) {
        uint64_t s = (uint64_t)(gc_back[i].src - ga_ptr);
        any = s < off + len && off < s + gc_back[i].len;
    }
    pthread_mutex_unlock(&gc_lock);
    return any;
}
static void gres_reclaim(void) {
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < ga_nres; i++) {
        GaRes *e = &ga_res[i];
        if (e->live || !e->shadow || e->dead_seq > done || ga_backs_into(e->off, e->hi - e->lo)) continue;
        free(e->shadow), free(e->bseq);
        e->shadow = NULL, e->bseq = NULL;  // (its index free: gres_get)
    }
    while (ga_nres && !ga_res[ga_nres - 1].live && !ga_res[ga_nres - 1].shadow) ga_nres--;
}

// Space for len bytes in the resident part: the top if it fits there, else the lowest gap between the slots in use
// (live, or dead but not reclaimed yet) - ~0 when none
static uint64_t ga_res_alloc(uint64_t len) {
    static uint64_t cap;  // (LARECOMP_GA_RES_MB=<n>, a test: a smaller resident part, to see it reused)
    if (!cap) { const char *e = getenv("LARECOMP_GA_RES_MB"); cap = e && atoi(e) > 0 && ((uint64_t)atoi(e) << 20) < GA_RES ? (uint64_t)atoi(e) << 20 : GA_RES; }
    len = (len + 255) & ~255ull;
    if (ga_res_top + len <= cap) { uint64_t off = ga_res_top; ga_res_top += len; return off; }
    for (int i = 0; i < ga_nres; i++)  // (out of room: the spare learned windows let go - a miss there learns it again)
        if (ga_res[i].live && ga_res[i].spare) ga_res[i].live = false, ga_res[i].dead_seq = vk_pending_seq(), gres_gen++;
    gres_reclaim();
    uint64_t at = 0;
    for (;;) {  // (first fit: the slots in use sorted by place, a gap before each)
        uint64_t next = ~0ull, end = 0;
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (!e->live && !e->shadow) continue;
            uint64_t eo = e->off, ee = e->off + ((e->hi - e->lo + 255) & ~255ull);
            if (ee > at && eo < next) next = eo, end = ee;
        }
        if (next == ~0ull) {  // (nothing in use from here on: up to the resident part's end)
            if (at + len > cap) return ~0ull;
            if (at + len > ga_res_top) ga_res_top = at + len;
            return at;
        }
        if (next >= at + len) return at;
        at = end;
    }
}

// The live resident entry covering heap [lo, hi); create: else a new one for it (and any it overlaps)
static GaRes *gres_get(uint64_t lo, uint64_t hi, bool create) {
    for (int i = 0; i < ga_nres; i++)
        if (ga_res[i].live && ga_res[i].lo <= lo && hi <= ga_res[i].hi) return &ga_res[i];
    if (!create) return NULL;
    uint64_t ulo = lo, uhi = hi;
    int over[GA_NRES], no = 0;
    for (bool grew = true; grew;) {  // (the union of the range and the entries it overlaps)
        grew = false;
        no = 0;
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (!e->live || e->hi <= ulo || e->lo >= uhi) continue;
            over[no++] = i;
            if (e->lo < ulo) { ulo = e->lo; grew = true; }
            if (e->hi > uhi) { uhi = e->hi; grew = true; }
        }
    }
    if (no && in_pass) vk_end_pass();  // (merging copies slot to slot: outside any render pass)
    uint64_t len = uhi - ulo;
    int slot = -1;
    for (int pass = 0; pass < 2 && slot < 0; pass++) {
        if (pass) gres_reclaim();
        for (int i = 0; i < ga_nres; i++) if (!ga_res[i].live && !ga_res[i].shadow) { slot = i; break; }
        if (slot < 0 && ga_nres < GA_NRES) slot = ga_nres++;
    }
    uint64_t at = slot < 0 ? ~0ull : ga_res_alloc(len);
    if (at == ~0ull) {
        static int told;
        if (!told++) LOG("[vk] global memory arena: its resident part is full (%d slots, %.1f of %llu MB in use)\n", ga_nres,
                         ga_res_top / 1048576.0, (unsigned long long)(GA_RES >> 20));
        if (slot >= 0 && slot == ga_nres - 1 && !ga_res[slot].shadow) ga_nres--;  // (the index taken back)
        return NULL;
    }
    GaRes *n = &ga_res[slot];
    uint8_t *shadow = malloc(len);
    uint64_t *bseq = calloc((len + 255) / 256, sizeof *bseq);
    if (!shadow || !bseq) { free(shadow); free(bseq); if (slot == ga_nres - 1) ga_nres--; return NULL; }
    const uint8_t *g = (const uint8_t *)(uintptr_t)(HEAP_BASE + ulo);
    *n = (GaRes){ulo, uhi, at, renderer_present_count() + 1, shadow, true, bseq};  // (synced: this frame)
    memcpy(shadow, g, len);
    memcpy(ga_ptr + n->off, g, len);  // (a new slot: nothing on the GPU uses it yet)
    ga_wrote(n->off, len);
    if (no) {  // the overlapped slots may hold the GPU's results: into the new one, in GPU order
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        for (int k = 0; k < no; k++) {
            GaRes *e = &ga_res[over[k]];
            gres_sync(e);
            VkBufferCopy cp = {e->off, n->off + (e->lo - ulo), e->hi - e->lo};
            copy_buffer(cb, ga_buf, ga_buf, 1, &cp);
            n->stored |= e->stored;
            e->live = false, e->dead_seq = vk_pending_seq();  // (its space and index back once that's done: gres_reclaim)
        }
        vk_full_barrier(cb);
        dchain_after = false;
    }
    gres_gen++;
    return n;
}

// This draw's / dispatch's ranges through the arena: false - not possible here, the plain copies instead
// Learned ranges: shaders also reach global memory through pointers, outside the storage buffers bound to them -
// the lighting's draws read the light count, next to a light list a compute dispatch writes, without having the list
// bound (~950k reads a frame, all zero: a dark scene). The shaders record such misses (gmiss, at the arena's end); a
// miss inside a resident range makes that range part of every table from then on, pointing at its slot.
// (2026-12-11, #674) 32, was 16: Mali logs (a G925's, a G720's for 2 h) learned the same ~30 windows over and over -
// 150 and 204 times, each time after a draw read zeros there. The table takes only what its slots leave (gres_prepare:
// newest first), so more of them costs no failed draws; the arena holds them (up to 320 KB each, 128 MB).
#define GL_MAX 32
static GcRange gl_learned[GL_MAX];
static int gl_n;

// (#607) The learned windows near a new one joined into one slot, so one table entry: a Mali-G615's lighting learned
// ~20 windows of 320 KB in two clusters (0x97740000-0x97c10000, 0x9e4e0000-0x9ec30000), more than the 32 entries
// left them with the draws' own ranges - some always out, the scene dark with only what glows, whichever were out.
// [*lo, *hi) widened over the live learned slots within GL_JOIN_GAP of it, while the whole stays within GL_JOIN_SPAN
// and covers no other resident slot (a range shaders store to stays as it is); gres_get then merges them. Each slot
// is compared with guest memory once a frame (gres_sync), so the span is capped. LARECOMP_GL_JOIN=0: off (a test).
// The number joined, 0: none.
#define GL_JOIN_GAP (1ull << 20)
#define GL_JOIN_SPAN (8ull << 20)
static int gl_join(uint64_t *lo, uint64_t *hi) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_GL_JOIN"); on = !e || atoi(e) != 0; }
    if (!on) return 0;
    int joined = 0;
    for (bool grew = true; grew;) {
        grew = false;
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (!e->live || !e->learned || (e->lo >= *lo && e->hi <= *hi)) continue;
            uint64_t gap = e->hi <= *lo ? *lo - e->hi : e->lo >= *hi ? e->lo - *hi : 0;
            uint64_t nlo = e->lo < *lo ? e->lo : *lo, nhi = e->hi > *hi ? e->hi : *hi;
            if (gap > GL_JOIN_GAP || nhi - nlo > GL_JOIN_SPAN) continue;
            bool other = false;  // (a slot not learned in between: left as it is)
            for (int k = 0; k < ga_nres && !other; k++) {
                GaRes *f = &ga_res[k];
                other = f->live && !f->learned && f->lo < nhi && nlo < f->hi;
            }
            if (other) continue;
            *lo = nlo, *hi = nhi;
            joined++;
            grew = true;
        }
    }
    return joined;
}

static void gres_learn(uint32_t off) {
    for (int i = 0; i < gl_n; i++)
        if (gl_learned[i].lo <= off && off < gl_learned[i].hi) {
            // (#607: a miss inside a window already learned - one the table had no room for, left out at the oldest
            // end: the lighting read zeros there for as long as the set of windows stayed the same, a black scene with
            // only what glows on a Mali-G615 after a shrine. It goes to the newest end, into the next tables.)
            if (i < gl_n - 1) {
                GcRange t = gl_learned[i];
                memmove(gl_learned + i, gl_learned + i + 1, sizeof gl_learned[0] * (size_t)(gl_n - 1 - i));
                gl_learned[gl_n - 1] = t;
                static unsigned logs;
                if (logs++ < 20)
                    LOG("[vk] global memory: shaders reach heap %x in a learned window left out of their tables - %llx+%llx "
                        "back to the front\n", off, (unsigned long long)t.lo, (unsigned long long)(t.hi - t.lo));
            }
            return;
        }
    GaRes *in = NULL;
    for (int i = 0; i < ga_nres && !in; i++)
        if (ga_res[i].live && ga_res[i].lo <= off && off < ga_res[i].hi) in = &ga_res[i];
    if (in) in->spare = false;
    if (!in) {  // (data the CPU writes, reached by pointer - the lights' parameters, objects' data: resident too, a
                // window around it between the ranges already resident - 64 KB before, 256 KB after: the objects'
                // data grows upward as the game allocates (walking around: a miss, and wrong shadows, for every
                // 16 KB until learned); gres_sync keeps it current)
        uint64_t base = off & ~0xFFFFull;
        uint64_t lo = base > 0x10000 ? base - 0x10000 : 0, hi = base + 0x40000;
        if (hi > HEAP_MAX) hi = HEAP_MAX;
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (!e->live) continue;
            if (e->hi <= off && e->hi > lo) lo = e->hi;
            if (e->lo > off && e->lo < hi) hi = e->lo;
        }
        if (hi <= lo) return;
        uint64_t wlo = lo, whi = hi;
        int joined = gl_join(&lo, &hi);
        if (!(in = gres_get(lo, hi, true)) && joined) joined = 0, in = gres_get(wlo, whi, true);  // (no room for the whole: alone)
        if (!in) return;
        in->learned = true;
        in->spare = false;
        if (joined) {  // (their entries: the one slot's now)
            int k = 0;
            for (int i = 0; i < gl_n; i++)
                if (!(in->lo <= gl_learned[i].lo && gl_learned[i].hi <= in->hi)) gl_learned[k++] = gl_learned[i];
            gl_n = k;
            static unsigned logs;
            if (logs++ < 40)
                LOG("[vk] global memory: learned window at heap %x joined with %d near it - %llx+%llx, one table entry\n", off,
                    joined, (unsigned long long)in->lo, (unsigned long long)(in->hi - in->lo));
        }
    }
    if (gl_n == GL_MAX) {  // (the oldest out - its window a spare, if only learning made it: ga_res_alloc)
        for (int i = 0; i < ga_nres; i++) {
            GaRes *e = &ga_res[i];
            if (e->live && e->learned && !e->stored && e->lo == gl_learned[0].lo && e->hi == gl_learned[0].hi) e->spare = true;
        }
        memmove(gl_learned, gl_learned + 1, sizeof gl_learned[0] * --gl_n);
    }
    gl_learned[gl_n++] = (GcRange){in->lo, in->hi};
    LOG("[vk] global memory: shaders reach heap %x outside their tables - %llx+%llx goes in every table\n", off,
        (unsigned long long)in->lo, (unsigned long long)(in->hi - in->lo));
}

// Load-only arena copies are immutable until their submission retires. Compare against that exact copy;
// no assumption that guest memory remains unchanged between draws.
static uint64_t ga_load_copy(uint64_t at, uint64_t size) {
    static struct { uint64_t at, size, off, seq, gen; bool valid; } cache[64];
    static int reuse = -1;
    if (reuse < 0) { const char *e = getenv("LARECOMP_GCOPY_REUSE"); reuse = !e || atoi(e) != 0; }
    uint64_t seq = vk_pending_seq();
    unsigned slot = (unsigned)((at >> 8) ^ (size >> 8)) & 63;
    const uint8_t *src = (const uint8_t *)(uintptr_t)(HEAP_BASE + at);
    if (reuse && cache[slot].valid && cache[slot].seq == seq && cache[slot].gen == gcopy_gen &&
        cache[slot].at == at && cache[slot].size == size && !memcmp(ga_ptr + cache[slot].off, src, size))
        return cache[slot].off;
    uint64_t off = ga_ring(size);
    if (off == ~0ull) return off;
    memcpy(ga_ptr + off, src, size);
    ga_wrote(off, size);
    cache[slot].at = at; cache[slot].size = size; cache[slot].off = off;
    cache[slot].seq = seq; cache[slot].gen = gcopy_gen; cache[slot].valid = true;
    return off;
}

// The plan and its emission look up the same starts for thousands of draws. Both the containing
// slot and the end of a gap stay valid until a resident slot is created, merged or released.
typedef struct { uint64_t at, end, gen; GaRes *slot; } GaLookup;
static const GaLookup *gres_lookup(uint64_t at) {
    static GaLookup cache[256];
    GaLookup *hit = &cache[((at >> 8) ^ (at >> 18) ^ (at >> 28)) & 255];
    if (resident_lookup_cache_on() && hit->end && hit->gen == gres_gen && hit->at == at) return hit;
    *hit = (GaLookup){at, UINT64_MAX, gres_gen, NULL};
    for (int k = 0; k < ga_nres; k++) {
        GaRes *e = &ga_res[k];
        if (!e->live) continue;
        if (e->lo <= at && at < e->hi) {
            hit->slot = e;
            hit->end = e->hi;
            break;
        }
        if (e->lo > at && e->lo < hit->end) hit->end = e->lo;
    }
    return hit;
}

// The table entries a load range takes (gres_prepare: its resident parts and the gaps between them, one each)
static int gres_need(uint64_t lo, uint64_t hi) {
    int n = 0;
    for (uint64_t at = lo; at < hi; n++) {
        uint64_t end = gres_lookup(at)->end;
        at = end < hi ? end : hi;
    }
    return n;
}

static bool gres_prepare(const GcRange *r, int m, bool store) {
    if (!gres_init()) return false;
    {   // LARECOMP_GMISS: the arena's state every ~5 s
        static uint64_t last;
        if (getenv("LARECOMP_GMISS") && renderer_present_count() - last >= 300) {
            last = renderer_present_count();
            int live = 0;
            for (int i = 0; i < ga_nres; i++) live += ga_res[i].live;
            LOG("[gres] frame %llu: %d resident ranges (%d entries), %.1f of %llu MB, %d learned, %.1f KB synced; plain copies "
                "instead: %llu no entry/space, %llu table full, %llu ring, %llu too big; %llu learned ranges left out\n",
                (unsigned long long)last, live, ga_nres, ga_res_top / 1048576.0, (unsigned long long)(GA_RES >> 20), gl_n,
                stat_gres_sync / 1024.0, (unsigned long long)stat_gres_fail[0], (unsigned long long)stat_gres_fail[1],
                (unsigned long long)stat_gres_fail[2], (unsigned long long)stat_gres_fail[3], (unsigned long long)stat_gres_fail[4]);
            stat_gres_sync = 0;
            memset(stat_gres_fail, 0, sizeof stat_gres_fail);
        }
    }
    if (maxwell_gmem_miss_log) {  // the accesses outside the tables lately: learned (and logged with LARECOMP_GMISS)
        static uint64_t calls, last_frame;
        if (++calls % 256 == 0 && renderer_present_count() - last_frame >= 30) {
            last_frame = renderer_present_count();
            static int logit = -1;
            if (logit < 0) logit = getenv("LARECOMP_GMISS") != NULL;
            uint32_t *w = (uint32_t *)(ga_ptr + (uint64_t)GMISS_WORD * 4);
            ga_invalidate(w, 4096);
            uint32_t cnt = __atomic_load_n(&w[0], __ATOMIC_RELAXED);
            if (cnt) {
                char b[1024];
                int o = 0, ns = 0;
                uint32_t seen[64];
                for (uint32_t i = 0; i < cnt && i < 64; i++) {
                    uint32_t a = w[1 + i] & ~255u;
                    bool dup = false;
                    for (int k = 0; k < ns; k++) dup |= seen[k] == a;
                    if (dup) continue;
                    seen[ns++] = a;
                    if (o < 980) o += snprintf(b + o, sizeof b - o, " %x", w[1 + i]);
                    gres_learn(w[1 + i]);
                }
                if (logit) LOG("[gmiss] frame %llu: %u accesses outside the tables, at:%s\n", (unsigned long long)last_frame, cnt, b);
                w[0] = 0;
                ga_wrote((uint64_t)GMISS_WORD * 4, 4);
            }
        }
    }
    // Learned ranges take only the slots the draw's own ranges leave: a table they filled failed the whole draw over
    // to the plain copies - every range copied by the CPU, megabytes a draw. After loads (a teleport, out of a shrine)
    // the learned ranges fill up: 15 GB of copies every 2 s and 6 fps on a Mali-G925 until the game restarted (#89),
    // the same on a Mali-G720 before its crashes (#131). A learned range left out reads zero there, as before learning.
    int need[6 * 16 + GL_MAX], after[6 * 16 + GL_MAX + 1];  // (entries each range takes; the bound ones' from i on)
    after[m] = 0;
    for (int i = m - 1; i >= 0; i--) {
        need[i] = r[i].store ? 1 : gres_need(r[i].lo, r[i].hi);
        after[i] = after[i + 1] + (r[i].learned ? 0 : need[i]);
    }
    // (#607) The learned ranges that fit, newest first: by address, the low ones always won and a window learned
    // again high in the heap could stay out of every table.
    bool take[6 * 16 + GL_MAX];
    {
        int room = GMAP_MAX - after[0], want = 0, nl = 0, li[GL_MAX];
        for (int i = 0; i < m; i++) {
            take[i] = true;
            if (r[i].learned && nl < GL_MAX) want += need[i], li[nl++] = i;
        }
        if (want > room) {  // (not all of them: sorted by age, at most GL_MAX of them)
            for (int a = 1; a < nl; a++)
                for (int b = a; b > 0 && r[li[b]].age < r[li[b - 1]].age; b--) { int t = li[b]; li[b] = li[b - 1], li[b - 1] = t; }
            for (int k = 0; k < nl; k++) {
                int i = li[k];
                take[i] = need[i] <= room;
                if (take[i]) room -= need[i];
            }
        }
    }
    uint32_t tab[(GMAP_MAX + 1) * 4];
    memset(tab, 0, sizeof tab);
    int n = 0;
#define GRES_ADD(at, len, off)                                                                                        \
    do {                                                                                                               \
        if (n == GMAP_MAX) { stat_gres_fail[1]++; return false; }                                                      \
        tab[n * 4 + 0] = (uint32_t)(at);                                                                               \
        tab[n * 4 + 1] = (uint32_t)(len);                                                                              \
        tab[n * 4 + 2] = (uint32_t)((off) >> 2);                                                                       \
        n++;                                                                                                           \
    } while (0)
    for (int i = 0; i < m; i++) {
        uint64_t lo = r[i].lo, hi = r[i].hi;
        if (r[i].learned && (!take[i] || n + need[i] + after[i + 1] > GMAP_MAX) && AB("glskip") != 0) {
            stat_gres_fail[4]++;
            continue;
        }
        if (r[i].store) {  // a storing shader's bound ranges: resident from now on
            GaRes *e = gres_get(lo, hi, true);
            if (!e) { stat_gres_fail[0]++; return false; }
            e->stored = true;
            gres_sync(e);
            GRES_ADD(lo, hi - lo, e->off + (lo - e->lo));
            stat_gres_res++;
            // and back into guest memory once done, as on Turnip (where the GPU writes the heap itself): the game
            // also reads what its compute shaders wrote as uniform buffers, vertices and textures, which come from
            // guest memory (gcopy_retire, at the game's waits)
            pthread_mutex_lock(&gc_lock);
            append_resident_writeback((GcBack){ga_ptr + e->off + (lo - e->lo), HEAP_BASE + lo, hi - lo, vk_pending_seq(),
                                               e->shadow + (lo - e->lo), e->bseq + (lo - e->lo) / 256, NULL});
            pthread_mutex_unlock(&gc_lock);
            continue;
        }
        for (uint64_t at = lo; at < hi;) {  // loads: resident parts from their slots, the rest copied
            const GaLookup *lookup = gres_lookup(at);
            GaRes *in = lookup->slot;
            uint64_t next = lookup->end < hi ? lookup->end : hi;
            if (in) {
                uint64_t end = next;
                if (end < hi && n == GMAP_MAX - 1) {  // (one table slot left: copy the whole tail rather than overflow)
                    uint64_t off = ga_load_copy(at, hi - at);
                    if (off == ~0ull) { stat_gres_fail[hi - at > GA_SEG ? 3 : 2]++; return false; }
                    GRES_ADD(at, hi - at, off);
                    break;
                }
                gres_sync(in);
                GRES_ADD(at, end - at, in->off + (at - in->lo));
                stat_gres_res++;
                at = end;
                continue;
            }
            if (next < hi && n == GMAP_MAX - 1) next = hi;
            uint64_t off = ga_load_copy(at, next - at);
            if (off == ~0ull) { stat_gres_fail[next - at > GA_SEG ? 3 : 2]++; return false; }
            GRES_ADD(at, next - at, off);
            at = next;
        }
    }
#undef GRES_ADD
    tab[GMAP_MAX * 4] = (uint32_t)n;
    memcpy(gmap_tab, tab, sizeof tab);
    gc_span = (VkSpan){.buf = ga_buf, .off = 0, .ptr = ga_ptr};
    gc_size = GA_SIZE;
    return true;
}

// The shaders' miss log (binding GMISS_BUFFER_INDEX): the arena's last 4 KB, else (no arena) a scratch buffer
static VkDescriptorBufferInfo gmiss_info(void) {
    if (gres_init()) return (VkDescriptorBufferInfo){ga_buf, (uint64_t)GMISS_WORD * 4, 4096};
    static const uint32_t zero[1024];
    VkSpan sp = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){sp.buf, sp.off, sizeof zero};
}

static void gres_reset(void) {
    gres_gen++;
    pthread_mutex_lock(&gc_lock);
    for (int i = 0; i < gc_nback; i++) free(gc_back[i].pre);
    free(gc_back);
    gc_back = NULL;
    gc_back_capacity = 0;
    gc_nback = 0;  // (their shadow / bseq pointers and guest addresses belong to the boot being torn down)
    pthread_mutex_unlock(&gc_lock);
    for (int i = 0; i < ga_nres; i++) { free(ga_res[i].shadow); free(ga_res[i].bseq); }
    memset(ga_res, 0, sizeof ga_res);
    ga_nres = 0;
    ga_res_top = 0;
    ga_head = GA_RES;
    ga_ndirty = 0;
    gl_n = 0;
    memset(ga_seg_seq, 0, sizeof ga_seg_seq);
}

// The storage buffers of the stages in stage_mask (bit = st.sbuf index) into the ring; store: copied back later.
// The heap placed in GPU memory but larger than one storage buffer reaches (maxStorageBufferRange, 2 GB on Adreno;
// BOTW's heap is ~3 GB): a vertex or fragment shader's global loads past that read zero - BOTW's text, whose glyphs a
// vertex shader reads from a buffer ~2.7 GB into the heap, didn't show. Draws then work like gfast_prepare's window:
// the table (GMap) lists the storage buffers bound to the draw's stages (with gcopy_prepare's margin before each), all
// inside one window of the heap that starts at the first of them (GFast's descriptor: gmem_buf from that offset).
// Accesses outside the table go to the heap from its start, as before.
static void gwin_prepare(unsigned stage_mask) {
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gc_size = 0;
    gmem_info();
    uint64_t reach = g_vk.props.limits.maxStorageBufferRange & ~3ull;
    gfast_win = (VkDescriptorBufferInfo){gmem_buf, 0, reach < gmem_size ? reach : gmem_size};
    if (!gmem_buf) return;
    GcRange r[6 * 16];
    int n = 0;
    for (int s = 0; s < 6; s++) {
        if (!(stage_mask & (1u << s))) continue;
        for (int i = 0; i < 16; i++) {  // heap offsets, 256-aligned, 4 KB of margin before (gcopy_prepare)
            uint64_t a = st.sbuf[s][i].addr, sz = st.sbuf[s][i].size;
            if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
            uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
            lo = lo > 4096 ? (lo - 4096) & ~255ull : 0;
            if (hi > gmem_size) hi = gmem_size;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
            r[k].lo = lo; r[k].hi = hi;
        }
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merged
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    if (!m) return;
    uint64_t al = g_vk.props.limits.minStorageBufferOffsetAlignment ? g_vk.props.limits.minStorageBufferOffsetAlignment : 256;
    uint64_t base = r[0].lo / al * al;
    if (reach > gmem_size - base) reach = gmem_size - base;
    int k = 0;
    for (int i = 0; i < m && k < GMAP_MAX; i++) {
        if (r[i].hi - base > reach) break;  // (out of the window's reach: the heap from its start, as before)
        gmap_tab[k * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[k * 4 + 1] = (uint32_t)(r[i].hi - r[i].lo);
        gmap_tab[k * 4 + 2] = (uint32_t)((r[i].lo - base) >> 2);
        k++;
    }
    gmap_tab[GMAP_MAX * 4] = (uint32_t)k;
    gfast_win = (VkDescriptorBufferInfo){gmem_buf, base, reach};
}

// The heap placed (gwin_mode), a draw whose only global memory is its vertex shader's loads, a little of it: those
// ranges copied as the draw is recorded, as its constant buffers are, instead of read through the heap's window when
// the GPU runs. BOTW's text draws its glyphs from a buffer the game fills each frame: with the sync lag the CPU was
// already writing the next frame's into it, and the Game Over title showed only "ME" - other glyphs' places - until
// the game left the screen (2026-10-28). false: too much, or nothing bound (gwin_prepare then).
// (test, 2026-11-28: the rain in slow motion with the heap placed - its particles are simulated by compute dispatches
// that read and write the heap in place when the GPU runs them, late after the translation; in the copy mode they read
// a snapshot taken at translation, with the frame's constants, and the rain is right) LARECOMP_VK_CS_SNAP=1: with the
// heap placed, a storing / loading dispatch's storage ranges (64 KB .. 4 MB in all) copied at translation like
// gsnap_prepare; what it stores goes back to the heap by a GPU copy after it (cs_snap_finish).
static GcRange cs_snap_r[GMAP_MAX];
static uint64_t cs_snap_off[GMAP_MAX];
static int cs_snap_n;
static bool cs_snap_wanted(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_VK_CS_SNAP") && atoi(getenv("LARECOMP_VK_CS_SNAP"));
    return on && gwin_mode && gmem_buf;
}
static bool cs_snap_prepare(void) {
    cs_snap_n = 0;
    if (!cs_snap_wanted()) return false;
    GcRange r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        if (m && r[i].lo <= r[m - 1].hi) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    for (int i = 0; i < m; i++) total += r[i].hi - r[i].lo;
    if (!m || m > GMAP_MAX || total > (4u << 20)) return false;
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gfast_win = (VkDescriptorBufferInfo){0};
    gc_span = vk_transient(total, 256);
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        memcpy((uint8_t *)gc_span.ptr + off, (const void *)(uintptr_t)(HEAP_BASE + r[i].lo), len);
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        cs_snap_r[i] = r[i], cs_snap_off[i] = off;
        off += len;
    }
    gc_size = total;
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    cs_snap_n = m;
    return true;
}
static void cs_snap_finish(VkCommandBuffer cb, bool store) {
    if (store && cs_snap_n) {
        VkBufferCopy back[GMAP_MAX];
        for (int i = 0; i < cs_snap_n; i++)
            back[i] = (VkBufferCopy){gc_span.off + cs_snap_off[i], cs_snap_r[i].lo, cs_snap_r[i].hi - cs_snap_r[i].lo};
        vk_full_barrier(cb);
        copy_buffer(cb, gc_span.buf, gmem_buf, (uint32_t)cs_snap_n, back);
        vk_full_barrier(cb);
    }
    cs_snap_n = 0;
    gc_size = 0;
}

static bool gsnap_prepare(void) {
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gc_size = 0;
    GcRange r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[0][i].addr, sz = st.sbuf[0][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        if (m && r[i].lo <= r[m - 1].hi) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    for (int i = 0; i < m; i++) total += r[i].hi - r[i].lo;
    if (!m || m > GMAP_MAX || total > (64u << 10)) return false;
    gc_span = vk_transient(total, 256);
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        memcpy((uint8_t *)gc_span.ptr + off, (const void *)(uintptr_t)(HEAP_BASE + r[i].lo), len);
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += len;
    }
    gc_size = total;
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    return true;
}

// The bound storage buffers of the stages in stage_mask as heap ranges (with gcopy_prepare's margin), sorted and merged
static int gcopy_ranges(unsigned stage_mask, bool store, GcRange *r);

// A storing draw's ranges made resident before its render pass opens (copy mode, the arena: Mali, whose shared-file heap
// fails, or LARECOMP_VK_NO_PLACED=1). gres_get merges a new range with the resident ones it overlaps by copying slot to
// slot, which needs no render pass open: inside draw_ it ended the pass, and the draw was then recorded outside any
// render pass (draw_ opens the pass before it prepares the arena). Now the pass is ended, if at all, before begin_pass;
// from then on the range is resident and needs nothing. In TOTKRecompAndroid (27be190), whose gres_get refused the merge
// instead, ~95 draws a frame took the plain copies and the light flashed every other frame on Mali.
// LARECOMP_GRES_PREMERGE=0: off.
static void gres_premerge(unsigned stage_mask) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_GRES_PREMERGE") || atoi(getenv("LARECOMP_GRES_PREMERGE"));
    if (!on || !gres_init()) return;
    GcRange r[6 * 16];
    int m = gcopy_ranges(stage_mask, true, r);
    for (int i = 0; i < m; i++) {
        if (gres_get(r[i].lo, r[i].hi, false)) continue;  // (covered already)
        bool overlaps = false;
        for (int k = 0; k < ga_nres && !overlaps; k++)
            overlaps = ga_res[k].live && ga_res[k].lo < r[i].hi && r[i].lo < ga_res[k].hi;
        if (!overlaps) continue;  // (a new slot needs no copies: gres_get makes it inside the pass too)
        if (in_pass) vk_end_pass();
        gres_get(r[i].lo, r[i].hi, true);
    }
}

static int gcopy_ranges(unsigned stage_mask, bool store, GcRange *r) {
    int n = 0;
    // a margin before each bound range (LARECOMP_GMARGIN bytes, 4 KB): the lighting's shaders read a header 0x100-0x200
    // bytes before the light list's bound address (the light count: ~950k reads a frame outside the tables - zero
    // lights, a dark scene - LARECOMP_GMISS); on Turnip the heap itself is there
    static long margin = -1;
    if (margin < 0) { const char *e = getenv("LARECOMP_GMARGIN"); margin = e ? atol(e) : 4096; }
    for (int s = 0; s < 6; s++) {
        if (!(stage_mask & (1u << s))) continue;
        for (int i = 0; i < 16; i++) {  // heap offsets, 256-aligned
            uint64_t a = st.sbuf[s][i].addr, sz = st.sbuf[s][i].size;
            if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > HEAP_MAX) continue;
            uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
            lo = lo > (uint64_t)margin ? (lo - (uint64_t)margin) & ~255ull : 0;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
            r[k] = (GcRange){lo, hi, store};
        }
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merged (nearby bound ranges too: a table entry costs more than a small gap)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    if (m > GMAP_MAX) m = GMAP_MAX;
    return m;
}

static void gcopy_prepare(unsigned stage_mask, bool store) {
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
#if defined(__ANDROID__) || defined(__OHOS__)
    gfast_win = (VkDescriptorBufferInfo){0};
#endif
    gc_size = 0;
    GcRange r[6 * 16];
    int m = gcopy_ranges(stage_mask, store, r);
    // The learned ranges (reached through pointers - gres_learn): newest first while table slots remain, never
    // expanding a storing range's write-back or collapsing unrelated heap regions into one multi-megabyte span.
    int gi = gl_n - 1;
    for (; gi >= 0 && m < GMAP_MAX - 2; gi--) {
        uint64_t lo = gl_learned[gi].lo, hi = gl_learned[gi].hi;
        bool covered = false;
        for (int k = 0; k < m && !covered; k++) {
            if (r[k].lo <= lo && hi <= r[k].hi) { covered = true; break; }
            if (!r[k].store && lo <= r[k].hi + 4096 && hi + 4096 >= r[k].lo) {
                if (lo < r[k].lo) r[k].lo = lo;
                if (hi > r[k].hi) r[k].hi = hi;
                covered = true;
            }
        }
        if (covered) continue;
        int k = m++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
        r[k] = (GcRange){lo, hi, false, true, (uint8_t)(gl_n - gi)};
    }
    if (gi >= 0) stat_gres_fail[4] += (uint64_t)(gi + 1);  // (the oldest learned ones, no slot left: counted as left out)
    uint64_t total = 0;
    for (int i = 0; i < m; i++) total += (r[i].hi - r[i].lo + 255) & ~255ull;
    {   // LARECOMP_LOG_GCOPY=n: every copy of one frame in n (which stages, storing or not, the ranges) - diagnostics
        static long logn = -1;
        if (logn < 0) { const char *e = getenv("LARECOMP_LOG_GCOPY"); logn = e ? atol(e) : 0; }
        if (logn > 0 && renderer_present_count() % (uint64_t)logn == 0) {
            char b[512];
            int o = 0;
            for (int i = 0; i < m && o < 440; i++)
                o += snprintf(b + o, sizeof b - o, " %llx+%llx", (unsigned long long)r[i].lo, (unsigned long long)(r[i].hi - r[i].lo));
            LOG("[gcopy] frame %llu stages %x %s %d ranges %.1f KB:%s%s\n", (unsigned long long)renderer_present_count(),
                stage_mask, store ? "STORE" : "load", m, total / 1024.0, b, total > (64ull << 20) ? " (TOO MUCH: skipped)" : "");
        }
    }
    if (m && gres_prepare(r, m, store)) return;  // (the arena: what shaders store stays on the GPU)
    memset(gmap_tab, 0, sizeof gmap_tab);
    gc_size = 0;
    if (!m || total > (64ull << 20)) return;  // (too much: those loads read zero, as without this)
    gc_span = vk_transient(total, 256);
    gc_size = total;
    uint64_t off = 0, seq = vk_pending_seq();
    pthread_mutex_lock(&gc_lock);
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        memcpy((uint8_t *)gc_span.ptr + off, (const void *)(uintptr_t)(HEAP_BASE + r[i].lo), len);
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        if (r[i].store && !gres_init()) {
            // (the range as it is now, kept: gcopy_retire writes back only what the GPU changed from it - #401)
            static int whole = -1;
            if (whole < 0) whole = getenv("LARECOMP_GCOPY_WHOLE") && atoi(getenv("LARECOMP_GCOPY_WHOLE"));
            uint8_t *pre = whole ? NULL : malloc(len);
            if (pre) memcpy(pre, (const uint8_t *)gc_span.ptr + off, len);
            if (!whole && !pre) FATAL("cannot preserve original GPU writeback bytes\n");
            append_writeback((GcBack){(const uint8_t *)gc_span.ptr + off, HEAP_BASE + r[i].lo, len, seq, NULL, NULL, pre});
        }
        off += (len + 255) & ~255ull;
    }
    pthread_mutex_unlock(&gc_lock);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
}
#endif

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
// Device-local bytes kept; the least recently used go first. 768 MB normally, or a twelfth of the RAM on the
// 4 GB low-RAM path (~280 MB on a Galaxy Tab A9+ reporting 3.4 GB, 2026-11-08).
// LARECOMP_VC_BUDGET_MB=<n>: that many.
static uint64_t vc_budget(void) {
    static uint64_t b;
    if (!b) {
        const char *e = getenv("LARECOMP_VC_BUDGET_MB");
        long total_kb = 0;
        FILE *f = fopen("/proc/meminfo", "r");
        if (f) {
            if (fscanf(f, "MemTotal: %ld kB", &total_kb) != 1) total_kb = 0;
            fclose(f);
        }
        b = 768ull << 20;
        if (vk_low_ram() && total_kb && (uint64_t)total_kb * 1024 / 12 < b)
            b = (uint64_t)total_kb * 1024 / 12;
        if (e && atol(e) > 0) b = (uint64_t)atol(e) << 20;
        LOG("[vk] buffer cache: up to %llu MB on the GPU\n", (unsigned long long)(b >> 20));
    }
    return b;
}
#define VC_BUDGET vc_budget()
// (frame: the presented frame it was last drawn from. An entry drawn from in this frame or the last isn't evicted: with
// more ranges in use than the budget holds, the least recently used went every frame and came back copied whole - in
// TOTK on a Dimensity 9500 in copy mode, 5-8 GB a 2 s window, 2-3 fps. Those draws are copied per draw instead.)
typedef struct { uint64_t lo, hi, used_seq, frame; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
#define VC_KEEP_FRAMES 2
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 1);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

// Batched page-generation scan for persistent span cache (mln_vk.c PSC): collect the OS write bits once for a range
// and stamp written pages with one new generation; callers remember *now and later compare with check_gen without
// re-querying the OS. Shares vc_page_gen/vc_page_gpu with vk_pages_changed.
int vk_pages_scan_range(uint64_t addr, uint64_t size, uint32_t *now) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint32_t g = ++vc_gen;
    for (uint64_t c = lo; c < hi; c += 4096ull * VC_PAGE) {
        uint64_t ce = c + 4096ull * VC_PAGE < hi ? c + 4096ull * VC_PAGE : hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + c, ce - c, pages, 4096, &pg);
        if (n < 0) return -1;
        if (n >= 4096) for (uint64_t p = c / VC_PAGE; p < ce / VC_PAGE; p++) vc_page_gen[p] = g;
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    }
    *now = g;
    return 0;
}
// 0: no tracked write since `since`, 1: written, -1: unknown/GPU-written.
int vk_pages_check_gen(uint64_t addr, uint64_t size, uint32_t since) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) return 1;
    }
    return 0;
}

// Internal (non-guest-CPU) writes into the heap: compute/gmem write-backs and guest snapshots copy directly into
// guest memory, bypassing the mprotect-based page write tracker.  Stamp their pages so persistent caches (PSC spans,
// plan tail tokens) observe the change on the next validation.
void vk_pages_mark_write(uint64_t addr, uint64_t size) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    uint32_t g = ++vc_gen;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++) vc_page_gpu[p] = 1;
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
// The last store's submission (sync lag), and LARECOMP_LOG_STORES=<frame>: that frame's storing draws and dispatches -
// the stage, its shader's code address, the submission and the storage buffers bound (where its stores may land)
static void note_gmem_store(int stage) {
    atomic_store(&g_gmem_store_seq, vk_pending_seq());
    static long at = -2;
    if (at == -2) at = getenv("LARECOMP_LOG_STORES") ? atol(getenv("LARECOMP_LOG_STORES")) : -1;
    if (at < 0 || (long)renderer_present_count() != at || !st.program) return;
    char line[700];
    int o = snprintf(line, sizeof line, "[stores] frame %ld seq %llu stage %d code %llx:", at, (unsigned long long)vk_pending_seq(),
                     stage, (unsigned long long)st.program->stages[stage].code_addr);
    for (int i = 0; i < 16 && o < (int)sizeof line - 48; i++)
        if (st.sbuf[stage][i].addr)
            o += snprintf(line + o, sizeof line - o, " sb%d %llx+%llx", i, (unsigned long long)st.sbuf[stage][i].addr,
                          (unsigned long long)st.sbuf[stage][i].size);
    LOG("%s\n", line);
}

static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    bool cpu_fill = !gmem_buf && atomic_load_explicit(&gcopy_mode, memory_order_relaxed);  // (Qualcomm's driver: filled from the CPU - vc_flush)
#else
    bool cpu_fill = false;
#endif
    if (!vc_on || (!gmem_buf && !cpu_fill) || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (hi > (gmem_buf ? gmem_size : HEAP_MAX)) return false;
    uint64_t pend = vk_pending_seq(), frame = renderer_present_count();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && c->frame + VC_KEEP_FRAMES <= frame &&
            (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && vc_tab[i].frame + VC_KEEP_FRAMES <= frame &&
                    (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    e->frame = frame;
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc && gmem_buf) copy_buffer(cb, gmem_buf, e->buf, (uint32_t)nc, cp);
        else if (nc) {  // (copy mode: no heap buffer - the written pages go through the upload ring)
            uint64_t tot = 0, o = 0;
            for (int k = 0; k < nc; k++) tot += cp[k].size;
            VkSpan sp = vk_transient(tot, 256);
            for (int k = 0; k < nc; k++) {
                memcpy((uint8_t *)sp.ptr + o, (const void *)(uintptr_t)(HEAP_BASE + cp[k].srcOffset), cp[k].size);
                cp[k].srcOffset = sp.off + o;
                o += cp[k].size;
            }
            copy_buffer(cb, sp.buf, e->buf, (uint32_t)nc, cp);
        }
        for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; LARECOMP_VK_COPY_VERTICES=1
// forces copies.
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
    if (copy || addr < HEAP_BASE) return false;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (atomic_load_explicit(&gcopy_mode, memory_order_relaxed) && !gmem_buf) return addr + size <= HEAP_BASE + HEAP_MAX && vcache_lookup(addr, size, buf, off);  // (else copied)
#endif
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (vcache_lookup(addr, size, buf, off)) return true;
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    return true;
}

static VkObjectCache compute_cache;  // (compute programs below)

static int compute_reset(void);  // (below compute_program)

// In-place reboot (device.c backend_reset; GPU idle): drain build workers first (so nothing reads HEAP_BASE across
// vkFreeMemory(gmem_mem), reads orphaned guest code, or writes stale .smeta entries across reset), then drop what
// is keyed by guest addresses (programs by code address, their pipelines, compute programs, shared copies) and the
// heap import.
void vk_exec_reset(void) {
    jobs_drain();
#if defined(__ANDROID__) || defined(__OHOS__)
    prewarm_reset();
    cw_reset();
    vk_warm_budget_reset(&warm_budget);
    warm_budget_fps_frame = ~0ull;
#endif
    vk_shader_build_report("reboot");
    int np = 0, ng = 0, kept = 0;
    for (size_t i = 0; i < prog_cache.capacity; i++) {
        Prog *p = prog_cache.entries[i].object;
        if (p) p->evict = atomic_load(&p->state) != 0;
    }
    for (size_t i = 0; i < pipe_cache.capacity; i++) {
        Pipe *pp = pipe_cache.entries[i].object;
        if (!pp) continue;
        if (atomic_load(&pp->state) == 0 && !pp->evicted) { pp->k.prog->evict = 2; kept++; continue; }
        pipe_free(pp);
        ng++;
    }
    for (size_t i = 0; i < prog_cache.capacity; i++) {
        Prog *p = prog_cache.entries[i].object;
        if (!p) continue;
        if (p->evict == 1) { prog_free(p); np++; }
        else kept++;
    }
    last_prog = NULL, last_pipeline = NULL;
    free(prog_cache.entries);
    prog_cache = (VkObjectCache){0};
    free(pipe_cache.entries);
    pipe_cache = (VkObjectCache){0};
    atomic_store(&program_keys, 0);
    atomic_store(&pipeline_keys, 0);
    int nc = compute_reset();
    LOG("[vk] reboot: %d programs, %d pipelines and %d compute programs freed (%d kept)\n", np, ng, nc, kept);
    guest_copy_flush();
    pending_upd_reset();
    ds_obj_epoch++;
    if (gmem_buf) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    gmem_size = gmem_tried = 0;
    g_inplace_copy = -1;  // (the next boot reads the setting again: resolve_feedback)
    cbpatch_dedupe_reset(&g_cbpatch_dedupe);
#if defined(__ANDROID__) || defined(__OHOS__)
    gwin_mode = false;
    gfast_win = (VkDescriptorBufferInfo){0};
    atomic_store_explicit(&cbwin_env, -2, memory_order_relaxed);
    atomic_store_explicit(&cbwin_on_cache, -1, memory_order_relaxed);
    atomic_store_explicit(&cbwin_snap_env, -1, memory_order_relaxed);
    atomic_store_explicit(&cbwin_retire_armed, false, memory_order_release);
    gmem_placed = false;
    gcopy_mode = !g_vk.host_import && !getenv("LARECOMP_VK_NO_GCOPY");  // (until the next heap is placed: vk_heap_place)
    atomic_store_explicit(&cbwin_on_cache, -1, memory_order_relaxed);
    gres_reset();  // (the arena's resident ranges: keyed by the old heap's addresses)
#endif
    pthread_mutex_lock(&wb_lock);
    for (int i = 0; i < WB_SLOTS; i++) wb_ent[i].busy = false;
    pthread_mutex_unlock(&wb_lock);
    pthread_mutex_lock(&cq_lock);
    for (int i = 0; i < SUBS; i++) { cq[i].n = 0; cq[i].ts = false; }
    pthread_mutex_unlock(&cq_lock);
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    dchain = false;
    dchain_after = false;
    dchain_cb = VK_NULL_HANDLE;
    dchain_env = -1;
    st_defaults();
}

_Static_assert(offsetof(ShaderKey, soft_linear_rep_v) - offsetof(ShaderKey, soft_linear) == 3 * sizeof(uint64_t),
               "ShaderKey soft_linear fields must remain contiguous");

static void stage_fill_soft_linear(int stage, const ShaderInfo *si, ShaderKey *k) {
    k->soft_linear = k->soft_linear_mip = k->soft_linear_rep_u = k->soft_linear_rep_v = 0;
    if (!vk_any_format_no_linear() || !si || !si->ntex || !st.tpool || !st.spool) return;
    for (int i = 0; i < si->ntex && i < 64; i++) {
        const ShaderTexture *t_ = &si->tex[i];
        if (!t_->sampled || t_->shadow || t_->is_image ||
            (t_->type != TEXTYPE_2D && t_->type != TEXTYPE_2D_ARRAY))
            continue;
        uint64_t h = shader_texture_handle(stage, t_);
        if (!h) continue;
        uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
        if (tic >= (uint32_t)st.tpool->count || tsc >= (uint32_t)st.spool->count) continue;
        const NvnSamplerDesc *sd = &((const NvnSamplerDesc *)st.spool->entries)[tsc];
        if (!(sd->mag_filter == 1 || sd->min_filter == 1 || sd->min_filter == 3 || sd->min_filter == 5)) continue;
        uint32_t wu = sd->wrap[0], wv = sd->wrap[1];
        // Emulate CLAMP/CLAMP_TO_EDGE (0, 7) and REPEAT (1); skip MIRROR* and CLAMP_TO_BORDER.
        if ((wu != 0 && wu != 1 && wu != 7) || (wv != 0 && wv != 1 && wv != 7)) continue;
        const NvnTexEntry *te = &((const NvnTexEntry *)st.tpool->entries)[tic];
        if (!te->tex) continue;
        NvnTexture *rt = naliases ? alias_read(te->tex) : te->tex;
        VkFormat tfmt = vk_sampled_format(rt, &te->view, te->has_view);
        if (tfmt == VK_FORMAT_UNDEFINED || vk_format_is_int(tfmt) || vk_format_filters_linear(tfmt)) continue;
        uint64_t bit = 1ULL << i;
        k->soft_linear |= bit;
        if (sd->min_filter > 1) k->soft_linear_mip |= bit;
        if (wu == 1) k->soft_linear_rep_u |= bit;
        if (wv == 1) k->soft_linear_rep_v |= bit;
    }
}

// C4: exact memo of a texture entry's view hash (the same view struct repeats across draws of a material).
static uint64_t tex_view_hash(const NvnTexEntry *e) {
    if (!e->has_view) return 0;
    enum { TVH_SLOTS = 512 };
    static struct { const NvnTexEntry *e; NvnTextureView v; uint64_t h; } c[TVH_SLOTS];
    uint32_t s = (uint32_t)(((uintptr_t)e >> 4) & (TVH_SLOTS - 1));
    if (c[s].e != e || memcmp(&c[s].v, &e->view, sizeof e->view) != 0) {
        c[s].e = e;
        c[s].v = e->view;
        c[s].h = hash_words(0, &e->view, sizeof e->view);
    }
    return c[s].h;
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    if (cpu_probe_on()) cp.tex_calls++;
    ShaderTexture *st_ = &si->tex[i];
    uint64_t h = shader_texture_handle(stage, st_);
    extern uint32_t vk_view_gen;
    extern uint64_t vk_frame_counter(void);
    // (Batch 2) view/tfmt hit: repeated draws with the same ShaderTexture slot + handle + view struct reuse the
    // resolved view and format without tex_view_hash/vk_view/vk_sampled_format. Sampler and scale are still resolved
    // fresh (sampler descriptors and TexBackend::sx/sy can change between draws).
    static struct {
        uintptr_t si; int i, stage; uint64_t h, frame; uint32_t gen;
        const void *tpool, *spool; NvnTexture *tex; uint8_t type, shadow, has_view;
        NvnTextureView view; VkImageView v; VkFormat tfmt;
    } tcache[2048];
    static int tex_fast = -1;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    VkFormat tfmt = VK_FORMAT_UNDEFINED;
    int tc_slot = -1, tc_hit = 0;
    NvnTexture *tc_tex = NULL;
    if (tex_fast < 0) {
        const char *e = getenv("LARECOMP_TEX_FAST");
        tex_fast = !(e && *e && atoi(e) == 0);  // (baseline: on by default; =0 turns it off)
        if (tex_fast) LOG("[vk] fast texture_info view memo: LARECOMP_TEX_FAST\n");
    }
    if (tex_fast && h && st.tpool && naliases == 0 && nfeedback == 0) {
        if (tic < (uint32_t)st.tpool->count) {
            NvnTexEntry *fe = &((NvnTexEntry *)st.tpool->entries)[tic];
            if (fe->tex && !(scene_up.t == fe->tex && stage == 1)) {
                uint64_t frame = vk_frame_counter();
                uint32_t ms = (uint32_t)((((uintptr_t)si >> 4) * 5u ^ (uint32_t)i * 131u ^ (uint32_t)stage * 17u) & 2047u);
                if (tcache[ms].si == (uintptr_t)si && tcache[ms].i == i && tcache[ms].stage == stage && tcache[ms].h == h &&
                    tcache[ms].frame == frame && tcache[ms].gen == vk_view_gen && tcache[ms].tpool == st.tpool &&
                    tcache[ms].spool == st.spool && tcache[ms].tex == fe->tex && tcache[ms].type == (uint8_t)st_->type &&
                    tcache[ms].shadow == (uint8_t)st_->shadow && tcache[ms].has_view == (uint8_t)fe->has_view &&
                    (!fe->has_view || !memcmp(&tcache[ms].view, &fe->view, sizeof fe->view))) {
                    view = tcache[ms].v;
                    tfmt = tcache[ms].tfmt;
                    tc_hit = 1;
                    tc_tex = fe->tex;
                    if (cpu_probe_on()) cp.tex_tc_hits++;
                } else {
                    tc_slot = (int)ms;
                    if (cpu_probe_on()) cp.tex_tc_miss++;
                }
            }
        }
    }
    if (!tc_hit && h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (e->tex) {
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkFormat tfmt; VkImageView view; } memo[1024];
            uint64_t vh = nomemo ? 0 : tex_view_hash(e), frame = vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)e->tex >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && memo[ms].tex == e->tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
                tfmt = memo[ms].tfmt;
                if (cpu_probe_on()) cp.tex_memo_hits++;
            } else {
                if (cpu_probe_on()) cp.tex_memo_miss++;
                NvnTexture *rt = naliases ? alias_read(e->tex) : e->tex;
                view = vk_view(rt, &e->view, e->has_view, false, st_->type);
                tfmt = rt && rt->backend ? vk_sampled_format(rt, &e->view, e->has_view) : VK_FORMAT_UNDEFINED;
                memo[ms].tex = e->tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].tfmt = tfmt; memo[ms].view = view;
            }
            renderer_texture_scale(e->tex, &sc[0], &sc[1]);
            if (e->tex == scene_up.t && stage == 1) { view = scene_up_view(e); sc[0] = scene_up.sx; sc[1] = scene_up.sy; }
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && is_attachment_entry(e) && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = feedback_view[k];
                    TexBackend *sn = feedback_snap[k];
                    if (sn && (st_->type == TEXTYPE_2D_ARRAY || sn->layers > 1 || sn->levels > 1)) {
                        // (the entry's own levels / layers, as vk_view takes them, over the full copy)
                        const NvnTextureView *v = e->has_view ? &e->view : NULL;
                        uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0, ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
                        if (lv0 >= sn->levels) lv0 = sn->levels - 1;
                        if (ly0 >= sn->layers) ly0 = sn->layers - 1;
                        uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : sn->levels - lv0;
                        uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : sn->layers - ly0;
                        if (lv0 + nlv > sn->levels) nlv = sn->levels - lv0;
                        if (ly0 + nly > sn->layers) nly = sn->layers - ly0;
                        static const VkComponentMapping idm = {0};
                        VkImageAspectFlags sa2 = sn->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sn->aspect;
                        view = st_->type == TEXTYPE_2D_ARRAY
                             ? vk_image_view(sn, VK_IMAGE_VIEW_TYPE_2D_ARRAY, sn->format, lv0, nlv, ly0, nly, idm, sa2)
                             : vk_image_view(sn, VK_IMAGE_VIEW_TYPE_2D, sn->format, lv0, nlv, ly0, 1, idm, sa2);
                    } else if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);
                }
        }
    } else if (tc_hit) {
        renderer_texture_scale(tc_tex, &sc[0], &sc[1]);
        wh[0] = tc_tex->width; wh[1] = tc_tex->height;
    }    if (h && st.spool && tsc < (uint32_t)st.spool->count) {
        NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
        smp = st_->shadow ? vk_sampler(sd) : vk_sampler_plain(sd);
    }
    {   // (diagnosis) LARECOMP_VS_NEAREST=1: the vertex stage's textures through a nearest, clamped sampler - the terrain
        // reads its heights there, and a seam between two tiles that closes with it comes from the filtering
        static int nearest = -1;
        static VkSampler ns;
        if (nearest < 0) nearest = getenv("LARECOMP_VS_NEAREST") != NULL;
        if (nearest && stage == 0 && !st_->shadow) {
            if (!ns) {
                VkSamplerCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                                          .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                          .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                          .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                          .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 16};
                vkCreateSampler(g_vk.dev, &ci, NULL, &ns);
            }
            smp = ns;
        }
    }
    if (smp && tfmt != VK_FORMAT_UNDEFINED && h && st.spool && tsc < (uint32_t)st.spool->count) {
        // (a format the GPU doesn't filter linearly: the sampler's nearest twin - textures.c vk_format_filters_linear)
        if (!vk_format_filters_linear(tfmt))
            smp = vk_sampler_nearest(&((NvnSamplerDesc *)st.spool->entries)[tsc], st_->shadow);
    }
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
    if (tc_slot >= 0) {
        uint32_t tic0 = h & 0xFFFFF;
        NvnTexEntry *fe = &((NvnTexEntry *)st.tpool->entries)[tic0];
        tcache[tc_slot].si = (uintptr_t)si; tcache[tc_slot].i = i; tcache[tc_slot].stage = stage;
        tcache[tc_slot].h = h; tcache[tc_slot].frame = vk_frame_counter(); tcache[tc_slot].gen = vk_view_gen;
        tcache[tc_slot].tpool = st.tpool; tcache[tc_slot].spool = st.spool;
        tcache[tc_slot].tex = fe->tex; tcache[tc_slot].type = (uint8_t)st_->type; tcache[tc_slot].shadow = (uint8_t)st_->shadow;
        tcache[tc_slot].has_view = (uint8_t)fe->has_view;
        if (fe->has_view) memcpy(&tcache[tc_slot].view, &fe->view, sizeof fe->view);
        tcache[tc_slot].v = view; tcache[tc_slot].tfmt = tfmt;
    }
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

static bool is_ubo(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; }

#if defined(__ANDROID__) || defined(__OHOS__)
typedef union { VkDescriptorBufferInfo b; VkDescriptorImageInfo i; } StageVal;
#define DS_SET_SLOTS 32768  // C1: was 4096 direct-mapped (collision misses); runtime size via LARECOMP_DS_SET_SLOTS
static struct { uint64_t seq, h1, h2; VkDescriptorSet ds; } ds_set_cache[DS_SET_SLOTS];
static struct { uint64_t seq, ver; uint32_t active; VkSpan span; } cbp_span_cache[2];

// (Batch 1) Cross-submission descriptor cache. With stable per-slot transient offsets (arena) the same draw in a later
// cycle hashes to the same (layout, h1, h2), so its descriptor set can be reused instead of allocating + updating one
// (the driver's writes cost ~0.2 ms per set on Maleoon). Entries stay alive in a persistent pool; the key includes
// vk_view_gen and ds_obj_epoch, bumped when any view / transient chunk / heap buffer may be destroyed.
// (Batch 7 LARECOMP_DSP_MAX) Runtime persistent descriptor-set capacity (default 8192; up to 32768) to let all eight
// arena slots' descriptor states coexist instead of filling the pool after about one second.
#define DS_PERSIST_SLOTS 8192
#define DS_PERSIST_SLOTS_MAX 32768
#define DS_PERSIST_MAX_SETS 8192
#define DS_PERSIST_POOLS 3
typedef struct { uint64_t h1, h2; uint32_t vgen, bepoch; VkDescriptorSetLayout layout; VkDescriptorSet ds; } DsPersistEnt;
static DsPersistEnt ds_persist[DS_PERSIST_SLOTS_MAX];
typedef struct { VkDescriptorPool pool; uint64_t retire_seq; int sets, inited; } DsPool;
static DsPool ds_pools[DS_PERSIST_POOLS];
static int ds_persist_on_env = -1, ds_gen_init;
static int ds_cap_env;
static int ds_persist_cap(void) {
    if (!ds_cap_env) {
        const char *e = getenv("LARECOMP_DSP_MAX");
        int n = e && *e ? atoi(e) : DS_PERSIST_MAX_SETS;
        if (n != 16384 && n != 32768) n = DS_PERSIST_MAX_SETS;
        ds_cap_env = n;
        if (n != DS_PERSIST_MAX_SETS) LOG("[dsp] persistent capacity %d sets (LARECOMP_DSP_MAX)\n", n);
    }
    return ds_cap_env;
}
static uint32_t ds_gen_vgen, ds_gen_epoch;
static int ds_persist_on(void) {
    if (ds_persist_on_env < 0) {
        const char *e = getenv("LARECOMP_DS_PERSIST");
        ds_persist_on_env = !(e && *e && atoi(e) == 0);
        LOG("[vk] cross-submission descriptor cache: %s (LARECOMP_DS_PERSIST)\n", ds_persist_on_env ? "on" : "off");
    }
    return ds_persist_on_env;
}
static uint32_t ds_persist_slot(uint64_t h1, uint64_t h2) {
    uint64_t x = h1 ^ (h1 >> 32) ^ (h2 >> 7) ^ (h2 << 9);
    return (uint32_t)(x & (uint32_t)(ds_persist_cap() - 1));
}
static int dsp_assoc_on(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("LARECOMP_DSP_ASSOC"); m = e && *e && atoi(e) != 0; }
    return m;
}
static uint8_t ds_persist_rr[DS_PERSIST_SLOTS_MAX / 4];
static int ds_persist_pool_make(int i) {
    DsPool *p = &ds_pools[i];
    int cap = ds_persist_cap(), f = cap / DS_PERSIST_MAX_SETS;
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 131072u * f}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16384u * f},
                                    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 262144u * f},
                                    {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096u * f}, {VK_DESCRIPTOR_TYPE_SAMPLER, 4096u * f},
                                    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 65536u * f},
                                    {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 8192u * f},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4096u * f}};
    VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = (uint32_t)cap,
                                     .poolSizeCount = 8, .pPoolSizes = sizes};
    if (vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &p->pool) != VK_SUCCESS) { p->inited = 0; return 0; }
    p->inited = 1; p->sets = 0; p->retire_seq = 0;
    return 1;
}
// Two-hit admission: one-off states (loading, menus) must not fill the pool before a stable state repeats.
#define DS_SEEN_SLOTS 16384
typedef struct { uint64_t h1, h2; uint32_t vgen, bepoch; VkDescriptorSetLayout layout; } DsSeenEnt;
static DsSeenEnt ds_seen[DS_SEEN_SLOTS];
// Returns 1 when a persistent pool is active for the current (vk_view_gen, ds_obj_epoch) generation, 0 to pause caching.
static int ds_rotate_mode(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("LARECOMP_DSP_ROTATE"); m = e && *e && atoi(e) != 0; }
    return m;
}
static uint64_t ds_full_wait_seq;
static uint64_t ds_rotate_count;
static int ds_persist_ready(void) {
    if (!ds_persist_on()) return 0;
    uint32_t vg = vk_view_gen, be = ds_obj_epoch;
    if (!ds_gen_init) { ds_gen_init = 1; ds_gen_vgen = vg; ds_gen_epoch = be; }
    if (vg != ds_gen_vgen || be != ds_gen_epoch) {
        if (ds_pool_cur >= 0) { ds_pools[ds_pool_cur].retire_seq = submit_seq + 1; ds_pool_cur = -1; }
        ds_gen_vgen = vg; ds_gen_epoch = be;
        memset(ds_persist, 0, sizeof ds_persist);
        memset(ds_seen, 0, sizeof ds_seen);
        ds_full_wait_seq = 0;
    }
    // (Batch 5) When the persistent pool is full (or the driver refused an allocation) the old code stopped
    // admitting for good: every new descriptor state was then allocated/updated on each frame. Rotate after the
    // submission that was being recorded when it filled has gone out, clearing the table and reusing a retired pool.
    if (ds_rotate_mode() && ds_persist_full && ds_pool_cur >= 0) {
        if (!ds_full_wait_seq) ds_full_wait_seq = submit_seq ? submit_seq : 1;
        if (submit_seq > ds_full_wait_seq) {
            ds_pools[ds_pool_cur].retire_seq = submit_seq + 1;
            ds_pool_cur = -1;
            memset(ds_persist, 0, sizeof ds_persist);
            memset(ds_seen, 0, sizeof ds_seen);
            ds_persist_full = 0;
            ds_full_wait_seq = 0;
            ds_rotate_count++;
            static int nlog;
            if (nlog++ < 8) LOG("[dsp] rotate #%llu at submit_seq %llu (full)\n", (unsigned long long)ds_rotate_count, (unsigned long long)submit_seq);
        }
    }
    if (ds_pool_cur < 0) {
        uint64_t done = vk_completed_seq();
        for (int i = 0; i < DS_PERSIST_POOLS; i++) {
            DsPool *p = &ds_pools[i];
            if (p->inited && p->retire_seq > done) continue;  // (its sets may still be in submitted work)
            if (p->inited) {
                if (vkResetDescriptorPool(g_vk.dev, p->pool, 0) != VK_SUCCESS) continue;
                p->sets = 0;
            } else if (!ds_persist_pool_make(i)) continue;
            ds_pool_cur = i;
            ds_persist_sets = p->sets;
            ds_persist_full = 0;
            break;
        }
    }
    return ds_pool_cur >= 0;
}
static VkDescriptorSet ds_persist_get(VkDescriptorSetLayout layout, uint64_t h1, uint64_t h2) {
    if (!ds_persist_ready()) { prof_ds_persist_misses++; return VK_NULL_HANDLE; }
    DsPersistEnt *e = &ds_persist[ds_persist_slot(h1, h2)];
    if (dsp_assoc_on()) {
        uint32_t base = ds_persist_slot(h1, h2) & (uint32_t)(ds_persist_cap() / 4 - 1);
        for (int w = 0; w < 4; w++) {
            e = &ds_persist[base * 4 + (uint32_t)w];
            if (e->ds && e->layout == layout && e->h1 == h1 && e->h2 == h2) {
                if (e->vgen == ds_gen_vgen && e->bepoch == ds_gen_epoch) {
                    prof_ds_persist_hits++;
                    return e->ds;
                }
                prof_dsp_stale++;
                prof_ds_persist_misses++;
                return VK_NULL_HANDLE;
            }
        }
        prof_dsp_other++;
        prof_ds_persist_misses++;
        return VK_NULL_HANDLE;
    }
    if (e->ds && e->layout == layout && e->h1 == h1 && e->h2 == h2) {
        if (e->vgen == ds_gen_vgen && e->bepoch == ds_gen_epoch) {
            prof_ds_persist_hits++;
            return e->ds;
        }
        prof_dsp_stale++;
    } else {
        prof_dsp_other++;
    }
    prof_ds_persist_misses++;
    return VK_NULL_HANDLE;
}
// Two-hit admission: one-off states (loading, menus) must not fill the pool before a stable state repeats.
static int ds_persist_admit(VkDescriptorSetLayout layout, uint64_t h1, uint64_t h2) {
    if (!ds_persist_ready()) return 0;
    DsPool *p = &ds_pools[ds_pool_cur];
    if (p->sets >= ds_persist_cap()) return 0;
    uint64_t x = h1 ^ (h1 >> 32) ^ (h2 >> 3) ^ (h2 << 11);
    DsSeenEnt *s = &ds_seen[x & (DS_SEEN_SLOTS - 1)];
    if (s->layout == layout && s->h1 == h1 && s->h2 == h2 && s->vgen == ds_gen_vgen && s->bepoch == ds_gen_epoch) {
        s->layout = VK_NULL_HANDLE;
        return 1;
    }
    s->h1 = h1; s->h2 = h2; s->vgen = ds_gen_vgen; s->bepoch = ds_gen_epoch; s->layout = layout;
    return 0;
}
static VkDescriptorSet ds_persist_alloc(VkDescriptorSetLayout layout) {
    if (!ds_persist_ready()) return VK_NULL_HANDLE;
    DsPool *p = &ds_pools[ds_pool_cur];
    int cap = ds_persist_cap();
    if (p->sets >= cap) { ds_persist_full = 1; return VK_NULL_HANDLE; }
    VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                      .descriptorPool = p->pool, .descriptorSetCount = 1, .pSetLayouts = &layout};
    VkDescriptorSet ds;
    if (vkAllocateDescriptorSets(g_vk.dev, &ai, &ds) != VK_SUCCESS) { ds_persist_full = 1; return VK_NULL_HANDLE; }
    p->sets++;
    ds_persist_sets = p->sets;
    if (p->sets >= cap) ds_persist_full = 1;
    prof_ds_persist_allocs++;
    prof_alloc_calls++; prof_alloc_sets++;
    return ds;
}
static void ds_persist_put(VkDescriptorSetLayout layout, uint64_t h1, uint64_t h2, VkDescriptorSet ds) {
    DsPersistEnt *e = &ds_persist[ds_persist_slot(h1, h2)];
    if (dsp_assoc_on()) {
        uint32_t base = ds_persist_slot(h1, h2) & (uint32_t)(ds_persist_cap() / 4 - 1);
        DsPersistEnt *pick = NULL;
        for (int w = 0; w < 4; w++) {
            DsPersistEnt *q = &ds_persist[base * 4 + (uint32_t)w];
            if (!q->ds) { pick = q; break; }
            if (q->ds == ds) { pick = q; break; }
        }
        if (!pick) { pick = &ds_persist[base * 4 + (ds_persist_rr[base]++ & 3)]; }
        e = pick;
    }
    e->h1 = h1; e->h2 = h2; e->vgen = ds_gen_vgen; e->bepoch = ds_gen_epoch; e->layout = layout; e->ds = ds;
}

// b295: public wrappers so the MLN emission layer can reuse the cross-submission descriptor cache (it hashes its
// descriptor writes by content; with per-submission transient arenas stable frames reproduce the same spans).
int vk_ds_persist_available(void) { return ds_persist_on(); }
VkDescriptorSet vk_ds_persist_lookup(VkDescriptorSetLayout layout, uint64_t h1, uint64_t h2) {
    return ds_persist_get(layout, h1, h2);
}
int vk_ds_persist_admit(VkDescriptorSetLayout layout, uint64_t h1, uint64_t h2) {
    return ds_persist_admit(layout, h1, h2);
}
VkDescriptorSet vk_ds_persist_alloc(VkDescriptorSetLayout layout) { return ds_persist_alloc(layout); }
void vk_ds_persist_store(VkDescriptorSetLayout layout, uint64_t h1, uint64_t h2, VkDescriptorSet ds) {
    ds_persist_put(layout, h1, h2, ds);
}

static inline bool ds_is_img(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

// Deferred descriptor writes: stage_set_miss queues its VkWriteDescriptorSet + value copies here and the whole queue is
// flushed once just before vkQueueSubmit2 (LARECOMP_VK_DEFER_UPD=0: immediate writes, for A/B).
#define PEND_UPD_CAP 4096
#define PEND_UPD_CHUNK 1024  // C1: bigger vkUpdateDescriptorSets batches (fewer driver calls per flush)
typedef struct { VkWriteDescriptorSet w; StageVal v; } PendUpd;
static PendUpd pend_upd[PEND_UPD_CAP];
static VkWriteDescriptorSet pend_upd_wq[PEND_UPD_CHUNK];
static int pend_upd_n;
static int deferred_upd_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_DEFER_UPD");
        on = !(e && *e && atoi(e) == 0);
    }
    return on;
}
// (Batch 7 LARECOMP_UPD_WORKER) Run deferred vkUpdateDescriptorSets batches on one worker thread while the render
// thread keeps recording the frame. Batching starts at UPDW_BATCH descriptors instead of one giant flush at submit.
// The worker only touches descriptor sets allocated for the pending submission; pending_upd_drain() joins it before
// vkQueueSubmit. Descriptor pool allocation stays on the render thread.
#define UPDW_JOB_SLOTS 8
#define UPDW_JOB_MAX 512
#define UPDW_BATCH 256
typedef struct { int n; PendUpd items[UPDW_JOB_MAX]; } UpdJob;
static UpdJob updw_jobs[UPDW_JOB_SLOTS];
static uint32_t updw_head, updw_tail;
static int updw_env = -1, updw_init, updw_ok;
static pthread_t updw_thread;
static pthread_mutex_t updw_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t updw_cv = PTHREAD_COND_INITIALIZER, updw_done_cv = PTHREAD_COND_INITIALIZER;
static void *upd_worker_fn(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&updw_m);
        while (updw_tail == updw_head) pthread_cond_wait(&updw_cv, &updw_m);
        uint32_t idx = updw_tail % UPDW_JOB_SLOTS;
        int n = updw_jobs[idx].n;
        pthread_mutex_unlock(&updw_m);
        // Build writes on the worker's stack; the job slot stays owned until tail advances.
        VkWriteDescriptorSet wq[UPDW_JOB_MAX];
        for (int i = 0; i < n; i++) {
            UpdJob *j = &updw_jobs[idx];
            VkWriteDescriptorSet *w = &wq[i];
            *w = j->items[i].w;
            if (ds_is_img(w->descriptorType)) w->pImageInfo = &j->items[i].v.i, w->pBufferInfo = NULL;
            else w->pBufferInfo = &j->items[i].v.b, w->pImageInfo = NULL;
        }
        for (int off = 0; off < n; off += PEND_UPD_CHUNK) {
            int cnt = n - off < PEND_UPD_CHUNK ? n - off : PEND_UPD_CHUNK;
            vkUpdateDescriptorSets(g_vk.dev, (uint32_t)cnt, wq + off, 0, NULL);
        }
        pthread_mutex_lock(&updw_m);
        updw_tail++;
        pthread_cond_broadcast(&updw_done_cv);
        pthread_mutex_unlock(&updw_m);
    }
    return NULL;
}
static int upd_worker_ready(void) {
    if (updw_env < 0) {
        const char *e = getenv("LARECOMP_UPD_WORKER");
        updw_env = e && *e && atoi(e) != 0;
        if (updw_env) LOG("[vk] descriptor update worker enabled (LARECOMP_UPD_WORKER)\n");
    }
    if (!updw_env) return 0;
    if (!updw_init) {
        updw_init = 1;
        if (pthread_create(&updw_thread, NULL, upd_worker_fn, NULL) == 0) { pthread_detach(updw_thread); updw_ok = 1; }
        else updw_ok = 0;
    }
    return updw_ok;
}
static void pending_upd_drain(void) {
    if (!updw_ok) return;
    pthread_mutex_lock(&updw_m);
    while (updw_tail != updw_head) pthread_cond_wait(&updw_done_cv, &updw_m);
    pthread_mutex_unlock(&updw_m);
}
static void pending_upd_flush_async(void) {
    int off = 0;
    while (off < pend_upd_n) {
        int cnt = pend_upd_n - off < UPDW_JOB_MAX ? pend_upd_n - off : UPDW_JOB_MAX;
        pthread_mutex_lock(&updw_m);
        while (updw_head - updw_tail >= UPDW_JOB_SLOTS) pthread_cond_wait(&updw_done_cv, &updw_m);
        UpdJob *j = &updw_jobs[updw_head % UPDW_JOB_SLOTS];
        j->n = cnt;
        memcpy(j->items, &pend_upd[off], (size_t)cnt * sizeof(PendUpd));
        updw_head++;
        pthread_cond_signal(&updw_cv);
        pthread_mutex_unlock(&updw_m);
        off += cnt;
    }
    pend_upd_n = 0;
}
static void pending_upd_flush(void) {
    if (!pend_upd_n) return;
    if (upd_worker_ready()) { pending_upd_flush_async(); return; }
    uint64_t t0 = prof > 0 ? plat_now_ns() : 0;
    for (int off = 0; off < pend_upd_n; off += PEND_UPD_CHUNK) {
        int cnt = pend_upd_n - off < PEND_UPD_CHUNK ? pend_upd_n - off : PEND_UPD_CHUNK;
        for (int i = 0; i < cnt; i++) {
            VkWriteDescriptorSet *w = &pend_upd_wq[i];
            *w = pend_upd[off + i].w;
            if (ds_is_img(w->descriptorType)) w->pImageInfo = &pend_upd[off + i].v.i, w->pBufferInfo = NULL;
            else w->pBufferInfo = &pend_upd[off + i].v.b, w->pImageInfo = NULL;
        }
        vkUpdateDescriptorSets(g_vk.dev, (uint32_t)cnt, pend_upd_wq, 0, NULL);
    }
    if (prof > 0) prof_set_upd += plat_now_ns() - t0;
    pend_upd_n = 0;
}
static void pending_upd_reset(void) { pending_upd_drain(); pend_upd_n = 0; }

__attribute__((noinline)) static VkDescriptorSet stage_set_miss(VkDescriptorSetLayout layout, const Prog *p,
                                                                const DescriptorPlan *plan, const StageVal *val, int n,
                                                                uint64_t seq, uint64_t h1, uint64_t h2, uint32_t slot) {
    prof_set_miss++;
    uint64_t tw_ = prof > 0 ? plat_now_ns() : 0;
    uint64_t ta_ = prof > 0 ? plat_now_ns() : 0;
    bool persist = ds_persist_on() && ds_persist_admit(layout, h1, h2);
    VkDescriptorSet ds = persist ? ds_persist_alloc(layout) : VK_NULL_HANDLE;
    if (!ds) persist = false, ds = vk_alloc_set(layout);
    if (prof > 0) prof_set_alloc += plat_now_ns() - ta_;
    VkWriteDescriptorSet w[MAX_BIND];
    int k = 0;
    for (int i = 0; i < plan->nregular; i++, k++) {
        const BindSpec *b = &plan->regular[i];
        w[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = (VkDescriptorType)b->type};
        if (b->kind == 0) w[k].pImageInfo = &val[k].i;
        else w[k].pBufferInfo = &val[k].b;
    }
    for (int i = 0; i < plan->ndeferred; i++, k++) {
        const BindSpec *b = &plan->deferred[i];
        w[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = (VkDescriptorType)b->type, .pBufferInfo = &val[k].b};
    }
    if (n) {
        uint64_t tu_ = prof > 0 ? plat_now_ns() : 0;
        if (deferred_upd_on()) {
            for (int i = 0; i < n; i++) {
                if (pend_upd_n >= (upd_worker_ready() ? UPDW_BATCH : PEND_UPD_CAP)) pending_upd_flush();
                PendUpd *pw = &pend_upd[pend_upd_n++];
                pw->w = w[i];
                pw->w.pImageInfo = NULL, pw->w.pBufferInfo = NULL;
                pw->v = val[i];
            }
        } else {
            vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
        }
        if (prof > 0) prof_set_upd += plat_now_ns() - tu_;
    }
    if (prof > 0) prof_dsw += plat_now_ns() - tw_;
    ds_set_cache[slot].seq = seq, ds_set_cache[slot].h1 = h1, ds_set_cache[slot].h2 = h2, ds_set_cache[slot].ds = ds;
    if (persist) ds_persist_put(layout, h1, h2, ds);
    return ds;
}

// Fast stage_set (default on Android; LARECOMP_VK_FAST_SET=0 disables, LARECOMP_AB=<frames>:fastset alternates): uses
// DescriptorPlan, hashes descriptors inline without filling the 6 KB VkWriteDescriptorSet[MAX_BIND] array on the ~88%
// cache-hit path, and builds VkWriteDescriptorSet only in the noinline stage_set_miss helper.
// (B1) Shared r-scale table span: used by the full path and by raw-memo hits (deferred dynamic offset refresh).
static VkSpan rscale_span_for(int sg, ShaderInfo *si, const float *rscale_row0) {
    static struct { uint64_t seq; uint32_t gen; int nt; float r0[4], mw; VkSpan span; } rl[2];
    int nt = si->ntex < 64 ? si->ntex : 64;
    float r0[4] = {1, 1, 0, 0};
    if (rscale_row0) memcpy(r0, rscale_row0, 16);
    uint64_t rseq = vk_pending_seq();
    uint32_t rgen = tex_sc_gen[sg];
    if (AB("rscache") != 0 && rl[sg].seq == rseq && rl[sg].nt == nt && rl[sg].gen == rgen && rl[sg].mw == g_mirror_w &&
        !memcmp(rl[sg].r0, r0, sizeof r0)) {
        return rl[sg].span;
    }
    float rs[66][4];
    memset(rs, 0, sizeof rs);
    rs[0][0] = rs[0][1] = 1;
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w;
    for (int t = 0; t < nt; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
    VkSpan rspan = copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256);
    rl[sg].seq = rseq, rl[sg].gen = rgen, rl[sg].nt = nt, rl[sg].mw = g_mirror_w, rl[sg].span = rspan;
    memcpy(rl[sg].r0, r0, sizeof r0);
    return rspan;
}
static void stage_refresh_builtin_dyn(const DescriptorPlan *plan, int sg, ShaderInfo *si, const float *rscale_row0,
                                      const float tint[8], uint32_t *dyn, uint32_t nd) {
    if (!dyn || !nd) return;
    for (int k = 0; k < plan->ndyn && (uint32_t)k < nd; k++) {
        uint8_t id = plan->dyn_id[k];
        if (id == 18) dyn[k] = (uint32_t)ubo_span(rscale_span_for(sg, si, rscale_row0), 66 * 16).offset;
        else if (id == 19) {
            float zero[8] = {0};
            dyn[k] = (uint32_t)ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32).offset;
        }
    }
}
static int desc_v2_verify_env = -1;
static int desc_v2_verify_on(void);
static StageVal v2_dbg_val[MAX_BIND], v1_dbg_val[MAX_BIND];
static int v2_dbg_n, v1_dbg_n;
static const DescriptorPlan *v2_dbg_plan, *v1_dbg_plan;
static uint64_t v2_dbg_h1, v2_dbg_h2, v1_dbg_h1, v1_dbg_h2;
static VkDescriptorSet stage_set_fast_full_v2(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                           const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                           const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, uint32_t *ndyn,
                                           uint64_t *out_h1, uint64_t *out_h2) {
    static int cache_off = -1;
    if (cache_off < 0) cache_off = getenv("LARECOMP_NO_SET_CACHE") != NULL;
    const DescriptorPlan *plan = &p->descriptor_plans[set];
    StageVal val[MAX_BIND];
    int n = 0, sg = stage == 1 ? 1 : 0;
    const int img_end = plan->nimg, ubo_end = plan->nimg + plan->nubo;
    uint64_t ts_ = prof > 0 ? plat_now_ns() : 0;
    int cp_on = cpu_probe_on();
    uint64_t cp_t0 = cp_on ? plat_now_ns() : 0;
    if (cp_on) {
        cp.set_calls[sg]++;
        cp.set_raw_checked[sg]++;
    }
    if (prof > 0) prof_set_calls[sg]++;
    if (ndyn) *ndyn = (uint32_t)plan->ndyn;
    uint64_t h1 = (uint64_t)(uintptr_t)layout * 0x9E3779B97F4A7C15ull ^ plan->meta_h1;
    uint64_t h2 = ((uint64_t)(uintptr_t)layout ^ 0xC2B2AE3D27D4EB4Full) ^ plan->meta_h2;
    h1 ^= h1 >> 29; h1 *= 0x100000001B3ull;
    h2 ^= h2 >> 33; h2 *= 0xFF51AFD7ED558CCDull;
    // (Batch 4) plan->regular is partitioned by kind: [images][uniform buffers][storage buffers].
    for (int i = 0; i < img_end; i++) {
        const BindSpec *b = &plan->regular[i];
        uint64_t cp_b0 = cp_on ? plat_now_ns() : 0;
        int ti = (int)b->ti;
        float sc[2]; uint32_t wh[2];
        if (ti < si->ntex && pre_ii && ti < 64) { val[n].i = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
        else if (ti < si->ntex) texture_info(stage, si, ti, &val[n].i, sc, wh);
        else { val[n].i = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
        if (ti < 64) tex_sc_store(sg, ti, sc[0], sc[1], wh[0], wh[1]);
        if (b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            VkImageView iv = VK_NULL_HANDLE;
            for (int k = 0; k < p->fetch_n; k++) if (p->fetch_slot[k] == ti) iv = pass_cview_vk[p->fetch_att[k] & 7];
            val[n].i = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv ? iv : vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
        }
        ds_mix_pair(&h1, &h2, (uintptr_t)val[n].i.sampler); ds_mix_pair(&h1, &h2, (uintptr_t)val[n].i.imageView);  // layout is always GENERAL
        if (cp_on) { cp.set_kind_calls[sg][0]++; cp.set_kind_ns[sg][0] += plat_now_ns() - cp_b0; }
        n++;
    }
    for (int i = img_end; i < ubo_end; i++) {
        const BindSpec *b = &plan->regular[i];
        uint64_t cp_b0 = cp_on ? plat_now_ns() : 0;
        uint64_t tc_ = prof > 0 ? plat_now_ns() : 0;
        val[n].b = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
        if (prof > 0) prof_cbuf += plat_now_ns() - tc_;
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            if (dyn && b->dyn_slot != 255) dyn[b->dyn_slot] = (uint32_t)val[n].b.offset;
            val[n].b.offset = 0;
        }
        ds_mix_pair(&h1, &h2, (uintptr_t)val[n].b.buffer); ds_mix_pair(&h1, &h2, val[n].b.offset); ds_mix_pair(&h1, &h2, val[n].b.range);
        if (cp_on) { cp.set_kind_calls[sg][1]++; cp.set_kind_ns[sg][1] += plat_now_ns() - cp_b0; }
        n++;
    }
    for (int i = ubo_end; i < plan->nregular; i++) {
        const BindSpec *b = &plan->regular[i];
        uint64_t cp_b0 = cp_on ? plat_now_ns() : 0;
        if (b->binding == GMISS_BUFFER_INDEX) val[n].b = gmiss_info();
        else if (b->binding == RT_CAP_BUF_BINDING &&
                 ohos_rt_render_cap_buffer_info(&val[n].b.buffer, (uint64_t *)&val[n].b.offset, (uint64_t *)&val[n].b.range))
            ;  // RT-P1 capture vertex SSBO
        else val[n].b = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
        ds_mix_pair(&h1, &h2, (uintptr_t)val[n].b.buffer); ds_mix_pair(&h1, &h2, val[n].b.offset); ds_mix_pair(&h1, &h2, val[n].b.range);
        if (cp_on) { cp.set_kind_calls[sg][2]++; cp.set_kind_ns[sg][2] += plat_now_ns() - cp_b0; }
        n++;
    }
    for (int i = 0; i < plan->ndeferred; i++) {
        const BindSpec *b = &plan->deferred[i];
        if (b->binding == RT_CAP_PARAM_BINDING) {
            val[n].b = ubo_span(g_rt_cap_ubo, sizeof(OhosRtCapParam));
        } else if (b->binding == CBPATCH_BUFFER_INDEX) {
            uint64_t cbp_seq = vk_pending_seq();
            uint32_t cbp_active = 0;
            VkSpan cbp_sp;
            static int cbp_cache_on = -1;
            if (cbp_cache_on < 0) { const char *e = getenv("LARECOMP_CBP_CACHE"); cbp_cache_on = !(e && *e && atoi(e) == 0); }
            if (cbp_cache_on && cbp_span_cache[sg].seq == cbp_seq && cbp_span_cache[sg].ver == cbw_patch_ver[sg]) {
                cbp_active = cbp_span_cache[sg].active, cbp_sp = cbp_span_cache[sg].span;
                if (cp_on) cp.cbpatch_cache_hits++;
            } else {
                if (cp_on) cp.cbpatch_lookup++;
                if (!cbpatch_lookup(&g_cbpatch_dedupe, sg, cbp_seq, &cbw_patch[sg], &cbp_active, &cbp_sp)) {
                    cbp_sp = vk_transient(sizeof cbw_patch[sg], 256);
                    cbpatch_commit(&g_cbpatch_dedupe, sg, cbp_seq, &cbw_patch[sg], cbp_active, cbp_sp);
                    if (cp_on) cp.cbpatch_commit++;
                } else if (cp_on) cp.cbpatch_lookup_hits++;
                cbp_span_cache[sg] = (typeof(cbp_span_cache[sg])){cbp_seq, cbw_patch_ver[sg], cbp_active, cbp_sp};
            }
            val[n].b = ubo_span(cbp_sp, sizeof cbw_patch[sg]);
        } else if (b->binding == GMAP_BUFFER_INDEX) {
            val[n].b = ubo_span(gmap_copy(), sizeof gmap_tab);
        } else if (b->binding == 18) {
            val[n].b = ubo_span(rscale_span_for(sg, si, rscale_row0), 66 * 16);
        } else {
            float zero[8] = {0};
            val[n].b = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32);
        }
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            if (dyn && b->dyn_slot != 255) dyn[b->dyn_slot] = (uint32_t)val[n].b.offset;
            val[n].b.offset = 0;
        }
        ds_mix_pair(&h1, &h2, (uintptr_t)val[n].b.buffer); ds_mix_pair(&h1, &h2, val[n].b.offset); ds_mix_pair(&h1, &h2, val[n].b.range);
        n++;
    }
    if (prof > 0) prof_set_loop += plat_now_ns() - ts_;
    if (cp_on) cp.set_loop_ns[sg] += plat_now_ns() - cp_t0;
    if (desc_v2_verify_env > 0) {
        v2_dbg_n = n; v2_dbg_plan = plan; v2_dbg_h1 = h1; v2_dbg_h2 = h2;
        memcpy(v2_dbg_val, val, (size_t)n * sizeof val[0]);
    }
    uint64_t seq = vk_pending_seq();
    static int ds_slots = -1;
    if (ds_slots < 0) {
        const char *e = getenv("LARECOMP_DS_SET_SLOTS");
        int n = e && *e ? atoi(e) : DS_SET_SLOTS;
        if (n < 256 || n > DS_SET_SLOTS || (n & (n - 1))) n = DS_SET_SLOTS;
        ds_slots = n;
        LOG("[vk] descriptor set cache: %d slots (LARECOMP_DS_SET_SLOTS)\n", n);
    }
    uint32_t slot = (uint32_t)(h1 ^ (h1 >> 32)) & (uint32_t)(ds_slots - 1);
    if (!cache_off && ds_set_cache[slot].seq == seq && ds_set_cache[slot].h1 == h1 && ds_set_cache[slot].h2 == h2) {
        prof_set_hits++;
        if (prof > 0) prof_set_hits_st[sg]++;
        if (cp_on) cp.set_hits[sg]++;
        if (out_h1) *out_h1 = h1;
        if (out_h2) *out_h2 = h2;
        return ds_set_cache[slot].ds;
    }
    if (!cache_off && ds_persist_on()) {
        VkDescriptorSet pds = ds_persist_get(layout, h1, h2);
        if (pds) {  // (also remember it in this submission's cache)
            ds_set_cache[slot].seq = seq, ds_set_cache[slot].h1 = h1, ds_set_cache[slot].h2 = h2, ds_set_cache[slot].ds = pds;
            prof_set_hits++;
            if (prof > 0) prof_set_hits_st[sg]++;
            if (cp_on) cp.set_hits[sg]++;
            if (out_h1) *out_h1 = h1;
            if (out_h2) *out_h2 = h2;
            return pds;
        }
    }
    if (prof > 0) prof_set_miss_st[sg]++;
    if (cp_on) cp.set_miss[sg]++;
    if (out_h1) *out_h1 = h1;
    if (out_h2) *out_h2 = h2;
    return stage_set_miss(layout, p, plan, val, n, seq, h1, h2, slot);
}

// (Batch 4) v1 fallback: the original generic per-binding loop, kept env-gated for same-HAP A/B.
static VkDescriptorSet stage_set_fast_full_v1(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                           const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                           const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, uint32_t *ndyn,
                                           uint64_t *out_h1, uint64_t *out_h2) {
    static int cache_off = -1;
    if (cache_off < 0) cache_off = getenv("LARECOMP_NO_SET_CACHE") != NULL;
    const DescriptorPlan *plan = &p->descriptor_plans[set];
    StageVal val[MAX_BIND];
    uint32_t dyn_bind[MAX_BIND], nd = 0;
    int n = 0, sg = stage == 1 ? 1 : 0;
    uint64_t ts_ = prof > 0 ? plat_now_ns() : 0;
    int cp_on = cpu_probe_on();
    uint64_t cp_t0 = cp_on ? plat_now_ns() : 0;
    if (cp_on) { cp.set_calls[sg]++; cp.set_raw_checked[sg]++; }
    if (prof > 0) prof_set_calls[sg]++;
    uint64_t h1 = (uint64_t)(uintptr_t)layout * 0x9E3779B97F4A7C15ull ^ plan->meta_h1;
    uint64_t h2 = ((uint64_t)(uintptr_t)layout ^ 0xC2B2AE3D27D4EB4Full) ^ plan->meta_h2;
    h1 ^= h1 >> 29; h1 *= 0x100000001B3ull;
    h2 ^= h2 >> 33; h2 *= 0xFF51AFD7ED558CCDull;
    for (int i = 0; i < plan->nregular; i++) {
        const BindSpec *b = &plan->regular[i];
        uint64_t cp_b0 = cp_on ? plat_now_ns() : 0;
        int cp_kind = b->kind < 0 ? 0 : b->kind > 2 ? 2 : (int)b->kind;
        if (b->kind == 0) {
            int ti = (int)b->ti;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { val[n].i = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) texture_info(stage, si, ti, &val[n].i, sc, wh);
            else { val[n].i = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) tex_sc_store(sg, ti, sc[0], sc[1], wh[0], wh[1]);
            if (b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
                VkImageView iv = VK_NULL_HANDLE;
                for (int k = 0; k < p->fetch_n; k++) if (p->fetch_slot[k] == ti) iv = pass_cview_vk[p->fetch_att[k] & 7];
                val[n].i = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv ? iv : vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
            }
            ds_mix_pair(&h1, &h2, (uintptr_t)val[n].i.sampler); ds_mix_pair(&h1, &h2, (uintptr_t)val[n].i.imageView);
        } else if (b->kind == 1) {
            uint64_t tc_ = prof > 0 ? plat_now_ns() : 0;
            val[n].b = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            if (prof > 0) prof_cbuf += plat_now_ns() - tc_;
            if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                uint32_t k = nd++;
                while (k > 0 && dyn_bind[k - 1] > b->binding) { dyn_bind[k] = dyn_bind[k - 1]; if (dyn) dyn[k] = dyn[k - 1]; k--; }
                dyn_bind[k] = b->binding;
                if (dyn) dyn[k] = (uint32_t)val[n].b.offset;
                val[n].b.offset = 0;
            }
            ds_mix_pair(&h1, &h2, (uintptr_t)val[n].b.buffer); ds_mix_pair(&h1, &h2, val[n].b.offset); ds_mix_pair(&h1, &h2, val[n].b.range);
        } else {
            if (b->binding == GMISS_BUFFER_INDEX) val[n].b = gmiss_info();
            else if (b->binding == RT_CAP_BUF_BINDING &&
                     ohos_rt_render_cap_buffer_info(&val[n].b.buffer, (uint64_t *)&val[n].b.offset, (uint64_t *)&val[n].b.range))
                ;
            else val[n].b = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
            ds_mix_pair(&h1, &h2, (uintptr_t)val[n].b.buffer); ds_mix_pair(&h1, &h2, val[n].b.offset); ds_mix_pair(&h1, &h2, val[n].b.range);
        }
        if (cp_on) { cp.set_kind_calls[sg][cp_kind]++; cp.set_kind_ns[sg][cp_kind] += plat_now_ns() - cp_b0; }
        n++;
    }
    for (int i = 0; i < plan->ndeferred; i++) {
        const BindSpec *b = &plan->deferred[i];
        if (b->binding == RT_CAP_PARAM_BINDING) val[n].b = ubo_span(g_rt_cap_ubo, sizeof(OhosRtCapParam));
        else if (b->binding == CBPATCH_BUFFER_INDEX) {
            uint64_t cbp_seq = vk_pending_seq(); uint32_t cbp_active = 0; VkSpan cbp_sp;
            static int cbp_cache_on = -1;
            if (cbp_cache_on < 0) { const char *e = getenv("LARECOMP_CBP_CACHE"); cbp_cache_on = !(e && *e && atoi(e) == 0); }
            if (cbp_cache_on && cbp_span_cache[sg].seq == cbp_seq && cbp_span_cache[sg].ver == cbw_patch_ver[sg]) {
                cbp_active = cbp_span_cache[sg].active, cbp_sp = cbp_span_cache[sg].span;
                if (cp_on) cp.cbpatch_cache_hits++;
            } else {
                if (cp_on) cp.cbpatch_lookup++;
                if (!cbpatch_lookup(&g_cbpatch_dedupe, sg, cbp_seq, &cbw_patch[sg], &cbp_active, &cbp_sp)) {
                    cbp_sp = vk_transient(sizeof cbw_patch[sg], 256);
                    cbpatch_commit(&g_cbpatch_dedupe, sg, cbp_seq, &cbw_patch[sg], cbp_active, cbp_sp);
                    if (cp_on) cp.cbpatch_commit++;
                } else if (cp_on) cp.cbpatch_lookup_hits++;
                cbp_span_cache[sg] = (typeof(cbp_span_cache[sg])){cbp_seq, cbw_patch_ver[sg], cbp_active, cbp_sp};
            }
            val[n].b = ubo_span(cbp_sp, sizeof cbw_patch[sg]);
        } else if (b->binding == GMAP_BUFFER_INDEX) val[n].b = ubo_span(gmap_copy(), sizeof gmap_tab);
        else if (b->binding == 18) val[n].b = ubo_span(rscale_span_for(sg, si, rscale_row0), 66 * 16);
        else { float zero[8] = {0}; val[n].b = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32); }
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            uint32_t k = nd++;
            while (k > 0 && dyn_bind[k - 1] > b->binding) { dyn_bind[k] = dyn_bind[k - 1]; if (dyn) dyn[k] = dyn[k - 1]; k--; }
            dyn_bind[k] = b->binding;
            if (dyn) dyn[k] = (uint32_t)val[n].b.offset;
            val[n].b.offset = 0;
        }
        ds_mix_pair(&h1, &h2, (uintptr_t)val[n].b.buffer); ds_mix_pair(&h1, &h2, val[n].b.offset); ds_mix_pair(&h1, &h2, val[n].b.range);
        n++;
    }
    if (prof > 0) prof_set_loop += plat_now_ns() - ts_;
    if (cp_on) cp.set_loop_ns[sg] += plat_now_ns() - cp_t0;
    if (ndyn) *ndyn = nd;
    if (desc_v2_verify_env > 0) {
        v1_dbg_n = n; v1_dbg_plan = plan; v1_dbg_h1 = h1; v1_dbg_h2 = h2;
        memcpy(v1_dbg_val, val, (size_t)n * sizeof val[0]);
    }
    uint64_t seq = vk_pending_seq();
    static int ds_slots = -1;
    if (ds_slots < 0) {
        const char *e = getenv("LARECOMP_DS_SET_SLOTS");
        int n = e && *e ? atoi(e) : DS_SET_SLOTS;
        if (n < 256 || n > DS_SET_SLOTS || (n & (n - 1))) n = DS_SET_SLOTS;
        ds_slots = n;
        LOG("[vk] descriptor set cache: %d slots (LARECOMP_DS_SET_SLOTS)\n", n);
    }
    uint32_t slot = (uint32_t)(h1 ^ (h1 >> 32)) & (uint32_t)(ds_slots - 1);
    if (!cache_off && ds_set_cache[slot].seq == seq && ds_set_cache[slot].h1 == h1 && ds_set_cache[slot].h2 == h2) {
        prof_set_hits++;
        if (prof > 0) prof_set_hits_st[sg]++;
        if (cp_on) cp.set_hits[sg]++;
        if (out_h1) *out_h1 = h1;
        if (out_h2) *out_h2 = h2;
        return ds_set_cache[slot].ds;
    }
    if (!cache_off && ds_persist_on()) {
        VkDescriptorSet pds = ds_persist_get(layout, h1, h2);
        if (pds) {
            ds_set_cache[slot].seq = seq, ds_set_cache[slot].h1 = h1, ds_set_cache[slot].h2 = h2, ds_set_cache[slot].ds = pds;
            prof_set_hits++;
            if (prof > 0) prof_set_hits_st[sg]++;
            if (cp_on) cp.set_hits[sg]++;
            if (out_h1) *out_h1 = h1;
            if (out_h2) *out_h2 = h2;
            return pds;
        }
    }
    if (prof > 0) prof_set_miss_st[sg]++;
    if (cp_on) cp.set_miss[sg]++;
    if (out_h1) *out_h1 = h1;
    if (out_h2) *out_h2 = h2;
    return stage_set_miss(layout, p, plan, val, n, seq, h1, h2, slot);
}
static int desc_v2_env = -1;
static int desc_v2_on(void) {
    if (desc_v2_env < 0) {
        const char *e = getenv("LARECOMP_DESC_V2");
        desc_v2_env = e && *e && atoi(e) != 0;
        LOG("[vk] descriptor plan v2: %s (LARECOMP_DESC_V2)\n", desc_v2_env ? "on" : "off");
    }
    return desc_v2_env;
}
static int desc_v2_verify_on(void) {
    if (desc_v2_verify_env < 0) {
        const char *e = getenv("LARECOMP_DESC_V2_VERIFY");
        desc_v2_verify_env = e && *e && atoi(e) != 0;
        if (desc_v2_verify_env) LOG("[vk] descriptor plan v2 verify: on (LARECOMP_DESC_V2_VERIFY)\n");
    }
    return desc_v2_verify_env;
}
static VkDescriptorSet stage_set_fast_full(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                           const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                           const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, uint32_t *ndyn,
                                           uint64_t *out_h1, uint64_t *out_h2) {
    if (!desc_v2_on())
        return stage_set_fast_full_v1(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn, out_h1, out_h2);
    int verify = desc_v2_verify_on();
    int vsg = stage == 1 ? 1 : 0;
    CbpatchBuf saved_patch = cbw_patch[vsg];
    uint64_t saved_ver = cbw_patch_ver[vsg];
    uint64_t vh1 = 0, vh2 = 0;
    VkDescriptorSet ds = stage_set_fast_full_v2(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn, &vh1, &vh2);
    if (out_h1) *out_h1 = vh1;
    if (out_h2) *out_h2 = vh2;
    if (verify) {
        CbpatchBuf v2_patch = cbw_patch[vsg];
        uint64_t v2_ver = cbw_patch_ver[vsg];
        uint32_t d1[64], d2[64];
        uint32_t nd = ndyn ? *ndyn : 0;
        if (nd > 64) nd = 64;
        if (dyn && nd) memcpy(d2, dyn, nd * sizeof(uint32_t));
        // cbw_patch is single-use per stage/draw: replay v1 from the pre-v2 state, then restore v2's side effect.
        cbw_patch[vsg] = saved_patch;
        cbw_patch_ver[vsg] = saved_ver;
        uint32_t nd1 = 0; uint64_t oh1 = 0, oh2 = 0;
        VkDescriptorSet ds1 = stage_set_fast_full_v1(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, d1, &nd1, &oh1, &oh2);
        cbw_patch[vsg] = v2_patch;
        cbw_patch_ver[vsg] = v2_ver;
        int bad = (ds1 != ds) || nd1 != nd || (nd && memcmp(d1, d2, nd * sizeof(uint32_t)) != 0) || oh1 != vh1 || oh2 != vh2;
        if (bad) {
            static uint64_t logged, total;
            total++;
            if (logged++ < 8) {
                LOG("[v2verify] MISMATCH #%llu stage %d set %u ds %p/%p nd %u/%u h %016llx/%016llx vs %016llx/%016llx\n",
                    (unsigned long long)total, stage, set, (void *)ds, (void *)ds1, nd, nd1,
                    (unsigned long long)vh1, (unsigned long long)vh2, (unsigned long long)oh1, (unsigned long long)oh2);
                int nmin = v2_dbg_n < v1_dbg_n ? v2_dbg_n : v1_dbg_n;
                for (int i = 0; i < nmin; i++) {
                    if (memcmp(&v2_dbg_val[i], &v1_dbg_val[i], sizeof(StageVal)) == 0) continue;
                    const DescriptorPlan *pl = v2_dbg_plan;
                    const BindSpec *bb = pl ? (i < pl->nregular ? &pl->regular[i] : &pl->deferred[i - pl->nregular]) : NULL;
                    uint64_t a[3], b[3];
                    memcpy(a, &v2_dbg_val[i], sizeof a); memcpy(b, &v1_dbg_val[i], sizeof b);
                    LOG("[v2verify]   diff idx %d bind %u kind %u type %u ti %u dslot %u | %016llx %016llx %016llx vs %016llx %016llx %016llx\n",
                        i, bb ? bb->binding : 255, bb ? bb->kind : 255, bb ? bb->type : 255, bb ? bb->ti : 255,
                        bb ? bb->dyn_slot : 255, (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
                        (unsigned long long)b[0], (unsigned long long)b[1], (unsigned long long)b[2]);
                    break;
                }
                for (uint32_t k = 0; k < nd && k < nd1; k++)
                    if (d1[k] != d2[k]) {
                        LOG("[v2verify]   dyn[%u] v2 %u vs v1 %u\n", k, d2[k], d1[k]);
                        break;
                    }
            }
            if ((total & (total - 1)) == 0)
                LOG("[v2verify] total mismatches %llu (latest as above)\n", (unsigned long long)total);
        }
        if (ndyn) *ndyn = nd;
    }
    return ds;
}

// (B1, 2026-12-24) Raw-input memo for stage_set_fast. LARECOMP_DS_RAW_MEMO=1: before resolving every texture/cbuf,
// hash the raw draw inputs (handles, descriptor pools, ranges, write versions, state generations) and reuse the
// already-resolved descriptor set + dynamic offsets on a hit. LARECOMP_DESC_VERIFY=1 runs the full path and compares
// the two results (diagnostic mode; mismatch is logged and the cached entry is replaced).
#define RAW_MEMO_SLOTS 64
typedef struct {
    uint64_t valid, seq, rh1, rh2, oh1, oh2;
    VkDescriptorSet ds;
    uint32_t ndyn;
    uint32_t dyn[32];
} RawMemoEnt;
static RawMemoEnt raw_memo[2][RAW_MEMO_SLOTS];
static int raw_memo_env = -1, raw_verify_env = -1;
static int raw_memo_on(void) {
    if (raw_memo_env < 0) {
        const char *e = getenv("LARECOMP_DS_RAW_MEMO");
        raw_memo_env = e && *e && atoi(e) != 0;
        if (raw_memo_env) LOG("[vk] descriptor raw-input memo: on (LARECOMP_DS_RAW_MEMO)\n");
    }
    return raw_memo_env;
}
static int raw_verify_on(void) {
    if (raw_verify_env < 0) {
        const char *e = getenv("LARECOMP_DESC_VERIFY");
        raw_verify_env = e && *e && atoi(e) != 0;
        if (raw_verify_env) LOG("[vk] descriptor verify mode: on (LARECOMP_DESC_VERIFY)\n");
    }
    return raw_verify_env;
}
static inline void ds_mix_alias_state(uint64_t *a, uint64_t *b) {
    ds_mix_pair(a, b, (uint64_t)naliases);
    for (int k = 0; k < naliases; k++) {
        ds_mix_pair(a, b, (uintptr_t)aliases[k].src);
        ds_mix_pair(a, b, (uintptr_t)aliases[k].dst);
        ds_mix_pair(a, b, (uintptr_t)aliases[k].simg);
        ds_mix_pair(a, b, (uintptr_t)aliases[k].dimg);
    }
}
// Texture state that can change texture_info's resolved view/format/scale without bumping vk_view_gen
// (e.g. renderer_texture_scale updates TexBackend::sx/sy during a run).
static inline void ds_mix_tex_backend(uint64_t *a, uint64_t *b, NvnTexture *t) {
    if (!t || !t->backend) return;
    TexBackend *tb = t->backend;
    ds_mix_pair(a, b, (uintptr_t)tb);
    ds_mix_pair(a, b, hash_words(0, &tb->sx, sizeof tb->sx));
    ds_mix_pair(a, b, hash_words(0, &tb->sy, sizeof tb->sy));
    ds_mix_pair(a, b, (uint64_t)tb->format);
    ds_mix_pair(a, b, (uint64_t)tb->aspect);
    ds_mix_pair(a, b, (uint64_t)tb->base_type);
    ds_mix_pair(a, b, ((uint64_t)tb->layers << 32) | tb->levels);
    ds_mix_pair(a, b, (uint64_t)tb->samples);
    ds_mix_pair(a, b, (uint64_t)tb->view_alt);
    ds_mix_pair(a, b, (tb->fixed_fmt ? 1u : 0u));
}
static void ds_raw_hash(VkDescriptorSetLayout layout, int stage, const DescriptorPlan *plan, ShaderInfo *si, const float *rscale_row0,
                        const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                        const VkDescriptorImageInfo *pre_ii, uint64_t *o1, uint64_t *o2) {
    uint64_t a = (uintptr_t)plan * 0x9E3779B97F4A7C15ull ^ (uintptr_t)si * 0xC2B2AE3D27D4EB4Full;
    uint64_t b = (uintptr_t)plan ^ ((uintptr_t)si << 1) ^ 0x517CC1B727220A95ull;
    int sg = stage == 1 ? 1 : 0, sarr = stage == 5 ? 5 : sg;
    ds_mix_pair(&a, &b, (uint64_t)(uintptr_t)layout);
    ds_mix_pair(&a, &b, (uint64_t)vk_pending_seq());
    ds_mix_pair(&a, &b, (uint64_t)stage);
    ds_mix_pair(&a, &b, ((uint64_t)gx << 32) ^ gy);
    ds_mix_pair(&a, &b, gz);
    ds_mix_pair(&a, &b, (uintptr_t)rscale_row0);
    ds_mix_pair(&a, &b, (uintptr_t)tint);
    if (rscale_row0) {
        for (int i = 0; i < 4; i++) ds_mix_pair(&a, &b, hash_words(0, &rscale_row0[i], sizeof rscale_row0[i]));
    }
    if (tint) {
        for (int i = 0; i < 8; i++) ds_mix_pair(&a, &b, hash_words(0, &tint[i], sizeof tint[i]));
    }
    ds_mix_pair(&a, &b, (uint64_t)g_mirror_w == 0 ? 0 : hash_words(0, &g_mirror_w, sizeof g_mirror_w));
    ds_mix_pair(&a, &b, (uintptr_t)st.tpool);
    ds_mix_pair(&a, &b, (uintptr_t)st.spool);
    ds_mix_pair(&a, &b, (uint64_t)vk_view_gen);
    ds_mix_pair(&a, &b, (uint64_t)tex_sc_gen[sg]);
    ds_mix_pair(&a, &b, vk_frame_counter());
    ds_mix_pair(&a, &b, gcopy_gen);
    ds_mix_pair(&a, &b, cbw_patch_ver[sg]);
    ds_mix_pair(&a, &b, (uint64_t)cbw_patch[sg].m[0] | ((uint64_t)cbw_patch[sg].m[1] << 32));
    ds_mix_pair(&a, &b, (uint64_t)cbw_patch[sg].m[2]);
    ds_mix_pair(&a, &b, (uintptr_t)gmem_buf);
    ds_mix_pair(&a, &b, (uint64_t)atomic_load_explicit(&gmem_placed, memory_order_relaxed));
    ds_mix_pair(&a, &b, (uint64_t)atomic_load_explicit(&gcopy_mode, memory_order_relaxed));
    ds_mix_alias_state(&a, &b);
    ds_mix_pair(&a, &b, (uint64_t)nfeedback);
    for (int k = 0; k < nfeedback && k < 4; k++) {
        ds_mix_pair(&a, &b, (uintptr_t)feedback_tex[k]);
        ds_mix_pair(&a, &b, (uintptr_t)feedback_view[k]);
        ds_mix_pair(&a, &b, (uintptr_t)feedback_snap[k]);
    }
    ds_mix_pair(&a, &b, (uintptr_t)scene_up.t);
    ds_mix_pair(&a, &b, (uintptr_t)scene_up.img);
    ds_mix_pair(&a, &b, (uintptr_t)scene_up.view);
    ds_mix_pair(&a, &b, (uint64_t)hash_words(0, &scene_up.sx, sizeof scene_up.sx) ^ hash_words(0, &scene_up.sy, sizeof scene_up.sy));
    ds_mix_pair(&a, &b, hash_words(0, &up_fix, sizeof up_fix));
    ds_mix_pair(&a, &b, hash_words(0, &st.rt, sizeof st.rt));
    for (int k = 0; k < 8; k++) ds_mix_pair(&a, &b, (uintptr_t)pass_cview_vk[k]);
    ds_mix_pair(&a, &b, (uintptr_t)g_rt_cap_ubo.buf);
    ds_mix_pair(&a, &b, g_rt_cap_ubo.off);
    ds_mix_pair(&a, &b, sizeof(OhosRtCapParam));
    for (int i = 0; i < 32; i++) ds_mix_pair(&a, &b, st.tex[sg][i]);
    for (int i = 0; i < 18; i++) {
        ds_mix_pair(&a, &b, st.ubuf[sarr][i].addr);
        ds_mix_pair(&a, &b, st.ubuf[sarr][i].size);
        ds_mix_pair(&a, &b, cbuf_range_ver(st.ubuf[sarr][i].addr, st.ubuf[sarr][i].size));
    }
    for (int i = 0; i < 16; i++) {
        ds_mix_pair(&a, &b, st.sbuf[sarr][i].addr);
        ds_mix_pair(&a, &b, st.sbuf[sarr][i].size);
    }
    for (int i = 0; i < plan->ndeferred; i++) {
        if (plan->deferred[i].binding == GMAP_BUFFER_INDEX) {
            ds_mix_pair(&a, &b, hash_words(0, gmap_tab, sizeof gmap_tab));
            break;
        }
    }
    // Raw descriptor inputs for image bindings (no texture_info / view lookup on the hit path).
    for (int i = 0; i < plan->nregular; i++) {
        const BindSpec *bd = &plan->regular[i];
        if (bd->kind != 0) continue;
        int ti = (int)bd->ti;
        ds_mix_pair(&a, &b, (uint64_t)bd->binding | ((uint64_t)bd->type << 32) | ((uint64_t)ti << 48));
        if (ti >= 0 && ti < si->ntex && ti < 64) {
            ShaderTexture *stx = &si->tex[ti];
            uint64_t h = shader_texture_handle(stage, stx);
            ds_mix_pair(&a, &b, h);
            if (pre_ii) {
                ds_mix_pair(&a, &b, (uintptr_t)pre_ii[ti].sampler);
                ds_mix_pair(&a, &b, (uintptr_t)pre_ii[ti].imageView);
            }
            uint32_t tic = (uint32_t)(h & 0xFFFFF), tsc = (uint32_t)(h >> 20) & 0xFFF;
            if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
                NvnTexEntry *fe = &((NvnTexEntry *)st.tpool->entries)[tic];
                ds_mix_pair(&a, &b, (uintptr_t)fe->tex);
                ds_mix_pair(&a, &b, fe->has_view ? 1u : 0u);
                if (fe->has_view) ds_mix_pair(&a, &b, hash_words(0, &fe->view, sizeof fe->view));
                if (fe->tex) {
                    ds_mix_pair(&a, &b, (uintptr_t)fe->tex->backend);
                    ds_mix_pair(&a, &b, (uint64_t)fe->tex->width | ((uint64_t)fe->tex->height << 32));
                    ds_mix_pair(&a, &b, (uint64_t)fe->tex->format);
                    ds_mix_tex_backend(&a, &b, fe->tex);
                }
            }
            if (h && st.spool && tsc < (uint32_t)st.spool->count) {
                NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
                ds_mix_pair(&a, &b, hash_words(0, sd, sizeof *sd));
            }
            ds_mix_pair(&a, &b, (uint64_t)stx->type | ((uint64_t)(stx->shadow ? 1 : 0) << 8));
        } else {
            ds_mix_pair(&a, &b, 0x1D0F00Dull);
        }
    }
    *o1 = a; *o2 = b;
}
// (Batch 8 LARECOMP_SET_REUSE) Per-stage last-descriptor memo, adapted from SavageWindRecomp's stage_set_memo:
// consecutive draws of one program in a submission keep their descriptor set when every raw input (program, texture
// handles/views, cbuf ranges, scale table, tint) is unchanged. It skips the whole per-binding resolve + 128-bit hash.
typedef struct {
    int valid;
    uint64_t seq, view_gen, gcopy_gen, gmem_size, gmem_buf, g_mirror, patch_ver;
    Prog *p; ShaderInfo *si; VkDescriptorSetLayout layout;
    const void *tpool, *spool, *program, *scene_t, *scene_view;
    uint32_t set, stage, gx, gy, gz, ntex, naliases, nfeedback;
    uint64_t th[64];
    VkDescriptorImageInfo fii[64];
    uint64_t sb_addr[16], sb_size[16];
    uint64_t ub_addr[18], ub_size[18], ub_ver[18];
    uint64_t fb_tex[4], fb_snap[4];
    uint64_t rt_cap_buf, rt_cap_off, gmap_h;
    float rscale[4], tint[8], scene_sx, scene_sy;
    VkDescriptorSet ds;
    uint32_t ndyn, dyn[64];
} SetReuseMemo;
static SetReuseMemo set_reuse_memo[2];
static int set_reuse_env = -1;
static int set_reuse_on(void) {
    if (set_reuse_env < 0) {
        const char *e = getenv("LARECOMP_SET_REUSE");
        set_reuse_env = e && *e && atoi(e) != 0;
        if (set_reuse_env) LOG("[vk] draw descriptor set reuse enabled (LARECOMP_SET_REUSE)\n");
    }
    return set_reuse_env;
}
static int set_reuse_match(const SetReuseMemo *m, Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage,
                           ShaderInfo *si, const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy,
                           uint32_t gz, const VkDescriptorImageInfo *pre_ii) {
    int sg = stage == 1 ? 1 : 0;
    if (!m->valid || m->p != p || m->si != si || m->layout != layout || m->set != set || m->stage != (uint32_t)stage ||
        m->gx != gx || m->gy != gy || m->gz != gz || m->seq != vk_pending_seq()) return 0;
    if (m->view_gen != (uint64_t)vk_view_gen || m->gcopy_gen != gcopy_gen || m->gmem_size != gmem_size ||
        m->gmem_buf != (uint64_t)(uintptr_t)gmem_buf || m->g_mirror != hash_words(0, &g_mirror_w, sizeof g_mirror_w) ||
        m->patch_ver != cbw_patch_ver[sg] || cbw_patch[sg].m[0]) return 0;
    if (m->tpool != (const void *)st.tpool || m->spool != (const void *)st.spool || m->program != (const void *)st.program ||
        m->scene_t != (const void *)scene_up.t || m->scene_view != (const void *)scene_up.view ||
        m->scene_sx != scene_up.sx || m->scene_sy != scene_up.sy) return 0;
    if (m->naliases != (uint32_t)naliases || m->nfeedback != (uint32_t)nfeedback) return 0;
    for (int k = 0; k < nfeedback && k < 4; k++)
        if (m->fb_tex[k] != (uint64_t)(uintptr_t)feedback_tex[k] || m->fb_snap[k] != (uint64_t)(uintptr_t)feedback_snap[k]) return 0;
    int nt = si->ntex < 64 ? si->ntex : 64;
    if (m->ntex != (uint32_t)nt) return 0;
    for (int i = 0; i < nt; i++) {
        uint64_t h = shader_texture_handle(stage, &si->tex[i]);
        if (m->th[i] != h) return 0;
        if (pre_ii && (m->fii[i].sampler != pre_ii[i].sampler || m->fii[i].imageView != pre_ii[i].imageView ||
                       m->fii[i].imageLayout != pre_ii[i].imageLayout)) return 0;
    }
    const DescriptorPlan *plan = &p->descriptor_plans[set];
    for (int i = 0; i < plan->nregular; i++) {
        const BindSpec *b = &plan->regular[i];
        if (b->kind != 1) continue;
        int k = (int)b->binding;
        if (k == 0) {
            for (int j = 0; j < 16; j++)
                if (m->sb_addr[j] != st.sbuf[stage][j].addr || m->sb_size[j] != st.sbuf[stage][j].size) return 0;
        } else if (k == 1) {
            NvnShaderStage *ss = &st.program->stages[stage];
            uint64_t a = ss->code_addr + ss->const_offset, sz = ss->const_size;
            if (m->ub_addr[0] != a || m->ub_size[0] != sz) return 0;
        } else {
            int idx = k - 3;
            if (idx < 0 || idx >= 18) return 0;
            Range r = st.ubuf[stage][idx];
            if (m->ub_addr[idx] != r.addr || m->ub_size[idx] != r.size ||
                m->ub_ver[idx] != cbuf_range_ver(r.addr, r.size)) return 0;
        }
    }
    if (m->rt_cap_buf != (uint64_t)(uintptr_t)g_rt_cap_ubo.buf || m->rt_cap_off != g_rt_cap_ubo.off) return 0;
    float zr[4] = {1, 1, 0, 0}, zt[8] = {0};
    const float *r0 = rscale_row0 ? rscale_row0 : zr, *ti = tint ? tint : zt;
    for (int i = 0; i < 4; i++) if (m->rscale[i] != r0[i]) return 0;
    for (int i = 0; i < 8; i++) if (m->tint[i] != ti[i]) return 0;
    return 1;
}
static void set_reuse_store(SetReuseMemo *m, Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage,
                            ShaderInfo *si, const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy,
                            uint32_t gz, const VkDescriptorImageInfo *pre_ii, VkDescriptorSet ds, uint32_t ndyn,
                            const uint32_t *dyn, uint64_t seq0) {
    int sg = stage == 1 ? 1 : 0;
    if (vk_pending_seq() != seq0 || cbw_patch[sg].m[0]) { m->valid = 0; return; }
    memset(m, 0, sizeof *m);
    m->valid = 1; m->seq = seq0; m->p = p; m->si = si; m->layout = layout; m->set = set; m->stage = (uint32_t)stage;
    m->gx = gx; m->gy = gy; m->gz = gz;
    m->view_gen = vk_view_gen; m->gcopy_gen = gcopy_gen; m->gmem_size = gmem_size;
    m->gmem_buf = (uint64_t)(uintptr_t)gmem_buf; m->g_mirror = hash_words(0, &g_mirror_w, sizeof g_mirror_w);
    m->patch_ver = cbw_patch_ver[sg];
    m->tpool = st.tpool; m->spool = st.spool; m->program = st.program;
    m->scene_t = scene_up.t; m->scene_view = scene_up.view; m->scene_sx = scene_up.sx; m->scene_sy = scene_up.sy;
    m->naliases = (uint32_t)naliases; m->nfeedback = (uint32_t)nfeedback;
    for (int k = 0; k < nfeedback && k < 4; k++)
        m->fb_tex[k] = (uint64_t)(uintptr_t)feedback_tex[k], m->fb_snap[k] = (uint64_t)(uintptr_t)feedback_snap[k];
    int nt = si->ntex < 64 ? si->ntex : 64;
    m->ntex = (uint32_t)nt;
    for (int i = 0; i < nt; i++) {
        m->th[i] = shader_texture_handle(stage, &si->tex[i]);
        if (pre_ii) m->fii[i] = pre_ii[i];
    }
    for (int j = 0; j < 16; j++) m->sb_addr[j] = st.sbuf[stage][j].addr, m->sb_size[j] = st.sbuf[stage][j].size;
    const DescriptorPlan *plan = &p->descriptor_plans[set];
    for (int i = 0; i < plan->nregular; i++) {
        const BindSpec *b = &plan->regular[i];
        if (b->kind != 1) continue;
        int k = (int)b->binding;
        if (k == 1) {
            NvnShaderStage *ss = &st.program->stages[stage];
            m->ub_addr[0] = ss->code_addr + ss->const_offset; m->ub_size[0] = ss->const_size;
        } else if (k >= 3 && k - 3 < 18) {
            Range r = st.ubuf[stage][k - 3];
            m->ub_addr[k - 3] = r.addr; m->ub_size[k - 3] = r.size;
            m->ub_ver[k - 3] = cbuf_range_ver(r.addr, r.size);
        }
    }
    m->rt_cap_buf = (uint64_t)(uintptr_t)g_rt_cap_ubo.buf; m->rt_cap_off = g_rt_cap_ubo.off;
    float zr[4] = {1, 1, 0, 0}, zt[8] = {0};
    const float *r0 = rscale_row0 ? rscale_row0 : zr, *ti = tint ? tint : zt;
    memcpy(m->rscale, r0, 16); memcpy(m->tint, ti, 32);
    m->ds = ds; m->ndyn = ndyn; if (ndyn && dyn) memcpy(m->dyn, dyn, ndyn * sizeof(uint32_t));
}
static VkDescriptorSet stage_set_fast_core(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                      const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                      const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, uint32_t *ndyn) {
    int sg = stage == 1 ? 1 : 0;
    if (!raw_memo_on()) return stage_set_fast_full(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn, NULL, NULL);
    const DescriptorPlan *plan = &p->descriptor_plans[set];
    uint64_t rh1, rh2;
    ds_raw_hash(layout, stage, plan, si, rscale_row0, tint, gx, gy, gz, pre_ii, &rh1, &rh2);
    uint64_t seq = vk_pending_seq();
    uint32_t idx = (uint32_t)((rh1 ^ (rh1 >> 32) ^ (rh2 >> 7)) & (RAW_MEMO_SLOTS - 1));
    RawMemoEnt *me = &raw_memo[sg][idx];
    int hit = me->valid && me->seq == seq && me->rh1 == rh1 && me->rh2 == rh2;
    int verify = raw_verify_on();
    if (hit && !verify) {
        if (ndyn) *ndyn = me->ndyn;
        if (dyn && me->ndyn) memcpy(dyn, me->dyn, me->ndyn * sizeof(uint32_t));
        if (cpu_probe_on()) { cp.set_calls[sg]++; cp.raw_memo_hits[sg]++; }
        return me->ds;
    }
    uint64_t oh1 = 0, oh2 = 0;
    uint32_t real_nd = 0;
    VkDescriptorSet ds = stage_set_fast_full(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn, &oh1, &oh2);
    real_nd = ndyn ? *ndyn : 0;
    if (hit && verify) {
        int bad = (oh1 != me->oh1 || oh2 != me->oh2 || real_nd != me->ndyn);
        uint32_t exp_dyn[32];
        if (real_nd <= 32) {
            memcpy(exp_dyn, me->dyn, real_nd * sizeof(uint32_t));
            stage_refresh_builtin_dyn(plan, sg, si, rscale_row0, tint, exp_dyn, real_nd);
            if (real_nd && dyn && memcmp(dyn, exp_dyn, real_nd * sizeof(uint32_t)) != 0) bad = 1;
        }
        if (cpu_probe_on()) { cp.raw_memo_hits[sg]++; if (bad) cp.raw_verify_bad++; }
        if (bad) {
            static uint64_t logged;
            if (logged++ < 8) {
                int fd = -1; uint32_t dv_new = 0, dv_old = 0;
                for (uint32_t k = 0; k < real_nd && k < 32; k++) {
                    uint32_t a = dyn ? dyn[k] : 0, b = exp_dyn[k];
                    if (a != b) { fd = (int)k; dv_new = a; dv_old = b; break; }
                }
                LOG("[rawverify] MISMATCH stage %d seq %llu rh %016llx/%016llx h %016llx/%016llx vs cached %016llx/%016llx nd %u/%u dynDiff %d %u/%u\n",
                    stage, (unsigned long long)seq, (unsigned long long)rh1, (unsigned long long)rh2,
                    (unsigned long long)oh1, (unsigned long long)oh2, (unsigned long long)me->oh1, (unsigned long long)me->oh2,
                    real_nd, me->ndyn, fd, dv_new, dv_old);
            }
        }
    } else if (cpu_probe_on()) {
        cp.raw_memo_misses[sg]++;
    }
    if (real_nd <= 32) {
        me->valid = 1; me->seq = seq; me->rh1 = rh1; me->rh2 = rh2; me->oh1 = oh1; me->oh2 = oh2;
        me->ds = ds; me->ndyn = real_nd;
        if (real_nd && dyn) memcpy(me->dyn, dyn, real_nd * sizeof(uint32_t));
    } else {
        me->valid = 0;
    }
    return ds;
}
static VkDescriptorSet stage_set_fast(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                      const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                      const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, uint32_t *ndyn) {
    int sg = stage == 1 ? 1 : 0;
    int eligible = set_reuse_on() && stage <= 1 && !gx && !gy && !gz;
    if (eligible && set_reuse_match(&set_reuse_memo[sg], p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii)) {
        SetReuseMemo *m = &set_reuse_memo[sg];
        if (ndyn) *ndyn = m->ndyn;
        if (dyn && m->ndyn) memcpy(dyn, m->dyn, m->ndyn * sizeof(uint32_t));
        if (prof > 0) { prof_set_calls[sg]++; prof_set_hits++; prof_set_hits_st[sg]++; }
        if (cpu_probe_on()) { cp.set_calls[sg]++; cp.set_hits[sg]++; }
        return m->ds;
    }
    uint64_t seq0 = vk_pending_seq();
    VkDescriptorSet ds = stage_set_fast_core(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
    if (eligible && seq0 == vk_pending_seq())
        set_reuse_store(&set_reuse_memo[sg], p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, ds,
                        ndyn ? *ndyn : 0, dyn, seq0);
    return ds;
}
#else
static void pending_upd_flush(void) {}
static void pending_upd_reset(void) {}
static void pending_upd_drain(void) {}
#endif

// dyn / ndyn: the set's dynamic uniform buffer offsets, in binding order (its bindings of that type: compile_program)
static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, uint32_t *ndyn) {
#if defined(__ANDROID__) || defined(__OHOS__)
    static int fast_set = -1;
    if (fast_set < 0) {
        const char *e = getenv("LARECOMP_VK_FAST_SET");
        fast_set = !e || atoi(e) != 0;
        if (!fast_set) LOG("[vk] stage_set fast path off (LARECOMP_VK_FAST_SET=0)\n");
        else if (e) LOG("[vk] stage_set fast path (plan + inline hash, deferred VkWriteDescriptorSet: LARECOMP_VK_FAST_SET)\n");
    }
    if (fast_set ? AB("fastset") != 0 : AB("fastset") == 1)
        return stage_set_fast(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
    VkDescriptorSet ds = VK_NULL_HANDLE;  // (allocated at the end, unless this submission already wrote the same set)
#else
    VkDescriptorSet ds = vk_alloc_set(layout);
#endif
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
#if defined(__ANDROID__) || defined(__OHOS__)
    float rs[66][4];  // (filled when the shader has the table: binding 18 below)
    int regular_count = p->nbinds;
#else
    float rs[66][4] = {{1, 1, 0, 0}};  // ([65]: mirror mode, renderer.m)
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w;
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
    for (int i = 0; i < regular_count; i++) {
        VkBindingInfo *b = &p->binds[i];
#else
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
#endif
        if (b->set != set) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if ((b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh);
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            tex_sc_store(sg, ti, sc[0], sc[1], wh[0], wh[1]);
            if (b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
                VkImageView iv = VK_NULL_HANDLE;
                for (int k = 0; k < p->fetch_n; k++) if (p->fetch_slot[k] == ti) iv = pass_cview_vk[p->fetch_att[k] & 7];
                ii[n] = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv ? iv : vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
            }
            w[n].pImageInfo = &ii[n];
        } else if (is_ubo(b->type) && b->binding < 17) {
            uint64_t tc_ = prof > 0 ? plat_now_ns() : 0;
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            if (prof > 0) prof_cbuf += plat_now_ns() - tc_;
            w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
#if defined(__ANDROID__) || defined(__OHOS__)
            if (b->binding == RT_CAP_BUF_BINDING &&
                ohos_rt_render_cap_buffer_info(&bi[n].buffer, (uint64_t *)&bi[n].offset, (uint64_t *)&bi[n].range))
                ;
            else if (b->binding == GMISS_BUFFER_INDEX) bi[n] = gmiss_info();
            else
#endif
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
            w[n].pBufferInfo = &bi[n];
#if defined(__ANDROID__) || defined(__OHOS__)
            if (!gmem_buf && b->binding != GFAST_BUFFER_INDEX && b->binding != GMISS_BUFFER_INDEX) {  // (diagnostic: global memory without the heap import)
                static const void *seen[256];
                static int nseen;
                bool known = false;
                for (int k = 0; k < nseen && !known; k++) known = seen[k] == si;
                if (!known && nseen < 256) {
                    seen[nseen++] = si;
                    LOG("[vk] gmem off: stage %d shader %p %s (%d such shaders)\n", stage, (const void *)si,
                        si->uses_gmem_store ? "STORES" : "loads", nseen);
                }
            }
#endif
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        n++;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    int deferred_count = p->nbinds;
    for (int i = 0; i < deferred_count; i++) {
        VkBindingInfo *b = &p->binds[i];
#else
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
#endif
        if (b->set != set || !is_ubo(b->type) ||
            (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX && b->binding != CBPATCH_BUFFER_INDEX &&
             b->binding != RT_CAP_PARAM_BINDING)) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == RT_CAP_PARAM_BINDING) {
            bi[n] = ubo_span(g_rt_cap_ubo, sizeof(OhosRtCapParam));
        } else if (b->binding == CBPATCH_BUFFER_INDEX) {  // the rows cbwin_bind took for this stage (its cbuf_info calls: above)
            uint64_t cbp_seq = vk_pending_seq();
            uint32_t cbp_active = 0;
            VkSpan cbp_sp;
            if (!cbpatch_lookup(&g_cbpatch_dedupe, sg, cbp_seq, &cbw_patch[sg], &cbp_active, &cbp_sp)) {
                cbp_sp = vk_transient(sizeof cbw_patch[sg], 256);
                cbpatch_commit(&g_cbpatch_dedupe, sg, cbp_seq, &cbw_patch[sg], cbp_active, cbp_sp);
            }
            bi[n] = ubo_span(cbp_sp, sizeof cbw_patch[sg]);
        } else if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
#if defined(__ANDROID__) || defined(__OHOS__)
            bi[n] = ubo_span(gmap_copy(), sizeof gmap_tab);
#else
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
#endif
        } else if (b->binding == 18) {
#if defined(__ANDROID__) || defined(__OHOS__)
            memset(rs, 0, sizeof rs);
            rs[0][0] = rs[0][1] = 1;  // ([65]: mirror mode, renderer.m)
            if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
            rs[65][0] = g_mirror_w;
#endif
            for (int t = 0; t < si->ntex && t < 64; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
            bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
        } else {
            float zero[8] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 32, 256), 32);
        }
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    {   // dynamic uniform buffers: their offsets out of the set (in binding order), the descriptors at offset 0
        uint32_t nd = 0, bind[MAX_BIND];
        for (int i = 0; i < n; i++) {
            if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) continue;
            uint32_t k = nd++;
            while (k > 0 && bind[k - 1] > w[i].dstBinding) { bind[k] = bind[k - 1]; if (dyn) dyn[k] = dyn[k - 1]; k--; }
            bind[k] = w[i].dstBinding;
            if (dyn) dyn[k] = (uint32_t)bi[i].offset;
            bi[i].offset = 0;
        }
        if (ndyn) *ndyn = nd;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    // Draws of one material in a row write the same set over and over (same buffers / offsets / views / samplers): a
    // set written this submission with the same contents (two independent 64-bit hashes of them) is bound again
    // instead of allocating and writing another - the descriptor writes were a good part of the driver's time per
    // draw. Sets live as long as the submission's pools. LARECOMP_NO_SET_CACHE=1: off.
    {
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_SET_CACHE") != NULL;
        uint64_t h1 = (uint64_t)(uintptr_t)layout * 0x9E3779B97F4A7C15ull, h2 = (uint64_t)(uintptr_t)layout ^ 0xC2B2AE3D27D4EB4Full;
#define DS_MIX(v) do { uint64_t v_ = (uint64_t)(v); h1 = (h1 ^ v_) * 0x100000001B3ull; h1 ^= h1 >> 29; \
                       h2 = (h2 + v_) * 0xFF51AFD7ED558CCDull; h2 ^= h2 >> 33; } while (0)
        for (int i = 0; i < n; i++) {
            DS_MIX(w[i].dstBinding | (uint64_t)w[i].descriptorType << 32);
            if (w[i].pImageInfo) { DS_MIX((uintptr_t)w[i].pImageInfo->sampler); DS_MIX((uintptr_t)w[i].pImageInfo->imageView); DS_MIX(w[i].pImageInfo->imageLayout); }
            else { DS_MIX((uintptr_t)w[i].pBufferInfo->buffer); DS_MIX(w[i].pBufferInfo->offset); DS_MIX(w[i].pBufferInfo->range); }
        }
#undef DS_MIX
        uint64_t seq = vk_pending_seq();
        uint32_t slot = (uint32_t)(h1 ^ (h1 >> 32)) & 4095;
        if (!off && ds_set_cache[slot].seq == seq && ds_set_cache[slot].h1 == h1 && ds_set_cache[slot].h2 == h2) {
            prof_set_hits++;
            return ds_set_cache[slot].ds;
        }
        prof_set_miss++;
        uint64_t tw_ = prof > 0 ? plat_now_ns() : 0;
        ds = vk_alloc_set(layout);
        for (int i = 0; i < n; i++) w[i].dstSet = ds;
        if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
        if (prof > 0) prof_dsw += plat_now_ns() - tw_;
        ds_set_cache[slot].seq = seq, ds_set_cache[slot].h1 = h1, ds_set_cache[slot].h2 = h2, ds_set_cache[slot].ds = ds;
        return ds;
    }
#else
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    return ds;
#endif
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; uint64_t code_addr; bool warmed, warm_seen; } CsProg;

#if defined(__ANDROID__) || defined(__OHOS__)
// PanVK (faux123 v1.1.8, Mesa 26.3, Mali-G68, 2026-12-12): Bifrost's compiler never returns for some of the game's
// compute shaders - bi_find_loop_blocks spins, called from the register allocator (SSA or not: BIFROST_MESA_DEBUG=nossara
// the same), on the translator's switch in a loop. Each took a compile worker for good; ~105 s in all four were gone,
// every shader after that stayed unbuilt and the world black. The watchdog (watchdog.c) reports a compile over 10 s: a
// compute one is written to cache/panvk_cs_hangs.txt (its SPIR-V's hash), a new worker replaces the stuck one, and that
// shader isn't compiled again under PanVK - its dispatches are skipped. LARECOMP_PANVK_CS_HANGS=0: off.
#define CS_HANG_FILE "cache/panvk_cs_hangs.txt"
static pthread_mutex_t cs_hang_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t cs_hang[512];
static int cs_hang_n = -1;
static bool cs_hang_on(void) {
    static int on = -1;
    if (on < 0) {
        extern bool vk_driver_is_panvk(void);
        const char *e = getenv("LARECOMP_PANVK_CS_HANGS");
        on = (e ? atoi(e) != 0 : 1) && vk_driver_is_panvk();
    }
    return on;
}
static void cs_hang_load_locked(void) {
    if (cs_hang_n >= 0) return;
    extern const char *vk_driver_info(void);
    const char *drv = vk_driver_info();
    bool stale = false;
    cs_hang_n = panvk_cs_hangs_load(CS_HANG_FILE, drv, cs_hang, 512, &stale);
    if (stale)
        LOG("[compute] PanVK: cleared stale %s (driver changed to '%s')\n", CS_HANG_FILE, drv);
    if (cs_hang_n) LOG("[compute] PanVK: %d compute shader%s not compiled (they never finished before: %s)\n", cs_hang_n,
                       cs_hang_n == 1 ? "" : "s", CS_HANG_FILE);
}
static bool cs_hang_known(uint64_t h) {
    bool hit = false;
    pthread_mutex_lock(&cs_hang_lock);
    cs_hang_load_locked();
    for (int i = 0; i < cs_hang_n && !hit; i++) hit = cs_hang[i] == h;
    pthread_mutex_unlock(&cs_hang_lock);
    return hit;
}
static void *worker(void *a);
// (watchdog.c, its thread) a compile job noted with vk_wd_job_note has run for 10 s
void vk_job_stuck(uint64_t what) {
    if (!what || !cs_hang_on()) return;
    extern const char *vk_driver_info(void);
    const char *drv = vk_driver_info();
    pthread_mutex_lock(&cs_hang_lock);
    cs_hang_load_locked();
    bool known = false;
    for (int i = 0; i < cs_hang_n && !known; i++) known = cs_hang[i] == what;
    if (!known && cs_hang_n < 512) {
        cs_hang[cs_hang_n++] = what;
        panvk_cs_hangs_record(CS_HANG_FILE, drv, what);
    }
    pthread_mutex_unlock(&cs_hang_lock);
    LOG("[compute] PanVK: compute shader %016llx never finished compiling (Bifrost's loop finder): not compiled from now "
        "on (%s); a new compile worker takes the stuck one's place\n", (unsigned long long)what, CS_HANG_FILE);
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) == 0) {
        pthread_detach(t);
        pthread_mutex_lock(&jobs_lock);
        jobs_workers++;
        pthread_mutex_unlock(&jobs_lock);
    }
}
#endif

static void build_compute(void *arg) {
    CsProg *cp = arg;
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        if (cp->si) { free(cp->si->msl); cp->si->msl = NULL; }
        signal_build_done(&cp->p.state, 2);
        return;
    }
    BENCH_BUILD();
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    free(cp->si->msl); cp->si->msl = NULL;
    if (!spv) { signal_build_done(&cp->p.state, 2); return; }
#if defined(__ANDROID__) || defined(__OHOS__)
    uint64_t hang_h = 0;
    if (cs_hang_on()) {
        hang_h = hash_words(0xcbf29ce484222325ull, spv, n * sizeof *spv);
        if (!hang_h) hang_h = 1;
        if (cs_hang_known(hang_h)) {
            free(spv);
            signal_build_done(&cp->p.state, 2);
            return;
        }
    }
#endif
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    if (!m) {
        free(spv);
        signal_build_done(&cp->p.state, 2);
        return;
    }
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    long long mg0 = vk_mnow();
#if defined(__ANDROID__) || defined(__OHOS__)
    if (hang_h) vk_wd_job_note(t_wd_slot, hang_h);  // (a compile that doesn't come back: vk_job_stuck)
#endif
    VkResult r = pcache_create_compute(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &cp->pipe);
#if defined(__ANDROID__) || defined(__OHOS__)
    if (hang_h) vk_wd_job_note(t_wd_slot, 0);
#endif
    vk_mgrow_add(MG_CPIPE, mg0);
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS) atomic_fetch_add(&live_cpipes, 1);
    if (r != VK_SUCCESS || getenv("LARECOMP_LOG_CS_PIPELINES"))
        LOG("[compute] pipeline %llx: result %d, local %ux%ux%u, %zu SPIR-V words, %d bindings\n",
            (unsigned long long)cp->code_addr, r, cp->local[0], cp->local[1], cp->local[2], n, cp->p.nbinds);
    if (r != VK_SUCCESS && getenv("LARECOMP_SAVE_MSL")) {
        char path[1100];
        snprintf(path, sizeof path, "%s/build/glsl/%llx_cs.spv", rt_data_root(), (unsigned long long)cp->code_addr);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(spv, 4, n, f); fclose(f); }
    }
    vkDestroyShaderModule(g_vk.dev, m, NULL);
    free(spv);
    signal_build_done(&cp->p.state, r == VK_SUCCESS ? 1 : 2);  // (last: from here vk_exec_reset may free it)
}

static void cs_free(CsProg *cp) {
    if (cp->pipe) {
        long long mg0 = vk_mnow();
        vkDestroyPipeline(g_vk.dev, cp->pipe, NULL);
        vk_mgrow_add(MG_CPIPE, mg0);
        atomic_fetch_sub(&live_cpipes, 1);
    }
    if (cp->p.layout) vkDestroyPipelineLayout(g_vk.dev, cp->p.layout, NULL);
    if (cp->p.set_layout[0]) vkDestroyDescriptorSetLayout(g_vk.dev, cp->p.set_layout[0], NULL);
    maxwell_free(cp->si);  // (cp->p.vi: the same)
    free(cp);
}

// The compute index is read by the render thread and by the warm lane (compute_warm_job): its lock covers the slot only,
// not the translation that follows (the entry is in the index with state 0 meanwhile, as for any program being made).
static pthread_mutex_t compute_cache_lock = PTHREAD_MUTEX_INITIALIZER;

// warm: called on the warm lane (compute_warm_job): NULL for one already in the index, else translated and built on this
// thread (not queued to the workers), the program with its state set.
static CsProg *compute_program_ex(NvnProgram *np, const ShaderKey *slk, bool warm) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    uint64_t key = ss->code_addr;
    if (slk && slk->soft_linear) {
        key = hash_words(key, &slk->soft_linear, 4 * sizeof(uint64_t));
        if (!key) key = 1;
    }
    pthread_mutex_lock(&compute_cache_lock);
    VkObjectEntry *entry = vk_object_slot(&compute_cache, key);
    if (entry->object) {
        void *have = warm ? NULL : entry->object;
        pthread_mutex_unlock(&compute_cache_lock);
        return have;
    }
    CsProg *cp = calloc(1, sizeof *cp);
    cp->code_addr = ss->code_addr;
    cp->warmed = warm;
    entry->object = cp;
    pthread_mutex_unlock(&compute_cache_lock);
#if defined(__ANDROID__) || defined(__OHOS__)
    if (!warm) atomic_fetch_add_explicit(&cw_stat_cold, 1, memory_order_relaxed);
#endif
    pthread_mutex_lock(&translate_lock);  // (the translator's globals too: the translator thread sets them for graphics)
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
#if defined(__ANDROID__) || defined(__OHOS__)
    maxwell_no_int64 = !g_vk.shader_int64 || g_settings.shader_int32 || getenv("LARECOMP_VK_INT32") != NULL;
    maxwell_gmem_map_all = gcopy_mode || gwin_mode;
    maxwell_gmem_miss_log = gmem_miss_log_on();
    if (getenv("LARECOMP_GMISS_STAGES"))  // (a test: which stages log misses - 1 vertex, 2 fragment, 32 compute)
        maxwell_gmem_miss_stages = (unsigned)strtoul(getenv("LARECOMP_GMISS_STAGES"), NULL, 0);
    maxwell_brx_window = !getenv("LARECOMP_BRX_ALL_LABELS");
    maxwell_static_stacks = !getenv("LARECOMP_DYN_STACKS");
    maxwell_structured = structure_on();
    maxwell_struct_skips = !getenv("LARECOMP_NO_STRUCT_SKIPS");
    maxwell_no_switch = qcom_no_switch();
    maxwell_no_local_struct = qcom_no_switch() && !getenv("LARECOMP_QCOM_LOCAL");
    maxwell_native_half = !getenv("LARECOMP_BITWISE_HALF");
    maxwell_fast_minmax = !getenv("LARECOMP_SAFE_MATH");
#endif
    ShaderKey k = {0};
    k.glsl = 1;
    if (slk) {
        k.soft_linear = slk->soft_linear;
        k.soft_linear_mip = slk->soft_linear_mip;
        k.soft_linear_rep_u = slk->soft_linear_rep_u;
        k.soft_linear_rep_v = slk->soft_linear_rep_v;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    {   // Keep the cached binary lookup for graphics and Turnip; Qualcomm rejects it in large compute shaders.
        extern bool vk_driver_is_qualcomm(void);
        k.gmem_linear_lookup = vk_driver_is_qualcomm();
    }
#endif
    cp->si = maxwell_translate((const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000, STAGE_COMPUTE, &k);
    pthread_mutex_unlock(&translate_lock);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        signal_build_done(&cp->p.state, 2);
        return cp;
    }
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
#if defined(__ANDROID__) || defined(__OHOS__)
    if (sync_shaders() && !g_inline_steal) {
        WdMark wm = vk_wd_enter(WD_R_BUILD_WAIT, ss->code_addr);
        run_job(build_compute, cp);
        vk_wd_leave(wm);
        return cp;
    }
#endif
    if (warm) {
        build_compute(cp);
        return cp;
    }
    run_job(build_compute, cp);
    return cp;
}

static CsProg *compute_program(NvnProgram *np, const ShaderKey *slk) { return compute_program_ex(np, slk, false); }

// (vk_exec_reset) every compute program not still building freed, the index emptied
static int compute_reset(void) {
    int n = 0;
    pthread_mutex_lock(&compute_cache_lock);
    for (size_t i = 0; i < compute_cache.capacity; i++) {
        CsProg *cp = compute_cache.entries[i].object;
        if (cp && atomic_load(&cp->p.state) != 0) { cs_free(cp); n++; }
    }
    free(compute_cache.entries);
    compute_cache = (VkObjectCache){0};
    pthread_mutex_unlock(&compute_cache_lock);
    return n;
}

#if defined(__ANDROID__) || defined(__OHOS__)
static bool cs_writes_image(const ShaderInfo *si) {
    for (int i = 0; si && i < si->ntex; i++)
        if (si->tex[i].is_image) return true;
    return false;
}
#endif

#if defined(__ANDROID__) || defined(__OHOS__)
// ---- compute programs made ahead, off the frame path. A compute shader was translated and its pipeline made at its first
// dispatch: translation on the render thread, the pipeline (45-105 ms on Adreno, seconds for a large one on a cold cache)
// in a worker, the dispatch skipped meanwhile - effects and culling passes missing for those frames. The game hands its
// compute shaders over when it sets a program's shaders (objects.c set_shaders), long before most are dispatched: they are
// noted here (code address, control section, a hash of both to see that the memory is still what it was), and one at a time,
// while the workers and the translator are idle and the phone has memory, the warm lane (nice 10) translates one and makes
// its pipeline, the same CsProg a dispatch would make (compute_program_ex). Peanuts Native's compute warm-up, but its list is
// what the game sets, not a shader library. Default on for Adreno (Turnip and Qualcomm's driver), off elsewhere (Mali: the
// driver keeps memory for every pipeline); LARECOMP_CS_WARM=0/1 forces it, LARECOMP_CS_WARM_MAX (128) caps how many,
// LARECOMP_WARM_MEM_MB (1280) is the MemAvailable it waits above. [compute-warm] lines: how many, how long; the report
// (vk_shader_build_report) says how the first dispatches found them: hit (ready), late (still being made), cold (not warmed).
enum { CW_MAX = 512 };
typedef struct {
    uint64_t code, check;
    const uint8_t *control;
    uint32_t const_offset, const_size;
    uint8_t state;  // 0 noted, 1 queued or done, 2 forgotten
} CwEnt;
static CwEnt cw_ent[CW_MAX];
static unsigned cw_n, cw_scan;
static pthread_mutex_t cw_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int cw_inflight;
static bool cw_dead;
static uint64_t cw_last_frame;
static _Atomic unsigned cw_made, cw_had, cw_bad, cw_failed;
static _Atomic uint64_t cw_ns;
static unsigned cw_logged_made;

static uint64_t cw_check(uint64_t code, const uint8_t *control) {
    uint64_t h = hash_words(0xcbf29ce484222325ull, (const void *)(uintptr_t)code, 64);
    return hash_words(h, control + 0x6F0, 0x70);
}

void vk_compute_note(const NvnShaderStage *s) {
    if (!s || !s->code_addr || !s->control) return;
    pthread_mutex_lock(&cw_lock);
    bool have = false;
    for (unsigned i = 0; i < cw_n && !have; i++) have = cw_ent[i].code == s->code_addr && cw_ent[i].state != 2;
    if (!have && cw_n < CW_MAX) {
        CwEnt *e = &cw_ent[cw_n++];
        e->code = s->code_addr;
        e->control = s->control;
        e->const_offset = s->const_offset;
        e->const_size = s->const_size;
        e->check = cw_check(s->code_addr, s->control);
        e->state = 0;
    }
    pthread_mutex_unlock(&cw_lock);
}

void vk_compute_forget(uint64_t code) {
    pthread_mutex_lock(&cw_lock);
    for (unsigned i = 0; i < cw_n; i++)
        if (cw_ent[i].code == code && cw_ent[i].state == 0) cw_ent[i].state = 2;
    pthread_mutex_unlock(&cw_lock);
}

static void cw_reset(void) {  // (vk_exec_reset, workers drained: the guest's addresses mean nothing after a reboot)
    pthread_mutex_lock(&cw_lock);
    cw_n = cw_scan = 0;
    memset(cw_ent, 0, sizeof cw_ent);
    pthread_mutex_unlock(&cw_lock);
    atomic_store(&cw_inflight, 0);
    cw_last_frame = 0;
}

static bool cw_enabled(void) {
    static int on = -1;
    if (on < 0) {
        if (!g_vk.dev) return false;  // (the driver is not known yet)
        extern bool vk_driver_is_qualcomm(void);
        extern bool vk_driver_is_turnip(void);
        const char *e = getenv("LARECOMP_CS_WARM");
        on = e && *e ? atoi(e) != 0 : (vk_driver_is_qualcomm() || vk_driver_is_turnip());
        if (g_vk.exec_stats || sync_shaders()) on = 0;
        LOG("[compute-warm] %s (LARECOMP_CS_WARM)\n", on ? "on" : "off");
    }
    return on > 0;
}

static void compute_warm_job(void *arg) {
    unsigned idx = (unsigned)(uintptr_t)arg - 1;
    CwEnt e;
    pthread_mutex_lock(&cw_lock);
    e = cw_ent[idx];
    pthread_mutex_unlock(&cw_lock);
    uint64_t t0 = plat_now_ns();
    if (atomic_load_explicit(&jobs_abort, memory_order_acquire)) {
        atomic_fetch_add(&cw_bad, 1);
    } else if (cw_check(e.code, e.control) != e.check ||
               *(const uint32_t *)(e.control + 0x700) != e.const_offset || *(const uint32_t *)(e.control + 0x6FC) != e.const_size) {
        atomic_fetch_add(&cw_bad, 1);  // (the memory is not the shader it was: left alone)
    } else {
        NvnProgram np;
        memset(&np, 0, sizeof np);
        np.stages[5] = (NvnShaderStage){.stage = 5, .code_addr = e.code, .control = e.control,
                                        .const_offset = e.const_offset, .const_size = e.const_size};
        np.stage_mask = 1u << 5;
        CsProg *cp = compute_program_ex(&np, NULL, true);
        if (!cp) atomic_fetch_add(&cw_had, 1);
        else if (atomic_load(&cp->p.state) == 1) atomic_fetch_add(&cw_made, 1);
        else atomic_fetch_add(&cw_failed, 1);
    }
    atomic_fetch_add(&cw_ns, plat_now_ns() - t0);
    atomic_store_explicit(&cw_inflight, 0, memory_order_release);
}

// The render thread, once per submitted list: starts the next one when nothing else is building.
static void compute_warm_tick(void) {
    if (cw_dead || atomic_load_explicit(&cw_inflight, memory_order_acquire) || !cw_enabled()) return;
    uint64_t frame = renderer_present_count();
    if (frame < 120 || (cw_last_frame && frame - cw_last_frame < 2)) return;
    cw_last_frame = frame;
    int pick = -1;
    pthread_mutex_lock(&cw_lock);
    unsigned left = 0;
    for (unsigned i = cw_scan; i < cw_n; i++) {
        if (cw_ent[i].state != 0) {
            if (i == cw_scan) cw_scan++;
            continue;
        }
        left++;
        if (pick < 0) pick = (int)i;
    }
    unsigned cap = 128;
    const char *ce = getenv("LARECOMP_CS_WARM_MAX");
    if (ce && *ce) cap = (unsigned)strtoul(ce, NULL, 10);
    if (pick >= 0 && atomic_load(&cw_made) + atomic_load(&cw_had) + atomic_load(&cw_failed) >= cap) pick = -1;
    if (pick >= 0 && (!prewarm_workers_idle() || warm_lane_busy() || warm_mem_avail_mb() < warm_mem_floor_mb())) pick = -1;
    if (pick >= 0) cw_ent[pick].state = 1;
    pthread_mutex_unlock(&cw_lock);
    if (pick < 0) {
        unsigned made = atomic_load(&cw_made);
        if (!left && made != cw_logged_made && !atomic_load(&cw_inflight) && cw_logged_made < 1000000) {  // (the list is done: once per batch)
            cw_logged_made = made;
            LOG("[compute-warm] %u made ahead, %u already there, %u failed, %u memory changed or aborted, %.0f ms on the lane (%u noted)\n",
                made, atomic_load(&cw_had), atomic_load(&cw_failed), atomic_load(&cw_bad), atomic_load(&cw_ns) / 1e6, cw_n);
        }
        return;
    }
    atomic_store_explicit(&cw_inflight, 1, memory_order_release);
    if (!warm_lane_enqueue(compute_warm_job, (void *)(uintptr_t)(pick + 1))) {
        atomic_store_explicit(&cw_inflight, 0, memory_order_release);
        pthread_mutex_lock(&cw_lock);
        cw_ent[pick].state = 0;
        pthread_mutex_unlock(&cw_lock);
        if (!atomic_load_explicit(&jobs_abort, memory_order_acquire)) cw_dead = true;  // (no lane: nothing to warm with)
    }
}

static void warm_report(const char *where) {
    unsigned hit = atomic_exchange(&cw_stat_hit, 0), late = atomic_exchange(&cw_stat_late, 0), cold = atomic_exchange(&cw_stat_cold, 0);
    if (hit || late || cold || atomic_load(&cw_made))
        LOG("[compute-warm] (%s): first dispatches: %u ready, %u still being made, %u not made ahead; %u made ahead in %.0f ms on the lane\n",
            where ? where : "?", hit, late, cold, atomic_load(&cw_made), atomic_load(&cw_ns) / 1e6);
    prewarm_report(where);
}
#endif

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    {   extern uint64_t nvn_watch_texaddr(void);
        uint64_t wa = nvn_watch_texaddr();
        for (int i = 0; wa && i < 16; i++)
            if (st.sbuf[5][i].addr <= wa && wa < st.sbuf[5][i].addr + st.sbuf[5][i].size)
                LOG("[watch] frame %llu: dispatch %ux%ux%u cs %llx, storage buffer %d %llx+%llx\n", (unsigned long long)renderer_present_count(),
                    gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, i, (unsigned long long)st.sbuf[5][i].addr,
                    (unsigned long long)st.sbuf[5][i].size);
    }
    CsProg *cp = compute_program(st.program, NULL);
#if defined(__ANDROID__) || defined(__OHOS__)
    if (cp && cp->warmed && !cp->warm_seen) {  // (made ahead: was it there at its first dispatch?)
        cp->warm_seen = true;
        atomic_fetch_add_explicit(atomic_load(&cp->p.state) == 1 ? &cw_stat_hit : &cw_stat_late, 1, memory_order_relaxed);
    }
#endif
    if (cp && !atomic_load(&cp->p.state)) stat_skipped_building++;
    if (!cp || atomic_load(&cp->p.state) != 1) { stat_skipped++; return; }
    if (vk_any_format_no_linear()) {
        ShaderKey ck = {0};
        stage_fill_soft_linear(5, cp->si, &ck);
        if (ck.soft_linear) {
            CsProg *sl = compute_program(st.program, &ck);
            int sl_state = sl ? atomic_load(&sl->p.state) : 2;
            if (sl_state == 0) { stat_skipped_building++; stat_skipped++; return; }
            if (sl_state == 1) cp = sl;
        }
    }
    {   // LARECOMP_SKIP_CS=<code address hex>[,...] (debug): skip those compute shaders' dispatches, to see what they do;
        // "store": every one that stores to global memory
        static uint64_t skip[16];
        static int nskip = -1, skip_store;
        if (nskip < 0) {
            nskip = 0;
            const char *e = getenv("LARECOMP_SKIP_CS");
            if (e && !strcmp(e, "store")) skip_store = 1;
            else
                for (; e && *e && nskip < 16; e += *e == ',') skip[nskip++] = strtoull(e, (char **)&e, 16);
        }
        if (skip_store && cp->si->uses_gmem_store) { stat_skipped++; return; }
        for (int i = 0; i < nskip; i++)
            if (st.program->stages[5].code_addr == skip[i]) { stat_skipped++; return; }
    }
    if (cp->si->uses_gmem && getenv("LARECOMP_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    vk_end_pass();
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_bc_shadows_resolve(NULL, NULL, NULL, 0);  // (BC textures drawn into: decoded before anything outside a pass reads them)
#endif
    VkCommandBuffer cb = vk_cmd();
    bool chained = dchain && cb == dchain_cb && dchain_ok();
    bool owe_after = chained && dchain_after;
    if (chained) stat_dchained++;
    else vk_full_barrier(cb);
    dchain = false;
    dchain_after = owe_after;
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    bool cs_snapped = false, gcopied = false;
#if defined(__ANDROID__) || defined(__OHOS__)
    if (atomic_load_explicit(&gcopy_mode, memory_order_relaxed) && cp->si->uses_gmem_map)
        gcopy_prepare(1u << 5, cp->si->uses_gmem_store), gcopied = true;
    else if (cp->si->uses_gmem_map && cs_snap_wanted()) {
        if (dchain_after) { vk_full_barrier(cb); dchain_after = false; }  // (the snapshot's copy-back follows earlier stores)
        cs_snapped = cs_snap_prepare();
    }
#endif
    if (cp->si->uses_gmem_map && !cs_snapped && !gcopied) gfast_prepare(cb);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, gx, gy, gz);
    if (zihao_step1_on()) {  // (Zihao Step 1: compute between passes touches no pass attachment; its buffers / guest heap are
        // outside the texture graph. Recorded as an unknown-resource write so the frame's op stream still shows it.)
        uint64_t zr = zihao_step1_res_hash((uint64_t)st.program->stages[5].code_addr, 0, 0, 0, 0, 0, 0, 9);
        zihao_step1_frame_access(zr, 1);
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (cs_snapped) {
        cs_snap_finish(cb, cp->si->uses_gmem_store);
        if (cp->si->uses_gmem_store) vc_mark_sbufs(5), note_gmem_store(5);
        stat_dispatches++;
        dchain = false;
        dchain_cb = cb;
        return;
    }
#endif
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) {
#if defined(__ANDROID__) || defined(__OHOS__)
        bool gfast_handled = gfast_n > 0 || gfast_win.buffer != VK_NULL_HANDLE;
#endif
        gfast_finish(cb);
#if defined(__ANDROID__) || defined(__OHOS__)
        if (!gfast_handled && (cp->si->uses_gmem_store || cs_writes_image(cp->si))) {
            if (dchain_ok()) dchain_after = true;
            else vk_full_barrier(cb);
        }
#endif
    } else {
#if defined(__ANDROID__) || defined(__OHOS__)
        if (cp->si->uses_gmem_store || cs_writes_image(cp->si)) {
            if (dchain_ok()) dchain_after = true;
            else vk_full_barrier(cb);
        }
#endif
    }
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5), note_gmem_store(5);
    stat_dispatches++;
#if defined(__ANDROID__) || defined(__OHOS__)
    dchain = !gfast_n && vk_cmd() == cb && dchain_ok();
#endif
    dchain_cb = cb;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

static void draw_(CmdRec *r, bool indexed);
// (diagnosis: dark frames) the first skipped draws into a large target - which passes still skip while their shaders
// build: their target's size and whether it has depth
static void skip_note(const char *what) {
    static int n;
    NvnTexture *t = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
    if (!t || t->width < 640 || n >= 40) return;
    n++;
    LOG("[vk] frame %llu: a draw into %ux%u%s skipped (%s still building)\n", (unsigned long long)renderer_present_count(),
        t->width, t->height, st.rt.depth ? " with depth" : "", what);
}
// (debugging, from SavageWindRecomp's SAVAGEWIND_DEBUG_PICK, MIT) LARECOMP_DEBUG_PICK=<x>,<y>[;<x>,<y>...] (up to 4
// points, in the game's 1600x900 coordinates): in a debug frame each draw copies those pixels of its target afterwards
// (ending its pass), and vk_pick_report logs per point the draws that changed it ("[pick]": the last one is what the
// frame shows there). LARECOMP_DEBUG_PICK_RT=<i>: each pass's target i instead of the first (a G-buffer's other ones).
typedef struct { uint64_t vs, fs, hash; void *img; uint32_t w, h, fmt, no; } PickRec;
static struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; int n, npt, on, rt; int pt[4][2]; uint32_t draws; PickRec rec[4096]; } pick = {.on = -1};

static void pick_after_draw(void) {
    char file_pts[256] = "";
    if (pick.draws == 0) {  // (each debug frame: build/pick.txt, when there, in place of the variable - points picked
        FILE *f = fopen("build/pick.txt", "rb");  //  from a screenshot without starting again; adb can write build/)
        if (f) {
            file_pts[fread(file_pts, 1, sizeof file_pts - 1, f)] = 0;
            fclose(f);
            pick.on = -1, pick.npt = 0;
        }
    }
    if (pick.on < 0) {
        pick.on = 0;
        for (const char *e = file_pts[0] ? file_pts : getenv("LARECOMP_DEBUG_PICK"); e && *e && pick.npt < 4;) {
            if (sscanf(e, "%d,%d", &pick.pt[pick.npt][0], &pick.pt[pick.npt][1]) != 2) break;
            pick.npt++;
            e = strchr(e, ';');
            if (e) e++;
        }
        pick.on = pick.npt > 0;
        const char *rt = file_pts[0] ? strstr(file_pts, "rt=") : NULL;  // (pick.txt: "rt=<i>" anywhere after the points)
        rt = rt ? rt + 3 : getenv("LARECOMP_DEBUG_PICK_RT");
        pick.rt = rt ? atoi(rt) : 0;
        if (pick.rt < 0 || pick.rt > 7) pick.rt = 0;
    }
    pick.draws++;
    const int t = pick.rt;
    if (!pick.on || st.rt.ncolor <= t || !st.rt.color[t] || !st.rt.color[t]->backend || pick.n >= 4096) return;
    TexBackend *b = st.rt.color[t]->backend;
    if ((b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->samples > 1 || b->width < 64) return;
    if (!pick.buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096 * 4 * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                      .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &pick.buf, &pick.mem, &info));
        pick.ptr = info.pMappedData;
    }
    uint32_t layer = st.rt.has_cview[t] && (st.rt.cview[t].setmask & 2) ? st.rt.cview[t].min_layer : 0;
    uint32_t level = st.rt.has_cview[t] && (st.rt.cview[t].setmask & 1) ? st.rt.cview[t].base_level : 0;
    if (level >= b->levels || layer >= b->layers) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    for (int k = 0; k < pick.npt; k++) {
        uint32_t x = (uint32_t)pick.pt[k][0] * b->width / 1600 >> level, y = (uint32_t)pick.pt[k][1] * b->height / 900 >> level;
        memset(pick.ptr + ((size_t)pick.n * 4 + k) * 16, 0, 16);
        if (x >= level_extent(b->width, level) || y >= level_extent(b->height, level)) continue;
        VkBufferImageCopy c = {.bufferOffset = ((VkDeviceSize)pick.n * 4 + k) * 16,
                               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1},
                               .imageOffset = {(int32_t)x, (int32_t)y, 0}, .imageExtent = {1, 1, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, pick.buf, 1, &c);
    }
    PickRec *pr = &pick.rec[pick.n++];
    pr->vs = st.program->stages[0].code_addr;
    pr->fs = st.program->stages[1].code_addr;
    pr->hash = g_cur_fs_hash;
    pr->img = (void *)b->image;
    pr->w = b->width; pr->h = b->height; pr->fmt = st.rt.color[t]->format; pr->no = pick.draws;
}

void vk_pick_report(void) {
    if (!pick.n) return;
    renderer_flush();
    for (int k = 0; k < pick.npt; k++) {
        LOG("[pick] point %d (%d,%d of 1600x900): draws that changed it\n", k, pick.pt[k][0], pick.pt[k][1]);
        for (int i = 0; i < pick.n; i++) {
            const uint8_t *v = pick.ptr + ((size_t)i * 4 + k) * 16;
            int j = i - 1;  // the previous draw into the same image
            while (j >= 0 && pick.rec[j].img != pick.rec[i].img) j--;
            if (j >= 0 && !memcmp(v, pick.ptr + ((size_t)j * 4 + k) * 16, 16)) continue;
            const uint32_t *u = (const uint32_t *)v;
            LOG("[pick]   draw %u fs %llx hash %016llx vs %llx | target %ux%u f%#x [%p] | %08x %08x %08x %08x\n", pick.rec[i].no,
                (unsigned long long)pick.rec[i].fs, (unsigned long long)pick.rec[i].hash, (unsigned long long)pick.rec[i].vs,
                pick.rec[i].w, pick.rec[i].h, pick.rec[i].fmt, pick.rec[i].img, u[0], u[1], u[2], u[3]);
        }
    }
    pick.n = 0;
    pick.draws = 0;
}

// (C1, 2026-12-24) Whole-loop memo for the fragment-stage texture pre-resolution in draw_ (the loop feeding
// viewport/rscale + the fragment stage_set's pre_ii). LARECOMP_TEX_PRE_MEMO=1. One-entry per shader/texture state is
// not enough (draws interleave materials), so 16 direct-mapped slots keyed by a raw texture/state hash.
#define TEX_PRE_SLOTS 16
typedef struct {
    uint8_t valid;
    uint64_t seq, rh1, rh2;
    int ntex;
    VkDescriptorImageInfo fii[64];
    float sc[64][2];
    uint32_t wh[64][2];
} TexPreEnt;
static TexPreEnt tex_pre_memo[TEX_PRE_SLOTS];
static int tex_pre_memo_env = -1;
static int tex_pre_memo_on(void) {
    if (tex_pre_memo_env < 0) {
        const char *e = getenv("LARECOMP_TEX_PRE_MEMO");
        tex_pre_memo_env = e && *e && atoi(e) != 0;
        if (tex_pre_memo_env) LOG("[vk] fragment texture pre-loop memo: on (LARECOMP_TEX_PRE_MEMO)\n");
    }
    return tex_pre_memo_env;
}
static void tex_pre_raw_hash(ShaderInfo *fi, uint64_t *o1, uint64_t *o2) {
    uint64_t a = (uintptr_t)fi * 0x9E3779B97F4A7C15ull ^ 0x243F6A8885A308D3ull;
    uint64_t b = (uintptr_t)fi ^ 0x13198A2E03707344ull;
    ds_mix_pair(&a, &b, (uint64_t)vk_pending_seq());
    ds_mix_pair(&a, &b, (uintptr_t)st.tpool);
    ds_mix_pair(&a, &b, (uintptr_t)st.spool);
    ds_mix_pair(&a, &b, (uint64_t)vk_view_gen);
    ds_mix_pair(&a, &b, (uint64_t)tex_sc_gen[1]);
    ds_mix_pair(&a, &b, vk_frame_counter());
    ds_mix_alias_state(&a, &b);
    ds_mix_pair(&a, &b, (uint64_t)nfeedback);
    for (int k = 0; k < nfeedback && k < 4; k++) {
        ds_mix_pair(&a, &b, (uintptr_t)feedback_tex[k]);
        ds_mix_pair(&a, &b, (uintptr_t)feedback_view[k]);
        ds_mix_pair(&a, &b, (uintptr_t)feedback_snap[k]);
    }
    ds_mix_pair(&a, &b, (uintptr_t)scene_up.t);
    ds_mix_pair(&a, &b, (uintptr_t)scene_up.img);
    ds_mix_pair(&a, &b, (uintptr_t)scene_up.view);
    ds_mix_pair(&a, &b, (uint64_t)hash_words(0, &scene_up.sx, sizeof scene_up.sx) ^ hash_words(0, &scene_up.sy, sizeof scene_up.sy));
    ds_mix_pair(&a, &b, hash_words(0, &st.rt, sizeof st.rt));
    ds_mix_pair(&a, &b, hash_words(0, &up_fix, sizeof up_fix));
    for (int i = 0; i < 32; i++) ds_mix_pair(&a, &b, st.tex[1][i]);
    int nt = fi->ntex < 64 ? fi->ntex : 64;
    ds_mix_pair(&a, &b, (uint64_t)fi->ntex);
    for (int i = 0; i < nt; i++) {
        ShaderTexture *sx = &fi->tex[i];
        uint64_t h = shader_texture_handle(1, sx);
        ds_mix_pair(&a, &b, h);
        ds_mix_pair(&a, &b, (uint64_t)sx->type | ((uint64_t)(sx->shadow ? 1 : 0) << 8));
        uint32_t tic = (uint32_t)(h & 0xFFFFF), tsc = (uint32_t)(h >> 20) & 0xFFF;
        if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
            NvnTexEntry *fe = &((NvnTexEntry *)st.tpool->entries)[tic];
            ds_mix_pair(&a, &b, (uintptr_t)fe->tex);
            ds_mix_pair(&a, &b, fe->has_view ? 1u : 0u);
            if (fe->has_view) ds_mix_pair(&a, &b, hash_words(0, &fe->view, sizeof fe->view));
            if (fe->tex) {
                ds_mix_pair(&a, &b, (uintptr_t)fe->tex->backend);
                ds_mix_pair(&a, &b, (uint64_t)fe->tex->width | ((uint64_t)fe->tex->height << 32));
                ds_mix_pair(&a, &b, (uint64_t)fe->tex->format);
            }
        }
        if (h && st.spool && tsc < (uint32_t)st.spool->count) {
            NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
            ds_mix_pair(&a, &b, hash_words(0, sd, sizeof *sd));
        }
    }
    *o1 = a; *o2 = b;
}
// (Batch 8 LARECOMP_FRAG_TEX_REUSE) Direct one-entry memo for fragment texture pre-resolution: consecutive draws with
// the same fragment shader and raw texture handles (the common material run) reuse the resolved descriptors, scales
// and texel sizes instead of calling texture_info for every texture. Contrast TEX_PRE_MEMO's hash-based table.
typedef struct {
    int valid;
    ShaderInfo *fi;
    uint64_t seq;
    uint32_t view_gen, tex_sc_gen;
    const void *tpool, *spool, *scene_t, *scene_view;
    float scene_sx, scene_sy;
    int nfeedback, naliases, ntex;
    uint64_t fb_tex[4], fb_snap[4];
    uint64_t th[64];
    VkDescriptorImageInfo fii[64];
    float sc[64][2];
    uint32_t wh[64][2];
} FragTexLast;
static FragTexLast frag_tex_last;
static int frag_tex_reuse_env = -1;
static int frag_tex_reuse_on(void) {
    if (frag_tex_reuse_env < 0) {
        const char *e = getenv("LARECOMP_FRAG_TEX_REUSE");
        frag_tex_reuse_env = e && *e && atoi(e) != 0;
        if (frag_tex_reuse_env) LOG("[vk] fragment texture direct reuse enabled (LARECOMP_FRAG_TEX_REUSE)\n");
    }
    return frag_tex_reuse_env;
}
static int frag_tex_last_match(FragTexLast *m, ShaderInfo *fi, int n, uint64_t *th_out) {
    if (!m->valid || m->fi != fi || m->seq != vk_pending_seq() || m->ntex != n ||
        m->view_gen != (uint32_t)vk_view_gen || m->tex_sc_gen != (uint32_t)tex_sc_gen[1] ||
        m->tpool != (const void *)st.tpool || m->spool != (const void *)st.spool ||
        m->nfeedback != nfeedback || m->naliases != naliases ||
        m->scene_t != (const void *)scene_up.t || m->scene_view != (const void *)scene_up.view ||
        m->scene_sx != scene_up.sx || m->scene_sy != scene_up.sy) return 0;
    for (int k = 0; k < nfeedback && k < 4; k++)
        if (m->fb_tex[k] != (uint64_t)(uintptr_t)feedback_tex[k] || m->fb_snap[k] != (uint64_t)(uintptr_t)feedback_snap[k]) return 0;
    for (int i = 0; i < n; i++) {
        uint64_t h = shader_texture_handle(1, &fi->tex[i]);
        th_out[i] = h;
        if (m->th[i] != h) return 0;
    }
    return 1;
}
static void frag_tex_last_store(FragTexLast *m, ShaderInfo *fi, int n, const uint64_t *th, const VkDescriptorImageInfo *fii) {
    memset(m, 0, sizeof *m);
    m->valid = 1; m->fi = fi; m->seq = vk_pending_seq(); m->ntex = n;
    m->view_gen = (uint32_t)vk_view_gen; m->tex_sc_gen = (uint32_t)tex_sc_gen[1];
    m->tpool = st.tpool; m->spool = st.spool; m->nfeedback = nfeedback; m->naliases = naliases;
    m->scene_t = scene_up.t; m->scene_view = scene_up.view; m->scene_sx = scene_up.sx; m->scene_sy = scene_up.sy;
    for (int k = 0; k < nfeedback && k < 4; k++)
        m->fb_tex[k] = (uint64_t)(uintptr_t)feedback_tex[k], m->fb_snap[k] = (uint64_t)(uintptr_t)feedback_snap[k];
    for (int i = 0; i < n; i++) {
        m->th[i] = th[i]; m->fii[i] = fii[i];
        m->sc[i][0] = tex_sc[1][i][0]; m->sc[i][1] = tex_sc[1][i][1];
        m->wh[i][0] = tex_wh[1][i][0]; m->wh[i][1] = tex_wh[1][i][1];
    }
}
static void fragment_tex_pre(ShaderInfo *fi, VkDescriptorImageInfo *fii) {
    int n = fi->ntex < 64 ? fi->ntex : 64;
    uint64_t th[64];
    int fres = frag_tex_reuse_on();
    if (fres && frag_tex_last_match(&frag_tex_last, fi, n, th)) {
        for (int i = 0; i < n; i++) {
            fii[i] = frag_tex_last.fii[i];
            tex_sc_store(1, i, frag_tex_last.sc[i][0], frag_tex_last.sc[i][1], frag_tex_last.wh[i][0], frag_tex_last.wh[i][1]);
        }
        return;
    }
    if (!tex_pre_memo_on()) {
        for (int i = 0; i < n; i++) {
            float sc[2]; uint32_t wh[2];
            texture_info(1, fi, i, &fii[i], sc, wh);
            tex_sc_store(1, i, sc[0], sc[1], wh[0], wh[1]);
        }
        if (fres) {
            for (int i = 0; i < n; i++) th[i] = shader_texture_handle(1, &fi->tex[i]);
            frag_tex_last_store(&frag_tex_last, fi, n, th, fii);
        }
        return;
    }
    uint64_t rh1, rh2;
    tex_pre_raw_hash(fi, &rh1, &rh2);
    uint64_t seq = vk_pending_seq();
    uint32_t idx = (uint32_t)((rh1 ^ (rh1 >> 32) ^ (rh2 >> 7)) & (TEX_PRE_SLOTS - 1));
    TexPreEnt *e = &tex_pre_memo[idx];
    int hit = e->valid && e->seq == seq && e->rh1 == rh1 && e->rh2 == rh2 && e->ntex == fi->ntex;
    if (hit && !raw_verify_on()) {
        for (int i = 0; i < n; i++) {
            fii[i] = e->fii[i];
            tex_sc_store(1, i, e->sc[i][0], e->sc[i][1], e->wh[i][0], e->wh[i][1]);
        }
        if (fres) {
            for (int i = 0; i < n; i++) th[i] = shader_texture_handle(1, &fi->tex[i]);
            frag_tex_last_store(&frag_tex_last, fi, n, th, fii);
        }
        return;
    }
    VkDescriptorImageInfo tmp[64];
    float tsc_[64][2]; uint32_t twh_[64][2];
    for (int i = 0; i < n; i++) {
        texture_info(1, fi, i, &tmp[i], tsc_[i], twh_[i]);
        tex_sc_store(1, i, tsc_[i][0], tsc_[i][1], twh_[i][0], twh_[i][1]);
        fii[i] = tmp[i];
    }
    if (hit) {
        int bad = 0, bi = -1, bf = -1;
        for (int i = 0; i < n; i++) {
            if (tmp[i].sampler != e->fii[i].sampler) { bad = 1; bi = i; bf = 0; break; }
            if (tmp[i].imageView != e->fii[i].imageView) { bad = 1; bi = i; bf = 1; break; }
            if (tmp[i].imageLayout != e->fii[i].imageLayout) { bad = 1; bi = i; bf = 2; break; }
            if (memcmp(&tsc_[i], &e->sc[i], sizeof tsc_[i]) != 0) { bad = 1; bi = i; bf = 3; break; }
            if (memcmp(&twh_[i], &e->wh[i], sizeof twh_[i]) != 0) { bad = 1; bi = i; bf = 4; break; }
        }
        if (cpu_probe_on() && bad) cp.raw_verify_bad++;
        if (bad) {
            static uint64_t logged;
            if (logged++ < 8) {
                LOG("[texpreverify] MISMATCH n %d rh %016llx/%016llx slot %d field %d\n", n, (unsigned long long)rh1,
                    (unsigned long long)rh2, bi, bf);
            }
        }
    }
    if (fi->ntex <= 64) {
        e->valid = 1; e->seq = seq; e->rh1 = rh1; e->rh2 = rh2; e->ntex = fi->ntex;
        memcpy(e->fii, tmp, n * sizeof tmp[0]);
        memcpy(e->sc, tsc_, n * sizeof tsc_[0]);
        memcpy(e->wh, twh_, n * sizeof twh_[0]);
    } else e->valid = 0;
    if (fres) {
        for (int i = 0; i < n; i++) th[i] = shader_texture_handle(1, &fi->tex[i]);
        frag_tex_last_store(&frag_tex_last, fi, n, th, fii);
    }
}

static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    draw_(r, indexed);
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;
// LARECOMP_TRSW=<MW_PERF_* mask> (shader.h: 1 NMINMAX, 2 IPA, 4 VSTRIM - MHGU gu-native's translator switches): the
// programs drawn translated with them (ShaderKey.perf: programs of their own). LARECOMP_AB=<frames>:trsw alternates
// them in one run - side 1 the mask, side 0 none. By default IPA + VSTRIM on Mali (vendor 0x13B5); off elsewhere;
// LARECOMP_TRSW=0 turns it off.
static uint8_t trsw_perf(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("LARECOMP_TRSW");
        m = e ? (int)(strtol(e, NULL, 0) & 7) : g_vk.props.vendorID == 0x13B5 ? (MW_PERF_IPA | MW_PERF_VSTRIM) : 0;
        if (m) LOG("[vk] shaders: translator switches %d (NMINMAX %d, IPA %d, VSTRIM %d)%s\n", m, m & 1, m >> 1 & 1, m >> 2 & 1,
                   vk_ab("trsw") >= 0 ? ", alternated (LARECOMP_AB)" : "");
    }
    if (!m) return 0;
    return AB("trsw") == 0 ? 0 : (uint8_t)m;
}
// LARECOMP_G2=<mask>: G2 shader GLSL cleanups (shader.h: 1 TSIZE hoist, 2 CFOLD, 4 NOTINT). Separate bits from TRSW.
static uint8_t g2_perf(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("LARECOMP_G2");
        int g = e && *e ? (int)(strtol(e, NULL, 0) & 7) : 0;
        m = (g & 1 ? MW_PERF_TSIZE : 0) | (g & 2 ? MW_PERF_CFOLD : 0) | (g & 4 ? MW_PERF_NOTINT : 0);
        if (m) LOG("[vk] shaders: G2 mask 0x%02x (TSIZE %d, CFOLD %d, NOTINT %d)\n", m, g & 1, (g >> 1) & 1, (g >> 2) & 1);
    }
    return (uint8_t)m;
}
// pass debugger (passdbg.c), NVN side: an NVN "pass" is a run of consecutive draws with the same render-target set.
// Called (when passdbg_watch()) before a draw is checked; opens a new passdump pass when the target set changed.
static void pd_nvn_pass_note(void) {
    static NvnTexture *c0[8], *d0;
    static int n0 = -1;
    int nc = st.rt.ncolor;
    if (nc > 8) nc = 8;
    bool same = n0 == nc && d0 == st.rt.depth;
    if (same)
        for (int i = 0; i < nc; i++)
            if (c0[i] != st.rt.color[i]) { same = false; break; }
    if (same && passdbg_pass_open()) return;  // (passdbg_pass_open: a new armed frame starts a pass of its own)
    n0 = nc;
    d0 = st.rt.depth;
    for (int i = 0; i < 8; i++) c0[i] = i < nc ? st.rt.color[i] : NULL;
    PassdbgAtt col[8];
    memset(col, 0, sizeof col);
    int n = nc;
    while (n > 0 && !st.rt.color[n - 1]) n--;
    for (int i = 0; i < n; i++) {
        NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        col[i].tex = t;
        col[i].w = (int)t->width;
        col[i].h = (int)t->height;
        col[i].fmt = t->format;
        col[i].vk = (uint32_t)vk_format(rt_format(i));
    }
    PassdbgAtt dep;
    memset(&dep, 0, sizeof dep);
    if (st.rt.depth) {
        NvnTexture *t = st.rt.depth;
        dep.tex = t;
        dep.w = (int)t->width;
        dep.h = (int)t->height;
        dep.fmt = t->format;
        dep.vk = (uint32_t)vk_format(t->format);
    }
    passdbg_pass_begin(n, col, st.rt.depth ? &dep : NULL);
}

static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { stat_skipped++; return; }
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.perf = fkey.perf = trsw_perf() | g2_perf();
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind_key(rt_format(i));
#if defined(__ANDROID__) || defined(__OHOS__)
    if (gmem_miss_log_on())  // (copy mode: early depth tests for the shaders that log misses - ShaderKey)
        fkey.no_ds_write = !st.rt.depth || !((st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)));
#endif
    bool keep = false;  // (a target built once and kept: wait for the shader and pipeline - wait_built_job)
    {   // (the same targets as the previous draw, same frame: their answer again - reading 6 texture objects a draw
        // showed up)
        static NvnTexture *kc[8], *kd;
        static int kn = -1;
        static bool kkeep;
        static uint64_t kframe = ~0ull;
        uint64_t frame = renderer_present_count();
        if (kn != st.rt.ncolor || memcmp(kc, st.rt.color, sizeof kc) || kd != st.rt.depth || kframe != frame) {
            kn = st.rt.ncolor;
            memcpy(kc, st.rt.color, sizeof kc);
            kd = st.rt.depth;
            kframe = frame;
            kkeep = !st.rt.depth && st.rt.ncolor && wait_no_depth();
            for (int i = 0; i < st.rt.ncolor; i++) {  // (every target: rt_one_off records each one's frame)
                bool once = rt_one_off(st.rt.color[i], frame);
                kkeep |= rt_is_persistent(st.rt.color[i]) | (once && !st.rt.depth);
            }
        }
        keep = kkeep;
    }
    ShaderKey vbase = vkey, fbase = fkey;
    bool masks_done = false;
    if (vk_any_format_no_linear() && last_prog && atomic_load(&last_prog->state) == 1 &&
        last_prog->code[0] == st.program->stages[0].code_addr && last_prog->code[1] == st.program->stages[1].code_addr) {
        stage_fill_soft_linear(0, last_prog->vi, &vkey);
        stage_fill_soft_linear(1, last_prog->fi, &fkey);
        masks_done = true;
    }
    Prog *pr = get_program(st.program, &vkey, &fkey, keep && urgent_shaders_on());
    if (pr && keep) wait_built_job(&pr->state, &pr->urgent, pr, pr->code[1]);
    if (masks_done && (vkey.soft_linear || fkey.soft_linear) && (!pr || atomic_load(&pr->state) == 2)) {
        vkey = vbase;
        fkey = fbase;
        pr = get_program(st.program, &vkey, &fkey, keep && urgent_shaders_on());
        if (pr && keep) wait_built_job(&pr->state, &pr->urgent, pr, pr->code[1]);
    }
    if (pr && !atomic_load(&pr->state)) stat_skipped_building++;
    if (!pr || atomic_load(&pr->state) != 1) {
        stat_skipped++;
        skip_note("shader");
        if (pr && !atomic_load(&pr->state)) prog_bump(pr);
        return;
    }
    if (!masks_done && vk_any_format_no_linear()) {
        ShaderKey vk2 = vkey, fk2 = fkey;
        stage_fill_soft_linear(0, pr->vi, &vk2);
        stage_fill_soft_linear(1, pr->fi, &fk2);
        if (vk2.soft_linear || fk2.soft_linear) {
            Prog *sl = get_program(st.program, &vk2, &fk2, keep && urgent_shaders_on());
            if (sl && keep) wait_built_job(&sl->state, &sl->urgent, sl, sl->code[1]);
            int sl_state = sl ? atomic_load(&sl->state) : 2;
            if (sl_state == 0) { stat_skipped_building++; stat_skipped++; skip_note("shader"); return; }
            if (sl_state == 1) { vkey = vk2; fkey = fk2; pr = sl; }
        }
    }
    uint64_t pt_prog_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre_prog += pt_prog_ - prof_tp_;
    uint64_t pt_fsh_ = 0, pt_early_ = 0, pt_rt_ = 0, pt_fb_ = 0, pt_pass_ = 0;
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
#if defined(__ANDROID__) || defined(__OHOS__)
            // (memoized per shader address, checked against a copy of its bytes: the byte-serial hash on every
            // fragment-shader change was ~40% of draw_)
            // (1024 slots: BOTW draws a few hundred fragment shaders a frame, and 64 kept colliding)
            static struct { uint64_t addr, hash; uint8_t code[0x200]; } fsh[1024];
            const void *code = (const void *)(uintptr_t)(fs + 0x30);
            unsigned i = (unsigned)((fs * 0x9E3779B97F4A7C15ull) >> 54);
            if (!fs) last_hash = 0;
            else if (fsh[i].addr == fs && !memcmp(fsh[i].code, code, 0x200)) last_hash = fsh[i].hash;
            else {
                last_hash = hmix(1469598103934665603ull, code, 0x200);
                fsh[i].addr = fs, fsh[i].hash = last_hash;
                memcpy(fsh[i].code, code, 0x200);
            }
#else
            last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
#endif
        }
        static uint64_t skip[128];  // (bisecting a frame's shaders: many at once)
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 128;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',' || *p == '+') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { stat_skipped++; return; }
        {   // Video > Shadows off (g_settings.shadows; LARECOMP_SHADOWS=0 / 1 over it): the draws of a depth-only pass into a
            // target outside the 3D scene's skipped - the shadow maps. In BOTW 1.8.2 that is one target, the sun's
            // cascades (896x896, 3 layers): no depth pre-pass or occlusion pass matched, and with them gone the scene
            // is evenly lit. Mostly a look; it pays on a phone at its limit. A/B in one run (LARECOMP_AB=60:shadow, drawn
            // on side B), Adreno 750, 720p: at 30 fps GPU -0.8 ms, the same power; at 60 fps (GPU-bound) 55.4 -> 59.3 fps,
            // GPU 18.3 -> 15.5 ms, render thread 17.0 -> 13.3 ms.
            static int env = -2;
            if (env == -2) env = getenv("LARECOMP_SHADOWS") ? atoi(getenv("LARECOMP_SHADOWS")) != 0 : -1;
            if (!(env >= 0 ? env : g_settings.shadows) && AB("shadow") != 1 &&
                st.rt.ncolor == 0 && st.rt.depth && vk_texture_scale_group(st.rt.depth) != RS_SCENE) {
                stat_skipped++;
                return;
            }
        }
        pt_fsh_ = prof ? SDL_GetTicksNS() : 0;
        if (prof) prof_pre_fshash += pt_fsh_ - pt_prog_;
        {   // LARECOMP_SKIPVS=1 (diagnosis): build/skipvs.txt lists vertex shader code addresses ("3da039b00,3da258600";
            // empty: none) whose draws are skipped - re-read twice a second, so a draw can be found by toggling it while
            // the game runs
            static uint64_t vskip[32], vskip_frame = ~0ull;
            static int nvskip, vskip_on = -1;
            if (vskip_on < 0) vskip_on = getenv("LARECOMP_SKIPVS") != NULL;
            uint64_t now = renderer_present_count();
            if (vskip_on && now / 15 != vskip_frame) {
                vskip_frame = now / 15;
                char buf[512] = "";
                FILE *f = fopen("build/skipvs.txt", "rb");
                if (f) { buf[fread(buf, 1, sizeof buf - 1, f)] = 0; fclose(f); }
                int n = 0;
                for (const char *p = buf; *p && n < 32;) {
                    while (*p && !isxdigit((unsigned char)*p)) p++;
                    if (!*p) break;
                    vskip[n++] = strtoull(p, (char **)&p, 16);
                }
                if (n != nvskip) LOG("[vk] skipvs: %d vertex shaders skipped\n", n);
                nvskip = n;
            }
            for (int i = 0; i < nvskip; i++)
                if (st.program->stages[0].code_addr == vskip[i]) { stat_skipped++; return; }
        }
        {   // LARECOMP_LOG_FS_VB=<fs hash>:<stream> (diagnosis): that vertex stream's first 4 floats for the first draw of
            // that fragment shader each frame, as the draw reads them (beside LARECOMP_LOG_FS_CB: a per-instance
            // value and a constant that should change in the same frame)
            static uint64_t want = ~0ull, last_frame = ~0ull;
            static int ws;
            if (want == ~0ull) {
                const char *e = getenv("LARECOMP_LOG_FS_VB");
                unsigned long long h;
                want = e && sscanf(e, "%llx:%d", &h, &ws) == 2 ? h : 0;
            }
            if (want && last_hash == want && renderer_present_count() != last_frame && ws >= 0 && ws < 16 &&
                st.vbuf[ws].addr && st.vbuf[ws].size >= 16) {
                last_frame = renderer_present_count();
                const float *v = (const float *)(uintptr_t)st.vbuf[ws].addr;
                LOG("[fsvb] frame %llu stream %d %llx: %g %g %g %g\n", (unsigned long long)last_frame, ws,
                    (unsigned long long)st.vbuf[ws].addr, v[0], v[1], v[2], v[3]);
            }
        }
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        {   // LARECOMP_COUNT_FS=<fs hash> (diagnosis): that fragment shader's draws a frame, logged when the count changes
            // (#168: do the ground's leaves stop being drawn, or get drawn somewhere else?)
            static uint64_t want = ~0ull, frame = ~0ull;
            static unsigned n, last_n = ~0u;
            if (want == ~0ull) want = getenv("LARECOMP_COUNT_FS") ? strtoull(getenv("LARECOMP_COUNT_FS"), NULL, 16) : 0;
            if (want) {
                uint64_t f = renderer_present_count();
                if (f != frame) {
                    if (n != last_n) LOG("[fscount] frame %llu: %u draws\n", (unsigned long long)frame, n);
                    last_n = n, n = 0, frame = f;
                }
                if (last_hash == want) n++;
            }
        }
        g_cur_fs_hash = last_hash;
        {   // pass debugger (passdbg.c): record the draw into an armed frame's passdump, skipfs / attctl (hot reload)
            if (passdbg_watch()) {
                uint64_t pd_vs = passdbg_key(st.program->stages[0].code_addr);
                uint64_t pd_fs = last_hash;
                // b267: also outside an armed frame - drawctl "p<id>:..." needs the live pass numbering (run of draws
                // with the same render-target set), same rule and same call order as the armed dump recording
                pd_nvn_pass_note();
                if (passdbg_armed()) {
                    NvnTexture *pdt0 = st.rt.color[0];
                    PassdbgGeom pd_g = {st.viewport[0][0], st.viewport[0][1], st.viewport[0][2], st.viewport[0][3],
                                        st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3],
                                        pdt0 ? (uint32_t)pdt0->width : 0u, pdt0 ? (uint32_t)pdt0->height : 0u};
                    passdbg_draw(pd_vs, pd_fs, st.color_state[0], st.channel_mask, (uint32_t)r->x[2], &pd_g);
                }
                if (passdbg_skip_fs(pd_fs)) {
                    stat_skipped++;
                    skip_note("passdbg");
                    return;
                }
                uint32_t am = passdbg_att_mask(pd_fs);
                if (am != g_pd_attctl) {
                    g_pd_attctl = am;
                    pipeline_dirty = true;  // (the write mask is part of the pipeline key)
                }
            } else if (g_pd_attctl) {
                g_pd_attctl = 0;
                pipeline_dirty = true;
            }
        }
        {   // Video > Effects (settings.h; effects.h: the programs, SavageWindRecomp's): an effect turned off has its draws
            // skipped - Bloom: its targets cleared instead, so the glow added over the scene is black; Ambient occlusion:
            // its last pass's target cleared to 1 (unoccluded), so the composite reads none. Less GPU work for a flatter
            // picture: for phones at their GPU's limit (Mali). LARECOMP_AB=<frames>:bloom / dof / ao / lights / shafts,
            // or :fx for all five (measuring): the effect drawn on side B even while it is off. Each effect's first draw
            // found is logged once ("[fx] ..."): its programs are in this game version.
            const uint64_t h = last_hash;
#define FX_DRAWN(name) (AB(name) == 1 || AB("fx") == 1)
            static unsigned fx_seen;
#define FX_SEEN(bit, name) \
    do { if (!(fx_seen & (bit))) fx_seen |= (bit), LOG("[fx] %s: its draws found (fs %016llx)\n", name, (unsigned long long)h); } while (0)
            if (!g_settings.bloom && !FX_DRAWN("bloom")) {
                bool bloom = false;
                for (int i = 0; i < st.rt.ncolor; i++) {
                    NvnTexture *t = st.rt.color[i];
                    if (t && fx_bloom_target(h, t->target, t->format, t->width, t->height, t->samples)) {
                        static const float zero[4];
                        clear(i, 0, zero, 0xF, false, 0, false, 0, 0);
                        bloom = true;
                    }
                }
                if (bloom) { FX_SEEN(1, "bloom"); stat_skipped++; return; }
            }
            if (!g_settings.depth_of_field && h == FX_DOF_BLUR && !FX_DRAWN("dof")) {
                FX_SEEN(2, "depth of field");
                stat_skipped++;
                return;
            }
            if (!g_settings.ambient_occlusion && (h == FX_AO_DRAW || h == FX_AO_BLUR || h == FX_AO_LAST) && !FX_DRAWN("ao")) {
                FX_SEEN(4, "ambient occlusion");
                if (h == FX_AO_LAST && st.rt.ncolor > 0 && st.rt.color[0]) {
                    static const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                    clear(0, 0, one, 0xF, false, 0, false, 0, 0);
                }
                stat_skipped++;
                return;
            }
            if (!g_settings.local_lights && h == FX_LOCAL_LIGHTS && !FX_DRAWN("lights")) {
                FX_SEEN(8, "lamp and torch light");
                stat_skipped++;
                return;
            }
            if (!g_settings.light_shafts && h == FX_LIGHT_SHAFTS && !FX_DRAWN("shafts")) {
                FX_SEEN(16, "light shafts");
                stat_skipped++;
                return;
            }
#undef FX_SEEN
#undef FX_DRAWN
        }
        {   // Widescreen: a menu's layout pane that shows a picture of the world (the blurred world behind the pause
            // menu: a copy of the scene, a target widened to the window's shape) widens with it - drawn in the middle
            // 16:9 part, its sides were black
            extern bool widescreen_ui_centred(void);
            g_wide_backdrop = false;
            NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL, *t;
            float sx, sy;
            bool rt_out = rt && vk_texture_scale_group(rt) == RS_OUT;
            if (rt_out && widescreen_ui_centred() && pr->fi && pr->fi->ntex &&
                (t = shader_texture_object(1, &pr->fi->tex[0])) && t->target == 1) {
                renderer_texture_scale(t, &sx, &sy);
                g_wide_backdrop = sx > sy * 1.01f || sx < sy * 0.99f;
            }
            // A menu layout's pane or text, clipped to the 16:9 screen's part (scissor_rect): the pages slide in and out
            // past its sides when the menu turns to another (Inventory, System), and on the wide screen those sides
            // showed them (2026-10-28) - not the panes as wide as the layout (the bars across the top and bottom, the
            // dimming) nor the pictures of the widened world (the blurred world, the 3D Link) where they sit centred -
            // the page layer slides off the middle with the page (its next page showed past the screen's side)
            g_off_layout = false;
            const Range *u = &st.ubuf[0][0];
            if (rt_out && widescreen_ui_centred() && u->addr && u->size >= 64) {
                // (text: one matrix, its constants shorter than a pane's - the labels, not clipped, slid past the sides)
                const float *f = (const float *)(uintptr_t)u->addr;
                bool layout = f[12] == 0 && f[13] == 0 && f[14] == -1.0f;
                bool picture = g_wide_backdrop && u->size >= 0x230 && fabsf(f[19]) < 1.0f;
                g_off_layout = layout && (f[15] > 1.0f || (f[15] == 0 && u->size >= 0x230 && !picture && !full_width_window(f)));
            }
            {   // LARECOMP_LOG_MENUCLIP=1 (diagnosis): the layout draws of the frames where a pane sits past the 16:9 sides
                static int on = -1;
                if (on < 0) on = getenv("LARECOMP_LOG_MENUCLIP") != NULL;
                const float *f = u->addr && u->size >= 0x230 ? (const float *)(uintptr_t)u->addr : NULL;
                extern bool framepace_in_menu(void);
                if (on && rt && f && f[12] == 0 && f[13] == 0 && f[14] == -1.0f && (fabsf(f[19]) > 500.0f || f[15] > 1.0f)) {
                    static uint64_t fr;
                    static int n;
                    if (fr != renderer_present_count()) fr = renderer_present_count(), n = 0;
                    if (n++ < 40)
                        LOG("[mclip] frame %llu fs %016llx rt %ux%u group %d x %.1f w15 %.2f off %d menu %d wide %d\n",
                            (unsigned long long)fr, (unsigned long long)last_hash, rt->width, rt->height,
                            (int)vk_texture_scale_group(rt), f[19], f[15], g_off_layout, framepace_in_menu(), g_wide_backdrop);
                }
            }
        }
        {   // LARECOMP_LOG_FSHASH_FROM=<frame>: each fragment shader drawn from that frame on, once (with its target)
            static long from = -2;
            if (from == -2) from = getenv("LARECOMP_LOG_FSHASH_FROM") ? atol(getenv("LARECOMP_LOG_FSHASH_FROM")) : -1;
            if (from >= 0 && (long)renderer_present_count() >= from) {
                static uint64_t seen[512];
                static int nseen;
                bool f = false;
                for (int i = 0; i < nseen; i++) f |= seen[i] == last_hash;
                if (!f && nseen < 512) {
                    seen[nseen++] = last_hash;
                    NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
                    LOG("[fsnew] frame %llu fs %016llx code %llx vs %llx rt %d %ux%u depth %d poly %02x%02x\n",
                        (unsigned long long)renderer_present_count(), (unsigned long long)last_hash, (unsigned long long)fs,
                        (unsigned long long)st.program->stages[0].code_addr, st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                        st.rt.depth != NULL, st.poly[0], st.poly[1]);
                }
            }
        }
        {   // (LARECOMP_WATCH_TEXADDR + LARECOMP_WATCH_DRAWS=1) each draw into that memory: its vertex constants (bank 3),
            // vertices, view and scissor - where its quad lands
            extern uint64_t nvn_watch_texaddr(void);
            static int wd = -1;
            if (wd < 0) wd = getenv("LARECOMP_WATCH_DRAWS") != NULL;
            NvnTexture *w0 = st.rt.ncolor ? st.rt.color[0] : NULL;
            uint64_t wa = wd ? nvn_watch_texaddr() : 0;
            if (wa && w0 && w0->addr <= wa && wa < w0->addr + tegra_total_size(&w0->layout)) {
                static int nw;
                bool lv0 = !(st.rt.has_cview[0] && st.rt.cview[0].base_level);
                if ((lv0 || getenv("LARECOMP_WATCH_DRAWS_ALL")) && nw++ < 3000) {
                    const float *u = st.ubuf[0][0].addr ? (const float *)(uintptr_t)st.ubuf[0][0].addr : NULL;
                    const float *v = st.vbuf[0].addr ? (const float *)(uintptr_t)st.vbuf[0].addr : NULL;
                    LOG("[wdraw] frame %llu layer %u level %u fs %016llx vp %.0f %.0f %.0f %.0f sc %d %d %d %d | cb3:",
                        (unsigned long long)renderer_present_count(), st.rt.has_cview[0] ? st.rt.cview[0].min_layer : 0,
                        st.rt.has_cview[0] ? st.rt.cview[0].base_level : 0, (unsigned long long)last_hash, st.viewport[0][0],
                        st.viewport[0][1], st.viewport[0][2], st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2],
                        st.scissor[0][3]);
                    LOG(" | ds %02x%02x%02x blend %#x chmask %08x poly %02x%02x depth %s", st.ds[0], st.ds[1], st.ds[2], st.color_state[0],
                        st.channel_mask, st.poly[0], st.poly[1], st.rt.depth ? "yes" : "no");
                    for (int k = 0; u && k < 20; k++) LOG(" %.5g", u[k]);
                    LOG(" | vb:");
                    for (int k = 0; v && k < 16; k++) LOG(" %.4g", v[k]);
                    for (int k = 0; k < pr->fi->ntex && k < 4; k++) {
                        NvnTexture *tt = shader_texture_object(1, &pr->fi->tex[k]);
                        if (tt) LOG(" | ftex%d %ux%ux%u f%#x lv %u @%llx%s", k, tt->width, tt->height, tt->layout.layers, tt->format, tt->levels,
                                    (unsigned long long)tt->addr, tt == w0 ? " (the target)" : "");
                        uint64_t sh = shader_texture_handle(1, &pr->fi->tex[k]);
                        uint32_t tsc = (uint32_t)(sh >> 20) & 0xFFF;
                        if (st.spool && tsc < (uint32_t)st.spool->count) {
                            const NvnSamplerDesc *sd = &((const NvnSamplerDesc *)st.spool->entries)[tsc];
                            LOG(" smp %u wrap %u %u min %u lod %.1f..%.1f", tsc, sd->wrap[0], sd->wrap[1], sd->min_filter, sd->lod_min, sd->lod_max);
                        }
                    }
                    LOG("\n");
                }
            }
        }
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) {
            widescreen_scene_ubo((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size);
            ohos_fg_capture_vp((const float *)(uintptr_t)st.ubuf[0][5].addr, (unsigned long long)st.ubuf[0][5].size);
        }
    }
    pt_early_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre_early += pt_early_ - pt_fsh_;
    // RT-P1: the camera VP must be refreshed every draw (camera UBO changes per frame), unlike the backdrop hash above.
    if (st.ubuf[0][5].addr && ohos_rt_render_capture_active())
        ohos_rt_render_capture_vp((const float *)(uintptr_t)st.ubuf[0][5].addr, (uint32_t)st.ubuf[0][5].size,
                                  vkey.flip_y ? 1 : 0, vkey.flip_x ? 1 : 0, vkey.depth_minus_one ? 1 : 0);
    // RT-P2b: the sun shadow cascade passes draw depth-only into RS_SHADOW; their scene UBO holds the light VP,
    // from whose row 2 the runtime derives the sun's travel direction for XEG RT Shadow.
    if (st.ubuf[0][5].addr && st.rt.ncolor == 0 && st.rt.depth &&
        vk_texture_scale_group(st.rt.depth) != RS_SCENE)
        ohos_rt_render_capture_shadow_vp((const float *)(uintptr_t)st.ubuf[0][5].addr, (uint32_t)st.ubuf[0][5].size,
                                         (int)st.rt.depth->width, (int)st.rt.depth->height);
    if (g_debug_frame) debug_draw(pr, r, indexed);
    {   // LARECOMP_LOG_RT=<w>x<h>[:<fmt hex>][+<w>x<h>[:<fmt>]...][,<max>[,<from frame>]]: draws into one color target of
        // those guest sizes (and formats), described as in a debug frame, with the frame number (the pause menu's
        // capture of the world and its blur)
        static int nsz = -1, lw[4], lh[4], lf[4], left;
        static long from;
        if (nsz < 0) {
            nsz = 0;
            const char *e = getenv("LARECOMP_LOG_RT");
            while (e && nsz < 4 && sscanf(e, "%dx%d", &lw[nsz], &lh[nsz]) == 2) {
                const char *colon = strchr(e, ':'), *end = strpbrk(e, "+,");
                lf[nsz] = colon && (!end || colon < end) ? (int)strtol(colon + 1, NULL, 16) : -1;
                nsz++;
                const char *plus = strchr(e, '+'), *comma = strchr(e, ',');
                if (!plus || (comma && comma < plus)) break;
                e = plus + 1;
            }
            const char *comma = e ? strchr(e, ',') : NULL;
            if (comma) sscanf(comma + 1, "%d,%ld", &left, &from);
            if (left <= 0) left = 40;
        }
        bool match = false;
        for (int k = 0; k < nsz && st.rt.ncolor == 1 && st.rt.color[0]; k++)
            match |= (int)st.rt.color[0]->width == lw[k] && (int)st.rt.color[0]->height == lh[k] &&
                     (lf[k] < 0 || (int)st.rt.color[0]->format == lf[k]);
        match &= (long)renderer_present_count() >= from;
        static int rt3d = -1;  // (LARECOMP_LOG_RT3D=1: draws into 3D targets too - colour LUTs rendered slice by slice)
        if (rt3d < 0) rt3d = getenv("LARECOMP_LOG_RT3D") != NULL;
        if (rt3d && st.rt.ncolor >= 1 && st.rt.color[0] && st.rt.color[0]->target == 2) match = true;
        if (match && left > 0 && !g_debug_frame) {
            left--;
            LOG("[logrt] frame %llu fs hash %016llx:\n", (unsigned long long)renderer_present_count(), (unsigned long long)g_cur_fs_hash);
            debug_draw(pr, r, indexed);
        }
    }
    {   // LARECOMP_LOG_UI=<frame>: that frame's 2D-layout draws (nn::ui2d: projection in cb3[0..3], the pane's matrix in
        // cb3[4..6], its quad in cb3[33]) - where each pane is
        static long at = -2;
        if (at == -2) at = getenv("LARECOMP_LOG_UI") ? atol(getenv("LARECOMP_LOG_UI")) : -1;
        const Range *u = &st.ubuf[0][0];
        if (at >= 0 && (long)renderer_present_count() == at && u->addr && u->size >= 80) {
            const float *f = (const float *)(uintptr_t)u->addr;
            if (getenv("LARECOMP_LOG_UI_ALL") && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->width == 1920)
                LOG("[ui-all] fs %016llx vs %llx cb3 size %#llx: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n",
                    (unsigned long long)g_cur_fs_hash, (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)u->size,
                    f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17],
                    f[18], f[19]);
            if (u->size >= 0x230 && f[12] == 0 && f[13] == 0 && f[14] == -1.0f && f[15] == 0)
                LOG("[ui] fs %016llx rt %ux%u pane x %.1f y %.1f z %.1f scale %.3f %.3f quad %.1f %.1f %.1f %.1f proj %.4f %.4f\n",
                    (unsigned long long)g_cur_fs_hash, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, f[19], f[23], f[27], f[16], f[21],
                    f[33 * 4], f[33 * 4 + 1], f[33 * 4 + 2], f[33 * 4 + 3], f[0], f[5]);
        }
    }
    {   // LARECOMP_FIND_PROJ=<frame>: the constant buffers of that frame's draws holding a 16:9 perspective projection
        // (P[1][1] / P[0][0] = 16/9, five floats apart in either order): where the camera is (widescreen, frame generation)
        static long at = -2;
        if (at == -2) at = getenv("LARECOMP_FIND_PROJ") ? atol(getenv("LARECOMP_FIND_PROJ")) : -1;
        if (at >= 0 && (long)renderer_present_count() == at) {
            static int nlog;
            static uint64_t seen[64];
            static int nseen;
            for (int sg = 0; sg < 2 && nlog < 80; sg++)
                for (int b = 0; b < 18 && nlog < 80; b++) {
                    const Range *u = &st.ubuf[sg][b];
                    if (!u->addr || u->size < 64) continue;
                    const float *f = (const float *)(uintptr_t)u->addr;
                    uint64_t nf = (u->size > 0x1000 ? 0x1000 : u->size) / 4;
                    for (uint64_t k = 0; k + 15 < nf; k++) {
                        float p0 = f[k], p1 = f[k + 5];
                        if (!(p0 > 0.3f && p0 < 6.0f && p1 > p0)) continue;
                        float r = p1 / p0;
                        if (r < 1.76f || r > 1.80f) continue;
                        uint64_t key = (u->addr + k * 4) ^ ((uint64_t)sg << 62);
                        bool dup = false;
                        for (int i = 0; i < nseen; i++) dup |= seen[i] == key;
                        if (dup) continue;
                        if (nseen < 64) seen[nseen++] = key;
                        LOG("[proj] stage %d cbuf %d (+%#llx of %#llx at %llx) fs %016llx: %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f\n",
                            sg, b, (unsigned long long)(k * 4), (unsigned long long)u->size, (unsigned long long)u->addr,
                            (unsigned long long)g_cur_fs_hash, f[k], f[k + 1], f[k + 2], f[k + 3], f[k + 4], f[k + 5], f[k + 6],
                            f[k + 7], f[k + 8], f[k + 9], f[k + 10], f[k + 11], f[k + 12], f[k + 13], f[k + 14], f[k + 15]);
                        const uint32_t *w = (const uint32_t *)f;  // (the exact bits: LARECOMP_FIND for the matrix's source)
                        LOG("[proj]   bits %08x %08x %08x %08x and the buffer from +0: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                            w[k], w[k + 5], w[k + 10], w[k + 11], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                        nlog++;
                    }
                }
        }
    }
    if (ct_on()) ct_draw(pr, "draw");
    alias_draw_check();
    pt_rt_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre_rt += pt_rt_ - pt_early_;
    // (the attachments this draw writes: once a draw - the targets and masks don't change before it is recorded; three
    // computations of it were ~8% of the render thread on the POCO F7 Ultra)
    const uint32_t draw_w = draw_writes(pr);
    fb_draw_count = (uint32_t)r->x[2];
    resolve_feedback(&pr, draw_w);  // (pr: possibly the input attachment variant)
    scene_upscale(pr, r);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) {
        bool fb = false;
        for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == st.rt.depth;
        for (int k = 0; k < ninplace; k++) fb |= inplace_tex[k] == st.rt.depth;
        if (fb) snapshots_mark_fb_dirty(st.rt.depth);
        else snapshots_invalidate(st.rt.depth);
    }
    if (in_pass && (draw_w & pass_dup_null)) st.rt_dirty = true, prof_dirty[2]++;  // (writes a slot begin_pass left unbound)
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++) {
        if ((draw_w >> i) & 1) {
            bool fb = false;
            for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == st.rt.color[i];
            for (int k = 0; k < ninplace; k++) fb |= inplace_tex[k] == st.rt.color[i];
            if (fb) snapshots_mark_fb_dirty(st.rt.color[i]);
            else snapshots_invalidate(st.rt.color[i]);
        }
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (atomic_load_explicit(&gcopy_mode, memory_order_relaxed) && (pr->vi->uses_gmem_store || pr->fi->uses_gmem_store) && (pr->vi->uses_gmem_map || pr->fi->uses_gmem_map))
        gres_premerge((pr->vi->uses_gmem_map ? 1u : 0u) | (pr->fi->uses_gmem_map ? 2u : 0u));  // (before the pass opens)
#endif
    pt_fb_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre_fb += pt_fb_ - pt_rt_;
    begin_pass();
    if (fetch_base) {  // (input attachment variant: verify pass holds its target views)
        bool views = in_pass;
        for (int k = 0; k < pr->fetch_n; k++) views = views && pass_cview_vk[pr->fetch_att[k] & 7];
        if (!views) pr = fetch_base, inplace_att_due = false;
        fetch_base = NULL;
    }
    if (inplace_att_due) {  // (LARECOMP_FEEDBACK_INPUT_ATT: BY_REGION barrier for input attachment reads)
        inplace_att_due = false;
        if (in_pass && pr->fetch_n) {
            VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                   .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                   .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                   .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                   .dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT};
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
                                   .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
            vkCmdPipelineBarrier2(vk_cmd(), &di);
            for (int k = 0; k < pr->fetch_n; k++) pass_att_used |= 1u << (pr->fetch_att[k] & 7);
            stat_inplace_atts++;
        }
    }
    if (inplace_bar_due) {  // (LARECOMP_AB=<frames>:fbbar)
        inplace_bar_due = false;
        if (in_pass) {
            VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                   .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                   .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                   .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                   .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT};
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
                                   .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
            vkCmdPipelineBarrier2(vk_cmd(), &di);
            stat_inplace_bars++;
        }
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    const bool draw_inplace_feedback = ninplace > 0;
#endif
    ninplace = 0;
    if (!in_pass) { stat_skipped++; return; }
    VkCommandBuffer cb = vk_cmd();
    pt_pass_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre_pass += pt_pass_ - pt_fb_;

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    {   // LARECOMP_LOG_LINES=1 (#609, the Hero's Path missing at 50% / 25% map zoom): each line / point draw - mode, vertex count,
        // target size, whether a menu is up; a few hundred lines at most per run
        static int lg = -1, n;
        if (lg < 0) lg = getenv("LARECOMP_LOG_LINES") != NULL;
        if (lg && mode <= 3 && mode != 2 && n++ < 400)
            LOG("[lines] draw mode %u count %u target %ux%u\n", mode, (uint32_t)r->x[2], st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0,
                st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0);
    }
    if (!native && mode != 6 && mode != 7 && mode != 9) { stat_skipped++; return; }
    // ---- RT-P1 (OHOS): capture variant of this vertex shader. Only in the scene G-buffer pass, RT effective, plain
    // triangle lists (mode 4), non-instanced, no alpha-test and no primitive restart. If the capture program is still
    // compiling the draw renders normally with the base program (no capture this frame); once ready it is used instead
    // (identical outputs plus the SSBO write of camera-relative world positions).
    bool rt_cap_draw = false;
    if (ohos_rt_render_capture_wanted() && mode == 4 && native && !st.prim_restart) {
        uint32_t rtc_count = (uint32_t)r->x[2];
        bool rtc_indexed = indexed;
        int rtc_itype = 0;
        const void *rtc_idx = NULL;
        uint32_t rtc_vbase = 0, rtc_vcount = 0, rtc_inst = 1;
        if (rtc_indexed) {
            rtc_itype = (int)r->x[1];
            uint64_t rtc_iaddr = r->x[3];
            rtc_vbase = (uint32_t)(int32_t)r->x[4];
            rtc_inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
            if ((rtc_itype == 1 || rtc_itype == 2) && rtc_iaddr) rtc_idx = (const void *)(uintptr_t)rtc_iaddr;
            else rtc_itype = 0;
        } else {
            rtc_vbase = (uint32_t)r->x[1];
            rtc_inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
            rtc_vcount = rtc_count;
        }
        if (rtc_count >= 3 && rtc_inst == 1 && pr->fi && !pr->fi->uses_discard &&
            (!rtc_indexed || (rtc_idx && rtc_itype))) {
            ShaderKey rtk = vkey, rtf = fkey;
            rtk.perf |= MW_PERF_RT_CAPTURE;
            Prog *rtpr = get_program(st.program, &rtk, &rtf, false);
            if (rtpr && atomic_load(&rtpr->state) == 1 && (!rtpr->fi || !rtpr->fi->uses_discard)) {
                OhosRtCapParam rtp;
                uint64_t rk = (uint64_t)st.program->stages[0].code_addr * 0x9E3779B97F4A7C15ull;
                rk ^= (uint64_t)st.program->stages[1].code_addr;
                rk ^= (uint64_t)rtc_count * 0x100000001B3ull ^ ((uint64_t)rtc_vbase << 17) ^ ((uint64_t)rtc_itype << 53);
                rk ^= (uint64_t)(uintptr_t)rtc_idx >> 2;
                for (int si_ = 0; si_ < 8 && si_ < st.nstream; si_++)
                    rk ^= (st.vbuf[si_].addr ^ ((uint64_t)si_ * 0x9E3779B1u)) * (0x100000001B3ull + (uint64_t)si_ * 2);
                if (ohos_rt_render_draw_begin(rk, rtc_indexed, rtc_itype, rtc_idx, rtc_count, rtc_vbase,
                                              rtc_indexed ? 0 : rtc_vcount, &rtp)) {
                    g_rt_cap_ubo = vk_transient_copy(&rtp, sizeof rtp, 256);
                    pr = rtpr;
                    vkey = rtk;
                    fkey = rtf;
                    rt_cap_draw = true;
                }
            } else if (rtpr && atomic_load(&rtpr->state) == 2) {
                static int rt_cap_fail_logged;
                if (rt_cap_fail_logged++ < 3)
                    LOG("[rt] capture shader variant failed (vs %llx)\n", (unsigned long long)st.program->stages[0].code_addr);
            }
        }
    }
    if (!rt_cap_draw) { g_rt_cap_ubo = (VkSpan){0}; ohos_rt_render_draw_abort(); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    uint8_t pre_key = !g_vk.eds2 && pre;  // (no extended dynamic state 2: in the pipeline, PipeKey.prim_restart)

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) {
        prof_pre_tail += prof_tk_ - pt_pass_;
        prof_pre += prof_tk_ - prof_tp_;
    }
    // ---- depth / stencil and rasterizer state: set dynamically below, or (no extended dynamic state) baked into the
    // pipeline (PipeKey.fx)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && pass_depth;
    VkBool32 dw = dt && st.ds[1];
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). LARECOMP_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("LARECOMP_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    bool sten = st.ds[3] && pass_stencil;
    uint32_t sface[2][7] = {{0}};  // per face: fail, pass, depth fail, compare, compare mask, write mask, reference
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            memcpy(sface[f], v, sizeof v);
        }
    }
    uint8_t cull = st.poly[0];
    if (vkey.flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    {   // LARECOMP_VK_NO_CULL=1: no face culling at all; =<fs hash>+<fs hash>...: not for those (diagnosis: missing faces)
        static int nn = -1, except;  // (=-<list>: every draw except those)
        static uint64_t hs[256];
        if (nn < 0) {
            nn = 0;
            const char *e = getenv("LARECOMP_VK_NO_CULL");
            if (e && *e == '-') except = 1, e++;
            if (e && !strcmp(e, "1")) nn = 1000;
            else for (const char *p = e; p && *p && nn < 256;) {
                hs[nn++] = strtoull(p, (char **)&p, 16);
                while (*p == '+') p++;
            }
        }
        if (nn == 1000) cull = 0;
        else if (nn) {
            bool in = false;
            for (int i = 0; i < nn; i++) in |= g_cur_fs_hash == hs[i];
            if (in != (except != 0)) cull = 0;
        }
    }
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey.flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    PipeFx fx;
    memset(&fx, 0, sizeof fx);
    if (!g_vk.eds) {
        fx.on = 1, fx.cull = (uint8_t)cm, fx.ff = (uint8_t)ff, fx.topo = (uint8_t)tp;
        fx.dt = dt, fx.dw = (uint8_t)dw, fx.dop = (uint8_t)dop, fx.sten = sten;
        if (sten)
            for (int f = 0; f < 2; f++)
                for (int i = 0; i < 4; i++) fx.sop[f][i] = (uint8_t)sface[f][i];
    }
    // ---- pipeline
    // (last_pipeline: file scope - pipe_evict leaves it alone)
    static int reuse = -1, verify;
    if (reuse < 0) {
        const char *e = getenv("LARECOMP_VK_PIPE_REUSE");
        reuse = !e || atoi(e) != 0;
        verify = getenv("LARECOMP_VK_PIPE_VERIFY") != NULL;
    }
    static VkDynVi cur_vi;
    if (g_vk.dyn_vi && (cur_vi.gen != vi_gen || cur_vi.attr_mask != pr->vi->attr_mask))
        vk_build_dyn_vi(pr->vi->attr_mask, st.nattrib, st.attrib, st.nstream, st.stream, &g_vk.divisor_caps,
                        dyn_vi_fmt, &cur_vi, vi_gen);
    bool hit = reuse && !pipeline_dirty && last_pipeline &&
               last_pipeline->k.prog == pr && last_pipeline->k.topo_class == cls && last_pipeline->k.prim_restart == pre_key &&
               (g_vk.eds || !memcmp(&last_pipeline->k.fx, &fx, sizeof fx));
    Pipe *pp = hit ? last_pipeline : NULL;
    if (!hit || verify) {
        PipeKey k;
        memset(&k, 0, sizeof k);
        k.prog = pr;
        k.prim_restart = pre_key;
        k.fx = fx;

        k.ncolor = pass_ncolor;
        memcpy(k.color, pass_color, sizeof k.color);
        k.depth = pass_depth;
        k.stencil = pass_stencil;
        k.samples = pass_samples;
        if (!g_vk.dyn_vi) {
            for (int i = 0; i < 32; i++) {
                if (!(pr->vi->attr_mask & (1u << i))) continue;
                k.attr_mask |= 1u << i;
                uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
                uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
                if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
                    k.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
                    k.attr_bind[i] = ZERO_BINDING;
                    k.used_streams |= 1u << ZERO_BINDING;
                    continue;
                }
                k.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
                k.attr_off[i] = off;
                k.attr_bind[i] = stream;
                k.used_streams |= 1u << stream;
            }
            for (int s = 0; s < 16; s++) {
                if (!(k.used_streams & (1u << s))) continue;
                k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
                uint32_t want = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
                k.divisor[s] = vk_divisor_map(&g_vk.divisor_caps, want, NULL);
            }
        }
        for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
            if (!st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
            // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
            // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
            k.write_mask[i] = ((pr->fs_out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
            if ((g_pd_attctl >> i) & 1u) k.write_mask[i] = 0;  // pass debugger attctl: stop writing this colour attachment
            if (((st.color_state[0] >> i) & 1) && !rt_kind(rt_format(i))) {
                k.blend_on |= (uint8_t)(1u << i);
                memcpy(k.blend[i], st.blend[i], 8);
            }
        }
        k.a2c = st.ms[0xC] != 0;
        k.topo_class = cls;
        k.poly_fill = st.poly[2] != 1;
        k.depth_clamp = st.depth_clamp;
#if defined(__ANDROID__) || defined(__OHOS__)
        // (consecutive draws mostly share their pipeline: a compare instead of the serial hash of the ~700-byte key)
        static PipeKey last_k;
        static uint64_t last_ph;
        uint64_t ph;
        if (last_ph && !memcmp(&k, &last_k, sizeof k)) ph = last_ph;
        else {
            ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
            if (!ph) ph = 1;
            last_k = k, last_ph = ph;
        }
#else
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
        if (!ph) ph = 1;
#endif
        VkObjectEntry *entry = vk_object_slot(&pipe_cache, ph);
        pp = entry->object;
#if defined(__ANDROID__) || defined(__OHOS__)
        if (pp && pp->prewarmed && memcmp(&k, &pp->k, sizeof k) != 0 &&
            !prewarm_resolve_collision(pp, &k)) {
            stat_skipped_building++;
            stat_skipped++;
            skip_note("pipeline");
            return;
        }
#endif
        if (!pp) {
            atomic_store(&pipeline_keys, pipe_cache.count);
            pp = calloc(1, sizeof *pp);
            pp->k = k;
            entry->object = pp;
#if defined(__ANDROID__) || defined(__OHOS__)
            if (prewarm_enabled() && !pr->fetch_n) prewarm_record(&k);
#endif
            schedule_pipeline_build(pp, keep);
        } else if (pp->evicted) {  // (destroyed by pipe_evict: built again)
            pp->evicted = false;
            bench_add(BP_REBUILDS, 1);
            schedule_pipeline_build(pp, keep);
        } else if (pp->retry_s && g_exec_s >= pp->retry_s && atomic_load(&pp->state) == 2) {  // (out of memory before)
            static int nlog;
            if (nlog++ < 20) LOG("[vk] graphics pipeline vs %llx fs %llx: built again (out of memory before)\n",
                                 (unsigned long long)pp->k.prog->code[0], (unsigned long long)pp->k.prog->code[1]);
            pp->retry_s = 0;
            atomic_store(&pp->state, 0);
            schedule_pipeline_build(pp, keep);
        }
        // Verification rebuilds the original key to detect missing invalidations during later device tests.
        if (hit && memcmp(&k, &last_pipeline->k, sizeof k)) {
            LOG("[vk] pipeline reuse: stale key detected\n");
            abort();
        }
        last_pipeline = pp;
        pipeline_dirty = false;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (pp->prewarmed) prewarm_first_draw(pp);
#endif
    if (keep) wait_built_job(&pp->state, NULL, pp, pp->k.prog ? pp->k.prog->code[1] : 0);
    if (atomic_load(&pp->state) != 1) {
        if (g_debug_frame) LOG("[draw]   skipped: pipeline %s\n", atomic_load(&pp->state) ? "failed" : "still building");
        if (!atomic_load(&pp->state)) { stat_skipped_building++; build_bump(pp); }
        stat_skipped++;
        skip_note("pipeline");
        return;
    }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) {
        ss.pipe = pp->pipe; stat_pipe_binds++; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe);
        // (2026-12-12, from TOTKDroid; cod4-recomp 2e0edfeb) Arm's drivers can lose dynamic depth and stencil state set
        // before a pipeline bind (erratum 3809538, r38p0-r44p0 - a Mali-G615 on r44p1 has #607's black screen with red
        // lights): set again after each one, on Mali. LARECOMP_MALI_STATE_REBIND=0 / 1: off / on any GPU.
        static int rebind = -1;
        if (rebind < 0) {
            const char *e = getenv("LARECOMP_MALI_STATE_REBIND");
            rebind = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x13B5;
        }
        if (rebind) ss.known &= ~(uint32_t)(SS_DT | SS_DW | SS_DOP | SS_STEN | SS_SFACE0 | SS_SFACE1 | SS_DBE | SS_DB);
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (g_vk.dyn_vi && ss_need(SS_VI, ss.vi_gen == vi_gen && ss.vi_mask == pr->vi->attr_mask)) {
        ss.vi_gen = vi_gen;
        ss.vi_mask = pr->vi->attr_mask;
        vkCmdSetVertexInputEXT(cb, cur_vi.nb, cur_vi.nb ? cur_vi.vb : NULL, cur_vi.na, cur_vi.na ? cur_vi.va : NULL);
    }
#endif
    pp->used_s = g_exec_s, pp->seq = vk_pending_seq();  // (pipe_evict)
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic; without extended dynamic state the calls but the masks' do nothing - device.c - and
    // the pipeline has them, PipeKey.fx)
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; vkCmdSetDepthTestEnable(cb, dt); }
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; vkCmdSetDepthWriteEnable(cb, dw); }
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; vkCmdSetDepthCompareOp(cb, dop); }  // (EQUAL's tolerance: above)
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; vkCmdSetStencilTestEnable(cb, sten); }
    if (sten) {
        for (int f = 0; f < 2; f++) {
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            const uint32_t *v = sface[f];
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof sface[f]))) continue;
            memcpy(ss.sface[f], v, sizeof sface[f]);
            vkCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            vkCmdSetStencilCompareMask(cb, face, v[4]);
            vkCmdSetStencilWriteMask(cb, face, v[5]);
            vkCmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); vkCmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer (as above: computed before the pipeline)
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; vkCmdSetCullMode(cb, cm); }
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; vkCmdSetFrontFace(cb, ff); }
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; vkCmdSetPrimitiveTopology(cb, tp); }
    if (g_vk.eds2 && ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; vkCmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        {   // (diagnosis) LARECOMP_D16_BIAS_SCALE=<k>: the constant bias times k on D16 targets (the shadow maps) - a
            // driver taking D16's unit as 24-bit depth's would leave them 256 times less bias (acne along the terrain)
            static float k16 = -1;
            if (k16 < 0) k16 = getenv("LARECOMP_D16_BIAS_SCALE") ? (float)atof(getenv("LARECOMP_D16_BIAS_SCALE")) : 0;
            if (k16 > 0 && on && st.rt.depth && st.rt.depth->backend &&
                ((TexBackend *)st.rt.depth->backend)->format == VK_FORMAT_D16_UNORM) f[1] *= k16;
            // The game's D16 kept as D32 or D24 (textures.c depth16; Maleoon's Automatic): its constant bias is in D16
            // units (1/65535), the wider format's unit 256 times smaller (D24 exactly; D32 for depths of 0.5 and up).
            // Unscaled, the shadow maps' surfaces shadowed themselves: terrain and characters dark under a bright sky
            // (#516). LARECOMP_DEPTH16_BIAS=<k>: k instead of 256 (1: as before)
            static float kw = -1;
            if (kw < 0) kw = getenv("LARECOMP_DEPTH16_BIAS") ? (float)atof(getenv("LARECOMP_DEPTH16_BIAS")) : 256.0f;
            if (on && st.rt.depth && st.rt.depth->backend &&
                vk_depth16_wide(st.rt.depth->format, ((TexBackend *)st.rt.depth->backend)->format)) f[1] *= kw;
        }
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (g_vk.eds2 && ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; vkCmdSetDepthBiasEnable(cb, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); vkCmdSetDepthBias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    float tint[8] = {0};  // per-draw tint (ShaderInfo.uses_tint; strength 0: untouched): no game feature sets one yet
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
#if defined(__ANDROID__) || defined(__OHOS__)
    if (atomic_load_explicit(&gcopy_mode, memory_order_relaxed) && (pr->vi->uses_gmem_map || pr->fi->uses_gmem_map))  // (the table both stages' sets use)
        gcopy_prepare((pr->vi->uses_gmem_map ? 1u : 0u) | (pr->fi->uses_gmem_map ? 2u : 0u),
                      pr->vi->uses_gmem_store || pr->fi->uses_gmem_store);
    else if (gwin_mode && (pr->vi->uses_gmem_map || pr->fi->uses_gmem_map)) {
        static int snap = -1;  // (LARECOMP_NO_GSNAP=1: through the window as before)
        if (snap < 0) snap = getenv("LARECOMP_NO_GSNAP") == NULL;
        if (!(snap && pr->vi->uses_gmem_map && !pr->fi->uses_gmem_map && !pr->vi->uses_gmem_store && gsnap_prepare()))
            gwin_prepare((pr->vi->uses_gmem_map ? 1u : 0u) | (pr->fi->uses_gmem_map ? 2u : 0u));
    }
#endif
    uint32_t dyn[64], ndv = 0, ndf = 0;  // (the sets' dynamic uniform buffer offsets: vertex, then fragment)
    cbw_patch_reset(0), cbw_patch_reset(1);  // (cbwin_bind fills them while the sets are written)
    uint64_t prof_sv_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndv);
    if (prof) prof_set_v += SDL_GetTicksNS() - prof_sv_;
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    uint64_t prof_tpre_ = prof_tx_;
    int cp_tp_on = cpu_probe_on();
    uint64_t cp_tp0 = cp_tp_on ? plat_now_ns() : 0;
    fragment_tex_pre(pr->fi, fii);
    if (cp_tp_on) { cp.tex_pre_calls++; cp.tex_pre_ns += plat_now_ns() - cp_tp0; }
    if (prof) prof_tex_pre += SDL_GetTicksNS() - prof_tpre_;
    up_fix.sx = 0;
    {   // a scaled scene's half-size buffers brought back by nearest depth: the texel grid and step scaled (up_fix)
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_UPSAMPLE_FIX") != NULL;
        bool scaled = !off && st.rt.ncolor && st.rt.color[0] && (pass_sx > 1.001f || pass_sy > 1.001f);
        int gs = scaled ? pr->fs_gather - 2 : -1;
        NvnTexture *gt = gs >= 0 && fabsf(tex_sc[1][gs][0] - pass_sx) < 0.01f * pass_sx &&
                         fabsf(tex_sc[1][gs][1] - pass_sy) < 0.01f * pass_sy ? shader_texture_object(1, &pr->fi->tex[gs]) : NULL;
        TexBackend *gb = gt ? gt->backend : NULL;
        if (gb && gt->width && gt->height) {
            up_fix.gw = st.rt.color[0]->width, up_fix.gh = st.rt.color[0]->height;
            up_fix.sx = (float)gb->width / (float)gt->width, up_fix.sy = (float)gb->height / (float)gt->height;
            up_fix.tw = gt->width, up_fix.th = gt->height, up_fix.aw = gb->width, up_fix.ah = gb->height;
            ndv = 0;  // (the vertex set again, with its constants patched)
            cbw_patch_reset(0), cbw_patch_reset(1);
            uint64_t prof_tr_ = prof ? SDL_GetTicksNS() : 0;
            vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndv);
            if (prof) prof_tex_refix += SDL_GetTicksNS() - prof_tr_;
        }
    }
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        if (!composite) wide_frame = ~0ull;
        extern bool widescreen_ui_centred(void);
        extern float widescreen_factor(void);
        float wf = widescreen_ui_centred() ? widescreen_factor() : 1.0f;
        bool tall_ui = wf >= 9.0f / 16.0f && wf < 0.999f &&
                       st.ubuf[0][0].addr && st.ubuf[0][0].size >= 64 &&
                       ((const float *)(uintptr_t)st.ubuf[0][0].addr)[12] == 0 &&
                       ((const float *)(uintptr_t)st.ubuf[0][0].addr)[13] == 0 &&
                       ((const float *)(uintptr_t)st.ubuf[0][0].addr)[14] == -1.0f;
        if (!composite && !tall_ui) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        // C2: the stretch table is static per fragment shader; memo the last lookup (consecutive draws share it).
        static uint64_t wfx_h = ~0ull;
        static float wfx_k;
        float k;
        if (g_cur_fs_hash == wfx_h) k = wfx_k;
        else { wfx_h = g_cur_fs_hash; wfx_k = widescreen_effect_stretch(g_cur_fs_hash); k = wfx_k; }
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        set_viewport(vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, dyn + ndv, &ndf);
    up_fix.sx = 0;
    if (prof) {
        uint64_t tsf_ = SDL_GetTicksNS();
        prof_set_f += tsf_ - prof_t1_;
        prof_sets += tsf_ - prof_t1_;
    }
    VkDescriptorSet sets[2] = {vset, fset};
    // (the same sets and offsets as the previous draw - the set cache, stage_set: not bound again)
    uint32_t nd = ndv + ndf;
    uint64_t prof_sb_ = prof ? SDL_GetTicksNS() : 0;
    static int bind_one_env = -1;
    if (bind_one_env < 0) {
        const char *e = getenv("LARECOMP_SET_BIND_ONE");
        bind_one_env = !(e && *e && atoi(e) == 0);  // (baseline: on by default; =0 turns it off)
        if (bind_one_env) LOG("[vk] bind only the changed stage's descriptor set (LARECOMP_SET_BIND_ONE)\n");
    }
    if (bind_one_env && (ss.known & SS_SETS) && ss.layout == pr->layout && ss.ndyn0 == ndv && ss.ndyn == nd) {
        bool vchg = ss.sets[0] != vset || memcmp(ss.dyn, dyn, ndv * sizeof dyn[0]) != 0;
        bool fchg = ss.sets[1] != fset || memcmp(ss.dyn + ndv, dyn + ndv, ndf * sizeof dyn[0]) != 0;
        if (vchg || fchg) {
            if (vchg && fchg)
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, nd, dyn);
            else if (vchg)
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 1, &sets[0], ndv, dyn);
            else
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &sets[1], ndf, dyn + ndv);
            ss.sets[0] = vset; ss.sets[1] = fset;
            memcpy(ss.dyn, dyn, nd * sizeof dyn[0]);
            stat_set_binds++;
        }
    } else if (ss_need(SS_SETS, ss.layout == pr->layout && ss.sets[0] == vset && ss.sets[1] == fset && ss.ndyn == nd &&
                            ss.ndyn0 == ndv && !memcmp(ss.dyn, dyn, nd * sizeof dyn[0]))) {
        ss.layout = pr->layout, ss.sets[0] = vset, ss.sets[1] = fset;
        ss.ndyn = nd; ss.ndyn0 = ndv;
        memcpy(ss.dyn, dyn, nd * sizeof dyn[0]);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, nd, dyn);
        stat_set_binds++;
    }
    if (prof) prof_set_bind += SDL_GetTicksNS() - prof_sb_;
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0), note_gmem_store(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1), note_gmem_store(1);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
#if defined(__ANDROID__) || defined(__OHOS__)
                // (no primitive restart - most draws: a plain maximum, which the compiler vectorizes; the scalar
                // loop with the restart test was ~9% of the render thread in the copy mode, every indexed draw)
                if (!st.prim_restart) {
                    uint32_t m = 0;
                    if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) m = s[i] > m ? s[i] : m; }
                    else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) m = s[i] > m ? s[i] : m; }
                    if (m > max_index) max_index = m;
                } else
#endif
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        vkCmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }
    uint64_t prof_t3_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_idx += prof_t3_ - prof_t2_;

    {   // LARECOMP_LOG_DRAW_BUFS=<fs hash>:<frame> (diagnosis, 2026-11-28 slow rain with the heap placed): where that
        // fragment shader's draws in that frame read - each vertex stream and constant buffer, beside LARECOMP_LOG_STORES
        // (the same frame's storing draws and dispatches: does a GPU store land in what this draw reads?)
        static uint64_t want = ~0ull;
        static long wframe;
        if (want == ~0ull) {
            const char *e = getenv("LARECOMP_LOG_DRAW_BUFS");
            unsigned long long h = 0;
            want = e && sscanf(e, "%llx:%ld", &h, &wframe) == 2 ? h : 0;
        }
        if (want && g_cur_fs_hash == want && (long)renderer_present_count() == wframe) {
            char line[900];
            int o = snprintf(line, sizeof line, "[drawbufs] frame %ld seq %llu fs %016llx inst %u:", wframe,
                             (unsigned long long)vk_pending_seq(), (unsigned long long)want, (unsigned)inst);
            for (int s = 0; s < 16 && o < (int)sizeof line - 40; s++)
                if (st.vbuf[s].addr) o += snprintf(line + o, sizeof line - o, " vb%d %llx+%llx", s, (unsigned long long)st.vbuf[s].addr,
                                                   (unsigned long long)st.vbuf[s].size);
            for (int g = 0; g < 2; g++)
                for (int k = 0; k < 18 && o < (int)sizeof line - 40; k++)
                    if (st.ubuf[g][k].addr) o += snprintf(line + o, sizeof line - o, " %ccb%d %llx+%llx", g ? 'f' : 'v', k + 3,
                                                          (unsigned long long)st.ubuf[g][k].addr, (unsigned long long)st.ubuf[g][k].size);
            LOG("%s\n", line);
        }
    }
    // ---- vertex streams: the range this draw can read, copied once per submission
    uint32_t used_streams = g_vk.dyn_vi ? cur_vi.used_streams : pp->k.used_streams;
    const uint32_t *vi_strides = g_vk.dyn_vi ? cur_vi.stride : pp->k.stride;
    const uint32_t *vi_divisors = g_vk.dyn_vi ? cur_vi.divisor : pp->k.divisor;
    for (int s = 0; s < 17; s++) {
        if (!(used_streams & (1u << s))) continue;
        uint32_t slot = vb_slot(used_streams, (uint32_t)s);
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            // A draw that reads past the stream's bound size (BOTW's lens streaks: a 4-vertex strip over 16-byte
            // streams, one vertex's worth, the corners from the vertex index) reads zeros there on the Switch; bound
            // directly, the heap past the stream (the next buffers' data) bent the quad into a hard-edged band.
            uint64_t reach = 0;
            if (vi_strides[s] && !use_index)
                reach = vi_divisors[s] ? ((uint64_t)base_inst + inst + vi_divisors[s] - 1) / vi_divisors[s] * vi_strides[s]
                                     : ((uint64_t)first + count) * vi_strides[s];
            if (v.addr && v.size && reach > v.size && reach <= (1u << 20)) {
                sp = vk_transient(reach, 16);
                memcpy(sp.ptr, (const void *)(uintptr_t)v.addr, v.size);
                memset((uint8_t *)sp.ptr + v.size, 0, reach - v.size);
                VkDeviceSize zoff = sp.off;
                if (!(ss_on && (ss.vb_known >> slot & 1) && ss.vb[slot] == sp.buf && ss.vo[slot] == zoff)) {
                    ss.vb[slot] = sp.buf; ss.vo[slot] = zoff; ss.vb_known |= 1u << slot;
                    vkCmdBindVertexBuffers(cb, slot, 1, &sp.buf, &zoff);
                }
                continue;
            }
            if (v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
                if (ss_on && (ss.vb_known >> slot & 1) && ss.vb[slot] == dbuf && ss.vo[slot] == doff) continue;
                ss.vb[slot] = dbuf; ss.vo[slot] = doff; ss.vb_known |= 1u << slot;
                vkCmdBindVertexBuffers(cb, slot, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = vi_strides[s], need;
            if (!stride) need = 256;
            else if (vi_divisors[s]) need = ((uint64_t)base_inst + inst + vi_divisors[s] - 1) / vi_divisors[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else sp = guest_copy(v.addr, need ? need : 16);
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> slot & 1) && ss.vb[slot] == sp.buf && ss.vo[slot] == off) continue;
        ss.vb[slot] = sp.buf; ss.vo[slot] = off; ss.vb_known |= 1u << slot;
        vkCmdBindVertexBuffers(cb, slot, 1, &sp.buf, &off);
    }

    if (prof) {
        uint64_t tv_ = SDL_GetTicksNS();
        prof_vcopy += tv_ - prof_t3_;
        prof_vtx += tv_ - prof_t2_;
    }
    if (g_gpuprof_frame && gp_n) {
#if defined(__ANDROID__) || defined(__OHOS__)
        static int per_draw = -1;
        if (per_draw < 0) per_draw = getenv("LARECOMP_GPUPROF_DRAWS") != NULL;
        // Each row spans its mark to the next one. Mark before the draw so its time, count and shader stay together.
        if (per_draw)
            gp_mark(cb, "draw vs %llx fs %llx n %u inst %u%s", (unsigned long long)pr->code[0], (unsigned long long)pr->code[1],
                    use_index ? icount : count, inst, use_index ? " idx" : "");
#endif
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
    }
    // ---- draw
    if (!use_index) vkCmdDraw(cb, count, inst, first, base_inst);
    else vkCmdDrawIndexed(cb, icount, inst, 0, base_vertex, base_inst);
#if defined(__ANDROID__) || defined(__OHOS__)
    if (mali_tile_split && draw_inplace_feedback) mali_pass_feedback = true;
#endif
    if (g_debug_frame) pick_after_draw();
    gbuf_pm_put(st.program, pr->code[1], pr->fs_out_mask);
    pass_written |= draw_w;
    stat_draws++;
    cum_draws++;
    // Zihao Step 1: the draw as it was issued (draw_w: colour slots written after channel mask + depth / stencil),
    // and every texture both stages read (vertex stage -> VERTEX; fragment: input-attachment fetch variant -> FETCH,
    // otherwise SAMPLED). Read-only; does nothing unless LARECOMP_ZIHAO_ANALYZE=1.
    if (zihao_step1_on()) {
        if (zihao_step1_pass_cur() >= 0) {
            for (int sg = 0; sg < 2; sg++) {
                ShaderInfo *zsi = sg ? pr->fi : pr->vi;
                for (int i = 0; i < zsi->ntex && i < 64; i++) {
                    NvnTexEntry *ze = shader_texture_entry(sg, &zsi->tex[i]);
                    if (!ze || !ze->tex) continue;  // (unbound: nothing read)
                    NvnTexture *zt = ze->tex;
                    TexBackend *zb = (TexBackend *)zt->backend;
                    uint64_t zr = zihao_tex_res(zt, ze->has_view ? &ze->view : NULL, ze->has_view, zb ? (uint32_t)zb->format : 0, 1);
                    int zk = sg == 0 ? (int)ZIHAO_READ_VERTEX : (int)ZIHAO_READ_SAMPLED;
                    if (sg == 1 && pr->fetch_n) {
                        for (int k = 0; k < pr->fetch_n; k++)
                            if (pr->fetch_slot[k] == (uint8_t)i) {
                                zk = (int)ZIHAO_READ_FETCH;  // (the glsl_input_att variant: same-pixel reads only)
                                break;
                            }
                    }
                    zihao_step1_pass_read(zr, (uint8_t)zk, (uint8_t)i);
                }
            }
        }
        zihao_step1_pass_draw(draw_w, ((uint64_t)pr->code[1] << 32) | (uint32_t)pr->code[0]);
    }
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) LOG(" %ux%u/f%#x@%llx(%p)", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format,
                                (unsigned long long)st.rt.color[i]->addr, (void *)st.rt.color[i]);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (st.color_state[0] & 1)  // (target 0's blend: srcC dstC srcA dstA eqC eqA, as BlendState stores them)
        LOG("[draw]   blend0 %u %u %u %u eq %u %u color %.3f %.3f %.3f %.3f\n", st.blend[0][1], st.blend[0][2],
            st.blend[0][3], st.blend[0][4], st.blend[0][5], st.blend[0][6], st.blend_color[0], st.blend_color[1],
            st.blend_color[2], st.blend_color[3]);
    if (getenv("LARECOMP_DEBUG_TEXSTATE"))  // vertex attributes: guest format, stream, offset, stride
        for (int i = 0; i < 16; i++)
            if (pr->vi->attr_mask & (1u << i)) {
                uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
                uint32_t sn = (a >> 8) & 0x1F;
                LOG("[draw]   attr%d: fmt %#x stream %u off %u stride %u divisor %u buffer %llx size %llu\n", i, a & 0xFF, sn, a >> 13,
                    sn < (uint32_t)st.nstream ? st.stream[sn][0] : 0, sn < (uint32_t)st.nstream ? st.stream[sn][1] : 0,
                    sn < 16 ? (unsigned long long)st.vbuf[sn].addr : 0ull, sn < 16 ? (unsigned long long)st.vbuf[sn].size : 0ull);
            }
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats (=2: vertex cbufs whole)
        int full = atoi(getenv("LARECOMP_DEBUG_DATA")) >= 2;
        LOG("[draw]   depth range %.9g %.9g offset enables %#x factor %.9g units %.9g clamp %.9g\n",
            st.depth_range[0][0], st.depth_range[0][1], st.poly[3], st.poly_offset[0], st.poly_offset[1], st.poly_offset[2]);
        for (int c = 0; c < 18; c++) {
            if (!((pr->vi->cbuf_mask >> c) & 1)) continue;
            Range r = c >= 3 ? st.ubuf[0][c - 3] : (Range){0, 0};
            if (c == 1) r = (Range){st.program->stages[0].code_addr + st.program->stages[0].const_offset,
                                  st.program->stages[0].const_size};
            if (!r.addr) continue;
            const float *u = (const float *)(uintptr_t)r.addr;
            LOG("[draw]   vcb%d %llx size %u:", c, (unsigned long long)r.addr, (unsigned)r.size);
            for (int k = 0; k < (full ? 16384 : 160) && k * 4 < (int)r.size; k++) LOG(" %.9g", u[k]);
            LOG("\n");
        }
        for (int i = 0; full && i < 16 && i < st.nattrib; i++) {  // integer attributes (bone indices): their range
            uint32_t a = st.attrib[i], f = a & 0xFF, sn = (a >> 8) & 0x1F, n = f == 0x27 ? 4 : f == 0x0F ? 2 : f == 0x03 ? 1 : 0;
            if (!(pr->vi->attr_mask & (1u << i)) || sn >= 16 || sn >= (uint32_t)st.nstream || !st.vbuf[sn].addr) continue;
            uint64_t stride = st.stream[sn][0], nv = stride ? st.vbuf[sn].size / stride : 0;
            const uint8_t *p = (const uint8_t *)(uintptr_t)st.vbuf[sn].addr + (a >> 13);
            if (f == 0x25 || f == 0x0D) {  // (weights: vertices whose weights add up to nothing)
                uint32_t w = f == 0x25 ? 4 : 2;
                uint64_t z = 0, off3 = 0, off4 = 0;
                for (uint64_t v = 0; v < nv; v++) {
                    unsigned s = 0, s3 = 0;
                    for (uint32_t k = 0; k < w; k++) s += p[v * stride + k], s3 += k < 3 ? p[v * stride + k] : 0;
                    z += s == 0;
                    off4 += s < 252 || s > 258;
                    if (w != 4 || (s3 >= 252 && s3 <= 258)) continue;
                    if (off3++ < 4) {  // (the vertex's whole record: its indices beside)
                        LOG("[draw]   attr%d vertex %llu:", i, (unsigned long long)v);
                        for (uint64_t k = 0; k < stride && k < 16; k++) LOG(" %u", ((const uint8_t *)(uintptr_t)st.vbuf[sn].addr)[v * stride + k]);
                        LOG("\n");
                    }
                }
                LOG("[draw]   attr%d unorm: %llu vertices, %llu with all-zero weights, %llu whose first 3 don't add to 1, %llu all 4\n",
                    i, (unsigned long long)nv, (unsigned long long)z, (unsigned long long)off3, (unsigned long long)off4);
                continue;
            }
            if (!n) continue;
            unsigned mx = 0, hist[256] = {0};
            for (uint64_t v = 0; v < nv; v++)
                for (uint32_t k = 0; k < n; k++) { unsigned b = p[v * stride + k]; hist[b]++; if (b > mx) mx = b; }
            LOG("[draw]   attr%d ints: %llu vertices, max %u, values used:", i, (unsigned long long)nv, mx);
            for (unsigned b = 0; b < 256; b++) if (hist[b]) LOG(" %u", b);
            LOG("\n");
        }
        for (int s = 0; s < 8; s++) {  // (2 to 7: per-instance streams - a particle's own values)
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16 && (s < 2 || (uint64_t)k * 4 < st.vbuf[s].size); k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int k = 0; k < 4; k++)  // the vertex stage's storage buffers (LDG / STG through driver cb0 0x110..)
            if (st.sbuf[0][k].addr) {
                const uint32_t *u = (const uint32_t *)(uintptr_t)st.sbuf[0][k].addr;
                LOG("[draw]   vsbuf%d %llx size %llu:", k, (unsigned long long)st.sbuf[0][k].addr, (unsigned long long)st.sbuf[0][k].size);
                for (int j = 0; j < 32 && j * 4 < (int)st.sbuf[0][k].size; j++) LOG(" %08x", u[j]);
                LOG("\n");
            }
        for (int c = 0; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1)) continue;
            Range r = c >= 3 ? st.ubuf[1][c - 3] : (Range){0, 0};  // (hardware bank c: ubuf[c - 3]; 1: the shader's own)
            if (c == 1) r = (Range){st.program->stages[1].code_addr + st.program->stages[1].const_offset,
                                  st.program->stages[1].const_size};
            if (!r.addr) continue;
            const float *u = (const float *)(uintptr_t)r.addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)r.addr, (unsigned)r.size);
            for (int k = 0; k < 96 && k * 4 < (int)r.size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->vi->ntex && i < 64 && getenv("LARECOMP_DEBUG_TEXSTATE"); i++) {  // vertex textures
        NvnTexture *t = shader_texture_object(0, &pr->vi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   vtex%d: none\n", i); continue; }
        uint64_t n = t->layout.fmt && t->addr ? tegra_total_size(&t->layout) : 0, nz = 0;
        for (uint64_t k = 0; k < n; k += 64) nz += ((const uint8_t *)(uintptr_t)t->addr)[k] != 0;
        LOG("[draw]   vtex%d: %p %ux%ux%u f%#x target %u flags %#x addr %llx: image %d gpu_owned %d uploaded %d dynamic %d, guest nonzero %llu/%llu\n",
            i, (void *)t, t->width, t->height, t->depth, t->format, t->target, t->flags, (unsigned long long)t->addr, b != NULL,
            b ? b->gpu_owned : 0, b ? b->uploaded : 0, b ? b->dynamic : 0, (unsigned long long)nz, (unsigned long long)(n + 63) / 64);
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) {
            const ShaderTexture *stx = &pr->fi->tex[i];
            int slot = ((int)stx->handle_offset - 0x20) / 8;
            uint64_t h = shader_texture_handle(1, stx);
            LOG("[draw]   tex%d: none (handle offset %#x slot %d bindless %d c%u[%#x] (ubuf %llx size %llu) handle %llx, pool %d entries, type %d)\n",
                i, stx->handle_offset, slot, stx->bindless, stx->bindless_cbuf, stx->bindless_offset,
                stx->bindless_cbuf >= 3 && stx->bindless_cbuf < 21 ? (unsigned long long)st.ubuf[1][stx->bindless_cbuf - 3].addr : 0ull,
                stx->bindless_cbuf >= 3 && stx->bindless_cbuf < 21 ? (unsigned long long)st.ubuf[1][stx->bindless_cbuf - 3].size : 0ull, (unsigned long long)h,
                st.tpool ? st.tpool->count : -1, stx->type);
            continue;
        }
        LOG("[draw]   tex%d: %p %ux%u f%#x @%llx lv %u -> %ux%u scale %.4f %.4f%s%s\n", i, (void *)t, t->width, t->height, t->format,
            (unsigned long long)t->addr, b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0,
            b && b->scalable ? " scalable" : "", b && b->presented ? " presented" : "");
        {   // LARECOMP_DUMP_SAMPLED=<w>x<h>:<hex nvn format>: that sampled texture's every layer, level 0, raw (once a
            // debug frame, after the current pass: build/sampled_<w>x<h>_L<layer>.raw)
            // (<w>x<h>:<format>@<hex address>: only the one at that address)
            static int dw = -1, dh, df;
            static unsigned long long da;
            if (dw < 0) { dw = 0; const char *e = getenv("LARECOMP_DUMP_SAMPLED"); if (e) sscanf(e, "%dx%d:%x@%llx", &dw, &dh, &df, &da); }
            extern TexBackend *g_dump_sampled;
            static uint64_t dumped_frame = ~0ull;
            if (dw && b && (int)t->width == dw && (int)t->height == dh && (int)t->format == df && (!da || t->addr == da) &&
                dumped_frame != renderer_present_count()) {
                dumped_frame = renderer_present_count();
                g_dump_sampled = b;
            }
        }
        if (getenv("LARECOMP_DEBUG_TEXSTATE") && !b) {
            uint64_t n = t->layout.fmt && t->addr ? tegra_total_size(&t->layout) : 0, nz = 0;
            for (uint64_t k = 0; k < n; k += 64) nz += ((const uint8_t *)(uintptr_t)t->addr)[k] != 0;
            LOG("[draw]     no image yet: stride %llu flags %#x addr %llx levels %u layout bh %u, guest bytes nonzero %llu/%llu\n",
                (unsigned long long)t->stride, t->flags, (unsigned long long)t->addr, t->levels, t->layout.block_height_log2, (unsigned long long)nz, (unsigned long long)(n + 63) / 64);
        }
        if (getenv("LARECOMP_DEBUG_TEXSTATE") && b && t->addr) {  // where its texels come from: the CPU's memory or GPU work
            uint64_t n = t->layout.fmt ? tegra_total_size(&t->layout) : 0, nz = 0;
            for (uint64_t k = 0; k < n; k += 64) nz += ((const uint8_t *)(uintptr_t)t->addr)[k] != 0;
            LOG("[draw]     flags %#x addr %llx size %llu: gpu_owned %d uploaded %d dynamic %d, guest bytes nonzero %llu/%llu\n",
                t->flags, (unsigned long long)t->addr, (unsigned long long)n, b->gpu_owned, b->uploaded, b->dynamic,
                (unsigned long long)nz, (unsigned long long)(n + 63) / 64);
            const NvnTexEntry *te = shader_texture_entry(1, &pr->fi->tex[i]);
            LOG("[draw]     target %u depth %u layers %u swizzle %u %u %u %u | view %d setmask %#x swizzle %u %u %u %u levels %u+%u "
                "layers %u+%u format %#x target %u ds %u | shader type %d\n",
                t->target, t->depth, b->layers, t->swizzle[0], t->swizzle[1], t->swizzle[2], t->swizzle[3], te ? te->has_view : -1,
                te && te->has_view ? te->view.setmask : 0, te ? te->view.swizzle[0] : 0, te ? te->view.swizzle[1] : 0,
                te ? te->view.swizzle[2] : 0, te ? te->view.swizzle[3] : 0, te ? te->view.base_level : 0, te ? te->view.num_levels : 0,
                te ? te->view.min_layer : 0, te ? te->view.num_layers : 0, te ? te->view.format : 0, te ? te->view.target : 0,
                te ? te->view.ds_mode : 0, pr->fi->tex[i].type);
            uint64_t sh = shader_texture_handle(1, &pr->fi->tex[i]);
            uint32_t tsc = (uint32_t)(sh >> 20) & 0xFFF;
            if (st.spool && tsc < (uint32_t)st.spool->count) {
                const NvnSamplerDesc *sd = &((const NvnSamplerDesc *)st.spool->entries)[tsc];
                LOG("[draw]     sampler %u (handle %llx): min %u mag %u wrap %u %u lod %.3f..%.3f bias %.3f aniso %.1f compare %u/%u border %g %g %g %g\n", tsc,
                    (unsigned long long)sh, sd->min_filter,
                    sd->mag_filter, sd->wrap[0], sd->wrap[1], sd->lod_min, sd->lod_max, sd->lod_bias, sd->max_aniso, sd->compare_mode, sd->compare_func,
                    sd->border[0], sd->border[1], sd->border[2], sd->border[3]);
            }
        }
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, uint64_t row_stride, uint64_t img_stride,
                             const FormatInfo **fi, int32_t rg[6], int *level, uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = row_stride ? row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = img_stride ? img_stride : *row * hb;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst, uint64_t row_stride, uint64_t img_stride) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    {   extern uint64_t nvn_watch_texaddr(void);
        uint64_t wa = nvn_watch_texaddr();
        if (wa && t && t->addr <= wa && wa < t->addr + tegra_total_size(&t->layout))
            LOG("[watch] frame %llu: buffer %llx -> texture %ux%ux%u f%#x region %d %d %d %d %d %d\n", (unsigned long long)renderer_present_count(),
                (unsigned long long)src, t->width, t->height, t->depth, t->format, dst->region[0], dst->region[1], dst->region[2],
                dst->region[3], dst->region[4], dst->region[5]);
    }
    if (!t || !src) return;
    if (zihao_step1_on()) {  // (Zihao Step 1: upload into a texture between passes)
        TexBackend *ztb = (TexBackend *)t->backend;
        zihao_step1_frame_access(zihao_tex_res(t, dst->has_view ? &dst->view : NULL, dst->has_view, ztb ? (uint32_t)ztb->format : 0, 1), 1);
    }
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, row_stride, img_stride, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    if (b->bc_astc_mode != VK_BC_ASTC_NONE) {
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> BC-transcoded ASTC texture copy skipped (%ux%u nvn %#x)\n",
                            t->width, t->height, t->format);
        return;
    }
#endif
    renderer_mark_gpu_owned(t);
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    bool depth16_expand = vk_depth16_wide(t->format, b->format);
    uint32_t out_bpb = fi->bpb == 3 || depth16_expand ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else if (depth16_expand) {
                for (uint32_t x = 0; x < wb; x++) {
                    uint16_t value;
                    memcpy(&value, sr + x * 2, sizeof value);
                    uint32_t wide = vk_depth16_out(value, b->format);
                    memcpy(dr + x * 4, &wide, sizeof wide);
                }
            } else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst, uint64_t row_stride, uint64_t img_stride) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    {   static int nlog;  // LARECOMP_LOG_READBACK=1: the game's texture readbacks (the save thumbnail is one)
        if (getenv("LARECOMP_LOG_READBACK") && nlog++ < 20) LOG("[vk] texture -> buffer %p %ux%u f%#x flags %#x -> %llx\n", (void *)t, t ? t->width : 0, t ? t->height : 0,
                             t ? t->format : 0, t ? t->flags : 0, (unsigned long long)dst);
    }
    if (!t || !dst || dst < HEAP_BASE) return;
    t = alias_read(t);
    if (zihao_step1_on()) {  // (Zihao Step 1: readback of a texture between passes)
        TexBackend *ztb = (TexBackend *)t->backend;
        zihao_step1_frame_access(zihao_tex_res(t, src->has_view ? &src->view : NULL, src->has_view, ztb ? (uint32_t)ztb->format : 0, 1), 0);
    }
    vk_end_pass();
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_bc_shadows_resolve(NULL, NULL, NULL, 0);
#endif
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, row_stride, img_stride, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    bool depth16_pack = vk_depth16_wide(t->format, b->format);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    uint64_t readback_size = depth16_pack ? total * 2 : total;
    VkSpan out = vk_readback(readback_size);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    vk_readback_ready(readback_size);
    if (depth16_pack) {
        // The guest buffer is D16 even though the host image is D32 or D24. Preserve guest row/image strides.
        for (uint32_t z = 0; z < nz; z++)
            for (uint32_t y = 0; y < (uint32_t)rg[4]; y++)
                for (uint32_t x = 0; x < (uint32_t)rg[3]; x++) {
                    uint32_t wide;
                    memcpy(&wide, (const uint8_t *)out.ptr + (uint64_t)z * img * 2 + (uint64_t)y * row * 2 + x * 4, sizeof wide);
                    uint16_t value = vk_depth16_in(wide, b->format);
                    memcpy((uint8_t *)(uintptr_t)dst + (uint64_t)z * img + (uint64_t)y * row + x * 2, &value, sizeof value);
                }
    } else memcpy((void *)(uintptr_t)dst, out.ptr, total);
    {   static int nlog;
        if (getenv("LARECOMP_LOG_READBACK") && nlog++ < 20) {
            uint64_t nz = 0;
            for (uint64_t k = 0; k < total; k += 4) nz += ((const uint32_t *)out.ptr)[k / 4] != 0;
            LOG("[vk]   read back %llu bytes (%llu words nonzero), gpu_owned %d, aliased %d, level %d region %d %d %d %d %d %d\n",
                (unsigned long long)total, (unsigned long long)nz, b->gpu_owned, t != (NvnTexture *)(uintptr_t)src->tex, level,
                rg[0], rg[1], rg[2], rg[3], rg[4], rg[5]);
        }
    }
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    {   extern uint64_t nvn_watch_texaddr(void);
        NvnTexture *ws = (NvnTexture *)(uintptr_t)src->tex, *wd = (NvnTexture *)(uintptr_t)dst->tex;
        uint64_t wa = nvn_watch_texaddr();
        bool in_s = ws && ws->addr <= wa && wa < ws->addr + tegra_total_size(&ws->layout);
        bool in_d = wd && wd->addr <= wa && wa < wd->addr + tegra_total_size(&wd->layout);
        if (wa && (in_s || in_d))
            LOG("[watch] frame %llu: copy %ux%u f%#x @%llx -> %ux%u f%#x @%llx\n", (unsigned long long)renderer_present_count(),
                ws ? ws->width : 0, ws ? ws->height : 0, ws ? ws->format : 0, ws ? (unsigned long long)ws->addr : 0ull,
                wd ? wd->width : 0, wd ? wd->height : 0, wd ? wd->format : 0, wd ? (unsigned long long)wd->addr : 0ull);
    }
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    if (zihao_step1_on()) {  // (Zihao Step 1: whole-image copy between passes: src read, dst written)
        TexBackend *zsb = (TexBackend *)st_->backend, *zdb = (TexBackend *)dt->backend;
        uint64_t zsr = zihao_tex_res(st_, src->has_view ? &src->view : NULL, src->has_view, zsb ? (uint32_t)zsb->format : 0, 1);
        uint64_t zdr = zihao_tex_res(dt, dst->has_view ? &dst->view : NULL, dst->has_view, zdb ? (uint32_t)zdb->format : 0, 1);
        zihao_step1_frame_copy(zsr, zdr);
    }
    vk_end_pass();
#if defined(__ANDROID__) || defined(__OHOS__)
    vk_bc_shadows_resolve(NULL, NULL, NULL, 0);
#endif
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false);
    (void)renderer_is_gpu_owned(dt);
    TexBackend *d = dt->backend;
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
#if defined(__ANDROID__) || defined(__OHOS__)
    // ASTC images lack BLIT_DST_BIT (and may lack BLIT_SRC_BIT; BC5 LA remaps G->A): only exact same-format copies allowed.
    bool same_copy = s->samples == d->samples && sw == dw && sh == dh && s->format == d->format &&
                     s->bc_astc_mode == d->bc_astc_mode;
    if (!same_copy &&
        (s->bc_astc_mode != VK_BC_ASTC_NONE || d->bc_astc_mode != VK_BC_ASTC_NONE ||
         vk_format_is_astc_ldr(d->format))) {
        static int nlog;
        if (nlog++ < 5) LOG("[vk] ASTC/BC-transcoded copy skipped (%d/%u -> %d/%u %dx%d -> %dx%d)\n",
                            s->format, s->bc_astc_mode, d->format, d->bc_astc_mode, sw, sh, dw, dh);
        return;
    }
#endif
    d = vk_tex(dt, true);
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format
#if defined(__ANDROID__) || defined(__OHOS__)
        && s->bc_astc_mode == d->bc_astc_mode
#endif
    ) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format) && vk_format_filters_linear(s->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

// fs: present.frag, present_a.frag (the texture's own alpha: debug pass dumps) or present_bicubic.frag (Scaling filter)
static VkPipeline present_pipeline_fs(VkFormat fmt, const char *fs) {
    static struct { VkFormat f; const char *fs; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].f == fmt && !strcmp(cache[i].fs, fs)) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    if (!g_vk.dyn_render) {  // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat(1, &fmt, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, ms.rasterizationSamples);
        if (!crp) return VK_NULL_HANDLE;
        pi.pNext = ri.pNext, pi.renderPass = crp;
    }
    VkPipeline p = VK_NULL_HANDLE;
    if (pcache_create_graphics(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS || !p) {
        LOG("[vk] present pipeline failed\n");
        return VK_NULL_HANDLE;
    }
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].fs = fs; cache[i].p = p; break; }
    return p;
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
uint32_t vk_dump_depth_layer = ~0u;
static VkImageView raw_view(TexBackend *b) {
    if (vk_dump_depth_layer != ~0u && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        static const VkComponentMapping id0 = {0};
        return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, vk_dump_depth_layer, 1, id0, VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs, VkFormat fmt) {
    static struct { const char *fs; VkFormat f; VkPipeline p; } cache[16];
    for (int i = 0; i < 16; i++) if (cache[i].p && cache[i].fs == fs && cache[i].f == fmt) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    if (!g_vk.dyn_render) {  // (no dynamic rendering: against a compatible render pass, rpcompat.c)
        VkRenderPass crp = vk_rp_compat(1, &fmt, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, ms.rasterizationSamples);
        if (!crp) return VK_NULL_HANDLE;
        pi.pNext = ri.pNext, pi.renderPass = crp;
    }
    VkPipeline p = VK_NULL_HANDLE;
    if (pcache_create_graphics(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS || !p) {
        LOG("[vk] post pipeline failed\n");
        return VK_NULL_HANDLE;
    }
    for (int i = 0; i < 16; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h in format f (kept until the size or format changes). 0, 1: SMAA edges / weights, 2: SMAA
// output, 3, 4: FSR EASU / RCAS (or SGSR) of the presented image; 5, 6: the same of the 3D scene (scene_upscale).
enum { POST_IMAGES = 12 };  // (7: the Color pass; 8 reserved for RT mask; 9: RT AO composite; 10: RT reflection composite)
static TexBackend *post_image(int i, uint32_t w, uint32_t h, VkFormat f) {
    static TexBackend img[POST_IMAGES];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        // (the scene's EASU output, A2B10G10R10: compressed (UBWC) on Turnip, RCAS's texelFetch of it read 16x4 blocks
        // of zeros - black dashes in the grass, about one a frame on the Adreno 830; uncompressed with a mutable
        // format, as SGSR's single pass and an RGBA8 intermediate showed none either)
        bool plain = i == 5 && f == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &fp);
        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        // OHOS: XEngine spatial upscale may write its output image through storage; add the usage when the format
        // supports it (other post passes ignore the extra bit).
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .flags = plain ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                                .format = f, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = usage};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    VkPipeline pipe = post_pipeline(fs, dst->format);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    if (!pipe) return;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    if (!vk_begin_rendering(cb, &ri, &dst->format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT)) return;
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    ss_forget();  // (static-VI pipeline and another layout: draws re-bind state)
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

// OHOS Video > 3D LUT: files/lut.cube uploaded as a 4x4-byte (RGBA8) 3D texture. Linear filtering is mandatory for
// RGBA8, unlike R32G32B32A32_SFLOAT, and 8-bit per channel matches how most .cube files are authored.
static TexBackend g_lut_tex;
static bool g_lut_valid;
static uint32_t g_lut_n;
static float g_lut_dmin, g_lut_dmax;
static long g_lut_src_size;
static long long g_lut_src_mtime;
static bool g_lut_missing_logged;

static void lut_drop(void) {
    if (g_lut_tex.image) {
        vk_views_forget(&g_lut_tex);
        vk_defer_image(g_lut_tex.image, g_lut_tex.mem);
    }
    memset(&g_lut_tex, 0, sizeof g_lut_tex);
    g_lut_valid = false;
    g_lut_n = 0;
}

static bool lut_ensure(VkCommandBuffer cb) {
    if (!g_settings.lut_enabled) return false;
    struct stat st;
    if (stat("lut.cube", &st) != 0) {
        if (!g_lut_missing_logged) {
            LOG("[lut] enabled but lut.cube not found (import a .cube file in Settings > 画面 > 3D LUT)\n");
            g_lut_missing_logged = true;
        }
        return false;
    }
    if (g_lut_valid && st.st_size == g_lut_src_size && (long long)st.st_mtime == g_lut_src_mtime) return true;
    OhosLutData d;
    if (!ohos_lut_load_cube("lut.cube", &d)) return false;
    lut_drop();
    uint32_t n = d.size;
    size_t texels = (size_t)n * n * n;
    uint8_t *bytes = (uint8_t *)malloc(texels * 4);
    if (!bytes) { ohos_lut_free(&d); return false; }
    for (size_t i = 0; i < texels; i++) {
        for (int k = 0; k < 3; k++) {
            float v = d.rgba[i * 4 + k];
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            bytes[i * 4 + k] = (uint8_t)(v * 255.0f + 0.5f);
        }
        bytes[i * 4 + 3] = 255;
    }
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D,
                            .format = fmt, .extent = {n, n, n}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img = VK_NULL_HANDLE;
    VmaAllocation mem = VK_NULL_HANDLE;
    VkResult r = vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL);
    if (r != VK_SUCCESS) {
        LOG("[lut] vmaCreateImage 3D failed r=%d\n", (int)r);
        free(bytes); ohos_lut_free(&d); return false;
    }
    memset(&g_lut_tex, 0, sizeof g_lut_tex);
    g_lut_tex.image = img; g_lut_tex.mem = mem; g_lut_tex.format = fmt;
    g_lut_tex.width = g_lut_tex.height = g_lut_tex.depth = n;
    g_lut_tex.layers = 1; g_lut_tex.levels = 1; g_lut_tex.samples = 1;
    g_lut_tex.aspect = VK_IMAGE_ASPECT_COLOR_BIT; g_lut_tex.base_type = VK_IMAGE_VIEW_TYPE_3D;
    vk_image_init_layout(cb, img, g_lut_tex.aspect);
    VkSpan sp = vk_transient_copy(bytes, (uint64_t)texels * 4, 16);
    VkBufferImageCopy bc = {.bufferOffset = sp.off,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {n, n, n}};
    vkCmdCopyBufferToImage(cb, sp.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
    g_lut_n = n;
    g_lut_dmin = d.domain_min[0];
    g_lut_dmax = d.domain_max[0];
    g_lut_src_size = st.st_size;
    g_lut_src_mtime = (long long)st.st_mtime;
    g_lut_valid = true;
    g_lut_missing_logged = false;
    LOG("[lut] uploaded 3D texture %ux%ux%u (RGBA8, %.0f..%.0f)\n", n, n, n, g_lut_dmin, g_lut_dmax);
    free(bytes);
    ohos_lut_free(&d);
    return true;
}

static VkImageView lut_view(void) {
    static const VkComponentMapping id = {0};
    return vk_image_view(&g_lut_tex, VK_IMAGE_VIEW_TYPE_3D, g_lut_tex.format, 0, 1, 0, 1, id,
                         VK_IMAGE_ASPECT_COLOR_BIT);
}

static void post_pass_lut(VkCommandBuffer cb, const char *fs, VkImageView src, VkImageView lut_view,
                          TexBackend *dst, const float pc[8]) {
    VkPipeline pipe = post_pipeline(fs, dst->format);
    if (!pipe) return;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    if (!vk_begin_rendering(cb, &ri, &dst->format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT)) return;
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[2] = {
        {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL},
        {vk_default_sampler(true), lut_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[2];
    for (int i = 0; i < 2; i++) {
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds,
                                      .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    vk_end_rendering(cb);
}

// The Scaling filter this frame: the setting's (Settings > Video), or bilinear in turns with LARECOMP_AB=<frames>:sfilter
// (an A/B of the filter's cost in one run: post_process and vk_present_draw ask in the same frame).
static int scale_filter_now(void) { return AB("sfilter") == 1 ? SCALE_FILTER_BILINEAR : g_settings.scale_filter; }

// The view the present samples: the game image, or its anti-aliased / upscaled / color-graded version. ow x oh: the
// whole image's size in the window (its crop is drawn into the viewport). *iw x *ih: the returned view's image size.
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d, uint32_t *iw_out, uint32_t *ih_out) {
    VkImageView v = raw_view(b);
    *iw_out = b->width, *ih_out = b->height;
    bool smaa = g_settings.antialias == AA_SMAA, fxaa = g_settings.antialias == AA_FXAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    bool upscale = ow > b->width + 1 || oh > b->height + 1;  // (an upscale only)
    // The final image (scene already upscaled, and the HUD) below the window - Output resolution 1080p / Auto on a
    // 1440-line screen: the present's own sampling (Video > Scaling filter, vk_present_draw), whichever upscaler is
    // chosen. FSR 1's two passes ran here again over the whole window (~3 ms of the Adreno 830's frame at 3200x1440),
    // and SGSR 1's one took 1.9 ms against bilinear's 0.14, with no difference to see in the HUD or the scene at a
    // scale of 1.33 (POCO F7 Ultra, 2026-10-26): the scene had its own upscale already. Scaling filter "AMD FSR 1" runs
    // FSR 1 here, by choice. LARECOMP_PRESENT_UPSCALE (over the setting, A/B): =sgsr: SGSR 1, =setting: the Upscaler's
    // - both only with the Upscaler on FSR 1 / SGSR 1 -, anything else: none.
    static int pmode = -1;
    if (pmode < 0) {
        const char *e = getenv("LARECOMP_PRESENT_UPSCALE");
        pmode = !e ? 98 : !strcmp(e, "sgsr") ? UPSCALE_SGSR1 : !strcmp(e, "setting") ? 99 : UPSCALE_BILINEAR;
    }
    int up = pmode == 98 ? (scale_filter_now() == SCALE_FILTER_FSR1 ? UPSCALE_FSR1 : UPSCALE_BILINEAR)
           : pmode == 99 ? g_settings.upscaler : pmode;
    bool fsr = upscale && (up == UPSCALE_FSR1 || up == UPSCALE_SGSR1) &&
               (pmode == 98 || g_settings.upscaler == UPSCALE_FSR1 || g_settings.upscaler == UPSCALE_SGSR1);
    if (fsr) *iw_out = ow, *ih_out = oh;  // (Video > Color after it keeps that size)
    bool color = g_settings.color_saturation != 1.0f || g_settings.color_contrast != 1.0f || g_settings.color_brightness != 1.0f;
    bool fuse_color = fxaa && color && !g_settings.lut_enabled && !getenv("LARECOMP_NO_FUSED_COLOR");  // one full-screen pass instead of FXAA + color
    if (!smaa && !fxaa && !fsr && !color && !g_settings.lut_enabled) return v;
    gp_mark(cb, "present: %s%s%s %ux%u -> %ux%u", smaa ? "smaa " : fxaa ? "fxaa " : "", !fsr ? "" : up == UPSCALE_SGSR1 ? "sgsr1" : "easu+rcas", color ? (fuse_color ? " color(fused)" : " color") : "",
            b->width, b->height, ow, oh);
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    bool lut_on = g_settings.lut_enabled && lut_ensure(cb);
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM), *weights = post_image(1, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM);
        TexBackend *out = post_image(2, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        v = post_view(out);
    } else if (fxaa) {  // FXAA (shaders.c fxaa.frag): one pass; grade into the same pass when fused
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h, 0, 0, 0, 0};
        if (fuse_color) {
            m[4] = g_settings.color_saturation;
            m[5] = g_settings.color_contrast;
            m[6] = 1.0f / g_settings.color_brightness;
            color = false;
        }
        TexBackend *out = post_image(2, b->width, b->height, VK_FORMAT_R8G8B8A8_UNORM);
        VkImageView in[3] = {v};
        post_pass(cb, "fxaa.frag", in, 1, out, m, false);
        v = post_view(out);
    }
    if (fsr) gp_mark(cb, "present: upscale");  // ([gpuprof]: the AA pass's own row above, the upscale's here)
    if (fsr && up == UPSCALE_SGSR1) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *o = post_image(3, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
        float ps[8] = {1.0f / iw, 1.0f / ih, iw, ih, (float)ow, (float)oh};
        VkImageView si[3] = {v};
        post_pass(cb, "sgsr1.frag", si, 1, o, ps, false);
        v = post_view(o);
    } else if (fsr) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh, VK_FORMAT_R8G8B8A8_UNORM), *r = post_image(4, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        float pr[8] = {exp2f(-fmaxf(0.0f, g_settings.sharpness)), 0, 0, 0, (float)ow, (float)oh};  // (Video > Sharpness; default 0.2 stops)
        VkImageView ri_[3] = {post_view(e)};
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
    }
    if (color || lut_on) {  // Video > Color / 3D LUT: the last pass, at the size of the image it gets (b's, or the upscaled ow x oh)
        uint32_t cw = fsr ? ow : b->width, ch = fsr ? oh : b->height;
        TexBackend *o = post_image(7, cw, ch, VK_FORMAT_R8G8B8A8_UNORM);
        float pc[8] = {g_settings.color_saturation, g_settings.color_contrast, 1.0f / g_settings.color_brightness,
                       0.0f, 0, 0, 0, 0};
        VkImageView ci_[3] = {v};
        if (lut_on) {
            float ls = g_settings.lut_strength;
            if (ls < 0.0f) ls = 0.0f;
            if (ls > 1.0f) ls = 1.0f;
            pc[3] = ls;
            pc[4] = (float)g_lut_n;
            pc[5] = g_lut_dmin;
            pc[6] = g_lut_dmax;
            gp_mark(cb, "present: color + lut");
            post_pass_lut(cb, "color_lut.frag", v, lut_view(), o, pc);
        } else {
            gp_mark(cb, "present: color");
            post_pass(cb, "color.frag", ci_, 1, o, pc, false);
        }
        v = post_view(o);
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    gp_mark(cb, "present: the final image drawn to the window");  // ([gpuprof]: apart from the AA / upscale passes)
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || g_settings.antialias != psm || fsr != pfs)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : fxaa ? " fxaa" : "",
                !fsr ? "" : up == UPSCALE_SGSR1 ? " sgsr1" : " fsr1", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = g_settings.antialias; pfs = fsr;
    }
    return v;
}

// ---- the upscaler at the scene -> final image composite (Video > Upscaler: AMD FSR 1, Snapdragon GSR 1; SavageWind-
// Recomp's). The 3D scene's targets are at the internal resolution (textures.c RS_SCENE), the final image at the
// screen's (RS_OUT), and the game's composite draw would scale the scene up bilinearly. Before that draw, EASU + RCAS
// (or SGSR 1) bring the scene to its size in the final image, in the scene's own format (10-bit: no banding); the draw
// then samples that at 1:1 (texture_info). LARECOMP_SCENE_UPSCALE=0: the game's own bilinear composite (A/B).
static void scene_upscale(Prog *pr, CmdRec *r) {
    static const char rt_ao_fs[] = "rt_ao_composite.frag";  // stable pointer: post_pipeline caches by fs pointer
    scene_up.t = NULL;
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_SCENE_UPSCALE") ? atoi(getenv("LARECOMP_SCENE_UPSCALE")) : 1;
    int mode = g_settings.upscaler;
    bool mode_up = mode == UPSCALE_FSR1 || mode == UPSCALE_SGSR1 || mode == UPSCALE_HARMONY;
    extern int vk_ab(const char *what);
    if (AB("sgsr") == 1) mode = UPSCALE_SGSR1, mode_up = true;
    bool rt_wanted = ohos_rt_render_ao_mask_available();  // RT-P2a/P2b: fresh mask pending/prepared for this frame
    VkImageView rt_ao = NULL;
    if (!rt_wanted && (!on || !mode_up)) return;  // RT off: unchanged behaviour
    if (!on && !rt_wanted) return;
    if (!mode_up && !rt_wanted) return;
    NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!rt || r->x[2] > 6 || !pr->fi->ntex || vk_texture_scale_group(rt) != RS_OUT) return;
    const float *vp = st.viewport[0];
    if (vp[2] < rt->width * 0.5f || vp[3] < rt->height * 0.5f) return;  // (a composite fills most of the image)
    float osx, osy;
    renderer_texture_scale(rt, &osx, &osy);
    uint32_t ow = (uint32_t)lroundf(vp[2] * osx), oh = (uint32_t)lroundf(vp[3] * osy);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        // the scene: a full-size scene target (not one of its reduced steps: bloom, blur)
        if (!t || t->target != 1 || vk_texture_scale_group(t) != RS_SCENE || t->width * 2 < vp[2] || t->height * 2 < vp[3]) continue;
        TexBackend *b = vk_tex(t, false);
        if (!b->image || b->layers != 1 || b->samples != 1 || b->depth != 1 || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) continue;
        bool same = ow <= b->width + 1 && oh <= b->height + 1;
        if (same && !rt_wanted) return;  // (at its size in the final image already)
        if (!same && !mode_up) continue;  // RT AO only: cannot upscale without an upscaler configured
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        static const VkComponentMapping id = {0};
        VkImageView scene_view = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        if (rt_wanted && !rt_ao) {
            // Deferred once-per-frame work: copy G-buffer, build BLAS/TLAS, run XEG VisibleMask.
            rt_ao = (VkImageView)ohos_rt_render_ao_mask_prepare((void *)cb);
            if (!rt_ao) {
                rt_wanted = false;
                if (!mode_up || same) return;
            }
        }
        VkImageView rt_refl = NULL;
        if (rt_ao && ohos_rt_render_reflection_wanted())
            rt_refl = (VkImageView)ohos_rt_render_reflection_resolve((void *)cb, (void *)scene_view);
        float iw = (float)b->width, ih = (float)b->height;
        VkImageView in[3] = {scene_view};
        TexBackend *o;
        if (same) {
            // RT-P2a: 1:1 scene (no upscaler): composite AO straight from the scene into a post copy.
            o = post_image(6, b->width, b->height, b->format);
            VkImageView ci[3] = {in[0], rt_ao};
            float pc[8] = {1.0f / iw, 1.0f / ih, ohos_rt_render_ao_strength(), ohos_rt_render_shadow_strength(), 0, 0, 0, 0};
            gp_mark(cb, "scene rtao composite %ux%u", b->width, b->height);
            post_pass(cb, rt_ao_fs, ci, 2, o, pc, false);
        } else {
        o = post_image(6, ow, oh, b->format);
        gp_mark(cb, "scene upscale %ux%u -> %ux%u: %s", b->width, b->height, ow, oh,
                mode == UPSCALE_SGSR1 ? "sgsr1" : mode == UPSCALE_HARMONY ? "harmony(xeg)" : "easu");
        if (mode == UPSCALE_HARMONY) {
            // OHOS: XEngine Kit spatial upscale (opt-in Video > Upscaler > HarmonyOS). If libxengine/XEG_spatial_upscale
            // is unavailable or creation fails, fall back to SGSR1 so the frame is still upscaled.
            if (!ohos_xeg_spatial_upscale(g_vk.dev, cb, in[0], post_view(o), b->width, b->height, ow, oh,
                                          (int)b->format, g_settings.sharpness)) {
                LOG("[post] scene %ux%u -> %ux%u harmony(XEG) unavailable, falling back to sgsr1\n",
                    b->width, b->height, ow, oh);
                mode = UPSCALE_SGSR1;
                float ps[8] = {1.0f / iw, 1.0f / ih, iw, ih, (float)ow, (float)oh};
                post_pass(cb, "sgsr1.frag", in, 1, o, ps, false);
            }
        } else if (mode == UPSCALE_SGSR1) {
            float ps[8] = {1.0f / iw, 1.0f / ih, iw, ih, (float)ow, (float)oh};
            post_pass(cb, "sgsr1.frag", in, 1, o, ps, false);
        } else {
            TexBackend *e = post_image(5, ow, oh, b->format);
            float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
            post_pass(cb, "easu.frag", in, 1, e, pe, false);
            gp_mark(cb, "scene upscale: rcas");
            float pr_[8] = {exp2f(-fmaxf(0.0f, g_settings.sharpness)), 0, 0, 0, (float)ow, (float)oh};
            VkImageView ri[3] = {post_view(e)};
            post_pass(cb, "rcas.frag", ri, 1, o, pr_, false);
        }
        if (rt_ao) {  // RT-P2a: multiply the upscaled scene by the RTAO visible mask, then hand that to the UI shaders
            TexBackend *o2 = post_image(9, ow, oh, b->format);
            VkImageView ci[3] = {post_view(o), rt_ao};
            float pc[8] = {1.0f / (float)ow, 1.0f / (float)oh, ohos_rt_render_ao_strength(), ohos_rt_render_shadow_strength(), 0, 0, 0, 0};
            post_pass(cb, rt_ao_fs, ci, 2, o2, pc, false);
            o = o2;
        }
        }
        if (rt_refl) {  // RT-P3: blend resolved water/wet reflections over the upscaled scene
            TexBackend *o3 = post_image(10, ow, oh, b->format);
            VkImageView ci[3] = {post_view(o), rt_refl};
            float pc[8] = {1.0f / (float)ow, 1.0f / (float)oh, ohos_rt_render_reflection_strength(), 0, 0, 0, 0, 0};
            gp_mark(cb, "scene rt reflection composite %ux%u", ow, oh);
            post_pass(cb, "rt_reflect_composite.frag", ci, 2, o3, pc, false);
            o = o3;
        }
        vk_full_barrier(cb);
        scene_up.t = t;
        scene_up.img = o;
        scene_up.view = post_view(o);
        scene_up.sx = (float)ow / (float)t->width;
        scene_up.sy = (float)oh / (float)t->height;
        static uint32_t lw, lh, low, loh;
        static int lmode = -1;
        int logmode = rt_ao ? 2 : mode;
        if (b->width != lw || b->height != lh || ow != low || oh != loh || logmode != lmode)
            LOG("[post] scene %ux%u -> %s %ux%u (format %d)\n", b->width, b->height,
                rt_ao ? (same ? "rtao(1:1)" : "rtao+upscale") : mode == UPSCALE_SGSR1 ? "sgsr1" : mode == UPSCALE_HARMONY ? "xeg" : "fsr1",
                ow, oh, b->format);
        lw = b->width; lh = b->height; low = ow; loh = oh; lmode = logmode;
        return;
    }
}

// Settings > Video > "Scaling filter" (g_settings.scale_filter) acts here, the one place the final image (3D scene and
// HUD) is resized to the window, and only when the image is smaller than its place: Output resolution below the
// screen's lines. Bilinear: the linear sampler, as the present always was; Nearest neighbor: the nearest sampler;
// Bicubic: present_bicubic.frag (shaders.c); AMD FSR 1: post_process's EASU + RCAS to the image's size in the window,
// then drawn 1:1. Drawn 1:1 (Output resolution Screen, FSR 1 done): bilinear, whatever is chosen. Not the 3D scene's
// upscale into the final image (Upscaler: scene_upscale) nor the anti-aliasing / color (post_process), which come before.
static int g_present_scaled = -1;  // (-1: no game image presented yet - the start screen's Settings)
// menu.mm: the last present scaled the final image up, or nothing presented yet (the row stays usable before playing)
bool vk_present_scaled(void) { return g_present_scaled != 0; }

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    double ow = pv[6] > 0 ? vw / pv[6] : vw, oh = pv[7] > 0 ? vh / pv[7] : vh;  // (the whole image's size in the window)
    uint32_t iw, ih;
    VkImageView src = post_process(cb, b, ow, oh, &iw, &ih);
    g_present_scaled = ow > b->width + 1 || oh > b->height + 1;
    int filter = ow > iw + 1 || oh > ih + 1 ? scale_filter_now() : SCALE_FILTER_BILINEAR;
    if (filter == SCALE_FILTER_FSR1) filter = SCALE_FILTER_BILINEAR;  // (LARECOMP_PRESENT_UPSCALE=none: not run)
    VkPipeline p = filter == SCALE_FILTER_BICUBIC ? present_pipeline_fs(g_vk.sc_format, "present_bicubic.frag") : VK_NULL_HANDLE;
    if (!p) {  // (the bicubic pipeline failed: bilinear)
        if (filter == SCALE_FILTER_BICUBIC) filter = SCALE_FILTER_BILINEAR;
        p = present_pipeline_fs(g_vk.sc_format, "present.frag");
    }
    {
        static int last = -1;
        int now = filter * 2 + (iw != b->width);
        if (now != last)
            LOG("[present] %ux%u -> %.0fx%.0f: %s\n", iw, ih, ow, oh, filter == SCALE_FILTER_NEAREST ? "nearest"
                : filter == SCALE_FILTER_BICUBIC ? "bicubic" : iw != b->width ? "fsr1 done, bilinear 1:1" : "bilinear");
        last = now;
    }
    if (!p || !vk_rendering_active()) return;
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(filter != SCALE_FILTER_NEAREST), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pv);
    ss_forget();  // (static-VI pipeline and another layout: draws re-bind state)
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// MLN present (device.c vk_mln_present_image): the game image into the window image (the viewport is set by the
// caller: the aspect-fitted, centred box), a plain SDR copy like vk_present_draw with pv[2] = 0.
// b122: NOT vk_present_rotate - with the HDR compose pass on (HDR Vivid), vk_frame_end's pre-rotation pass
// (vk_present_rotate, below) converts the whole window image once (sRGB/BT.709 -> BT.2020 + PQ), as in the legacy
// path. Converting here too PQ-encoded the PQ values again: the whole MLN frame came out dark and grey.
void vk_present_image_copy(VkCommandBuffer cb, VkImageView src) {
    VkPipeline p = present_pipeline_fs(g_vk.sc_format, "present.frag");
    if (!p || !vk_rendering_active()) return;
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    float pv[12] = {0, 0, 0, 0, 0, 0, 1, 1, 0, 1, 1, 0.60f};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pv);
    ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Pre-rotation (device.c vk_frame_end): the landscape window image src into the portrait window image whose rendering
// is begun, turned a quarter (mode 1 / 2, present.vert), texel for texel.
void vk_present_rotate(VkCommandBuffer cb, VkImageView src, int mode) {
    VkPipeline p = present_pipeline_fs(g_vk.sc_format, "present.frag");
    if (!p) return;
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(false), src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    float pv[12] = {0, (float)mode, 0, 0, 0, 0, 1, 1, 0, 1, 1, 0.60f};
    // Final full-frame pass: HDR10 / HDR Vivid conversion (sRGB/BT.709 -> BT.2020 + PQ) lives here so the game frame,
    // ImGui menu and performance overlay are all converted together. mode 0 is the identity compose (no rotation).
    // pv[8..11] carry the live brightness-curve tuning: {curve_on, gamma, highlight_gain, knee}.
    if (ohos_hdr_should_encode()) {
        pv[2] = 1.0f;
        pv[3] = (float)ohos_hdr_white_nits();
        float tune[4] = {0, 1, 1, 0.60f};
        ohos_hdr_get_tune(tune);
        pv[8] = tune[0], pv[9] = tune[1], pv[10] = tune[2], pv[11] = tune[3];
    }
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pv);
    ss_forget();
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// (debug frame, LARECOMP_DEBUG_RAW_PASSES=1) a color target's texels as they are, level 0 / layer 0: <path>.raw, its
// Vulkan format and size in the log - the PNGs clip HDR values at 1
static void save_texture_raw(TexBackend *b, const char *path) {
    uint32_t bpp = 0;
    switch (b->format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT: bpp = 8; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: bpp = 16; break;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: bpp = 4; break;
    case VK_FORMAT_R16_SFLOAT: bpp = 2; break;
    default: return;
    }
    if (!(b->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || b->samples > 1) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t size = (uint64_t)b->width * b->height * bpp;
    VkSpan out = vk_readback(size);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_ready(size);
    char rp[300];
    snprintf(rp, sizeof rp, "%s.raw", path);
    FILE *f = fopen(rp, "wb");
    if (f) { fwrite(out.ptr, 1, size, f); fclose(f); }
    LOG("[vk] raw %s: %ux%u vkformat %d\n", rp, b->width, b->height, (int)b->format);
}

void renderer_save_texture_tex(TexBackend *b, const char *path) {
    extern uint32_t vk_dump_depth_layer;
    if (!b || !b->image || ((b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) && vk_dump_depth_layer == ~0u)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    const VkFormat rgba8 = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipeline p = present_pipeline_fs(VK_FORMAT_R8G8B8A8_UNORM, strstr(path, "pass_") ? "present_a.frag" : "present.frag");
    if (p && vk_begin_rendering(cb, &ri, &rgba8, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT)) {
        VkDescriptorSet ds = vk_alloc_set(present_set_layout);
        VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
        vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
        VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
        VkRect2D sc = {{0, 0}, {w, h}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        float pv[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pv);
        ss_forget();  // (static-VI pipeline and another layout: draws re-bind state)
        vkCmdDraw(cb, 3, 1, 0, 0);
        vk_end_rendering(cb);
    }
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_ready((uint64_t)w * h * 4);
    vk_save_png(path, out.ptr, w, h);
    vk_rp_forget_view(tv);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
// LARECOMP_VK_SPLIT_US=<us> (Android, async; 3000 outside Qualcomm's driver): a pass translating that long without a submission is
// ended and submitted after a draw, so the GPU starts on it while the rest is translated (the next draw reopens it,
// loading its targets). BOTW's G-buffer is one pass of ~3250 draws, ~10 ms of translation the GPU waited for.
// LARECOMP_AB=<frames>:<switch> (a measurement): the switch alternates every <frames> presented frames - on (1) in
// the odd stretches - so both sides run in the same heat (back-to-back runs on a warm phone differed by more than the
// change); LARECOMP_LOG_PACE tags each frame "ab 0/1". Switches: split (no long-pass split), ubo (constant buffers
// read in place), sgsr (Snapdragon GSR 1 for the scene instead of the setting's upscaler), nobarrier (no barrier at
// the start of a pass: unsafe, what they cost), copy (feedback copies instead of in-place reads), chunk (submissions
// every 0.5 ms of translation instead of LARECOMP_VK_CHUNK_US). -1: not under test.
int vk_ab(const char *what) {
    int n = ab_n;
    static char w[32];
    if (n < 0) {
        const char *e = getenv("LARECOMP_AB"), *c = e ? strchr(e, ':') : NULL;
        n = e ? atoi(e) : 0;
        snprintf(w, sizeof w, "%s", c ? c + 1 : "");
        ab_n = n > 0 ? n : 0;
    }
    if (n <= 0 || (what && strcmp(what, w))) return -1;
    return (int)((renderer_present_count() / (uint64_t)n) & 1);
}

static void split_long_pass(void) {
#if defined(__ANDROID__) || defined(__OHOS__)
    static long split = -1;
    if (split < 0) {  // (3 ms by default; not on Qualcomm's driver, as LARECOMP_VK_CHUNK_US)
        extern bool vk_driver_is_qualcomm(void);
        const char *e = getenv("LARECOMP_VK_SPLIT_US");
        split = e ? atol(e) : (vk_driver_is_qualcomm() || vk_driver_is_maleoon()) ? 0 : 3000;
    }
    extern bool vk_async_on(void);
    static unsigned n;  // (the clock every 32 draws: a clock read per draw showed up in the profile)
    if (split <= 0 || !in_pass || (++n & 31) || AB("split") == 1 || !vk_async_on() || !last_submit_ns)
        return;

    const uint64_t elapsed = SDL_GetTicksNS() - last_submit_ns;
    const uint64_t split_ns = (uint64_t)split * 1000;
    if (elapsed <= split_ns || no_chunks_now()) return;
    // A time-driven submit stores and reloads a tiler's attachments. Give a depth+MRT pass one more interval
    // to reach its own boundary, retaining the normal deadline for same-attachment feedback.
    if (mali_tile_split && mali_mrt_pass && !mali_pass_feedback && elapsed < 2 * split_ns) {
        atomic_fetch_add_explicit(&mali_tiles.deferrals, 1, memory_order_relaxed);
        return;
    }
    if (mali_tile_stats) {
        atomic_fetch_add_explicit(&mali_tiles.timed_splits, 1, memory_order_relaxed);
        if (mali_mrt_pass) atomic_fetch_add_explicit(&mali_tiles.mrt_splits, 1, memory_order_relaxed);
    }
    submit_profiled_split(GP_LONG_PASS);
    if (zihao_step1_on()) zihao_step1_stat_split();  // (a time-driven split: the recorded pass ends here and reopens)
#endif
}

static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        g_cur_rec = r;
        if (nlclear && r->op != CMD_CLEAR_COLOR && r->op != CMD_CLEAR_DEPTH_STENCIL) nlclear = 0;  // (begin_pass's, used up)
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if ((dchain || dchain_after) && r->op != CMD_DISPATCH && !dchain_keeps(r->op)) {  // (the dispatches' run ends)
            dchain = false;
            if (dchain_after) vk_full_barrier(vk_cmd());
            dchain_after = false;
        }
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: st.program = (NvnProgram *)(uintptr_t)r->x[0]; break;
        case CMD_BIND_BLEND: { uint8_t *b = x; pipeline_dirty |= memcmp(st.blend[b[0] & 7], b, 8) != 0; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: pipeline_dirty |= memcmp(&st.channel_mask, x, 4) != 0; memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: pipeline_dirty |= memcmp(st.color_state, x, 4) != 0; memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: pipeline_dirty |= st.ms[0xC] != ((uint8_t *)x)[0xC]; memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: pipeline_dirty |= st.poly[2] != ((uint8_t *)x)[2]; memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB: {
            int n = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            bool chg = n != st.nattrib || memcmp(st.attrib, x, n * 4) != 0;
            if (chg) vi_gen++;
            if (!g_vk.dyn_vi) pipeline_dirty |= chg;
            st.nattrib = n;
            memcpy(st.attrib, x, n * 4);
            break;
        }
        case CMD_BIND_VERTEX_STREAM: {
            int n = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            bool chg = n != st.nstream || memcmp(st.stream, x, n * 8) != 0;
            if (chg) vi_gen++;
            if (!g_vk.dyn_vi) pipeline_dirty |= chg;
            st.nstream = n;
            memcpy(st.stream, x, n * 8);
            break;
        }
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_TEXTURES_DEFERRED:  // (stage, first, count, handles): the handles as they are now
            if (r->x[3] >= GUEST_LO && r->x[3] + r->x[2] * 8 <= GUEST_HI)
                for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                    memcpy(&st.tex[r->x[0]][r->x[1] + i], (const uint8_t *)(uintptr_t)r->x[3] + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) {
                if (in_pass && !st.rt_dirty) prof_dirty[3]++;
                st.rt_dirty = true;
                snapshots_flush_fb_dirty("rt-change");
            }
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_LINE_WIDTH:  // (not applied: lines are drawn 1 px wide. LARECOMP_LOG_LINES=1: the game's widths, #609)
        case CMD_SET_POINT_SIZE: {
            static int lg = -1;
            if (lg < 0) lg = getenv("LARECOMP_LOG_LINES") != NULL;
            if (lg) LOG("[lines] %s %.3f\n", r->op == CMD_SET_LINE_WIDTH ? "line width" : "point size", r->f[0]);
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_DEPTH_CLAMP: pipeline_dirty |= st.depth_clamp != (r->x[0] != 0); st.depth_clamp = r->x[0] != 0; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            static long clears_from = -1;  // (LARECOMP_LOG_CLEARS=<from frame>)
            if (clears_from < 0) clears_from = getenv("LARECOMP_LOG_CLEARS") ? atol(getenv("LARECOMP_LOG_CLEARS")) : 0x7fffffffL;
            if ((long)renderer_present_count() >= clears_from && index < st.rt.ncolor && st.rt.color[index]) {
                const float *c = x;
                LOG("[cclear] frame %llu idx %d %ux%u f%#x @%llx mask %#x color %.3f %.3f %.3f %.3f\n",
                    (unsigned long long)renderer_present_count(), index, st.rt.color[index]->width, st.rt.color[index]->height,
                    st.rt.color[index]->format, (unsigned long long)st.rt.color[index]->addr, (uint32_t)r->x[2], c[0], c[1], c[2], c[3]);
            }
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            if (zihao_step1_on() && index >= 0 && index < st.rt.ncolor && st.rt.color[index] && (r->x[2] & 0xF))
                zihao_step1_pass_write(1u << index);  // (Zihao Step 1: the clear wrote colour slot index)
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
                if (zihao_step1_on()) {  // (Zihao Step 1: the clear wrote depth / stencil of the current pass)
                    uint32_t zm = 0;
                    if (r->x[0] != 0 && pass_depth != VK_FORMAT_UNDEFINED) zm |= ZIHAO_DEPTH_BIT;
                    if (has_stencil && r->x[2] != 0 && (r->x[2] & 0xFF) && pass_stencil != VK_FORMAT_UNDEFINED) zm |= ZIHAO_DEPTH_BIT;
                    if (zm) zihao_step1_pass_write(zm);
                }
            }
            break;
        case CMD_DISPATCH: nvn_probe_cnt("dispatch"); nvn_probe_ev("nvn.dispatch", r->x[0], r->x[1], r->x[2], 0); dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: frame_draws++; draw(r, false); split_long_pass(); break;
        case CMD_DRAW_ELEMENTS: frame_draws++; draw(r, true); split_long_pass(); break;
        case CMD_UPDATE_UNIFORM_BUFFER: {
            uint64_t dst = r->x[0] + r->x[2], sz = r->x[3];
            if (ct_on()) LOG("[ct] ubo-update %llx + %llx size %llx%s\n", (unsigned long long)r->x[0], (unsigned long long)r->x[2],
                             (unsigned long long)sz, sz && memcmp((const void *)(uintptr_t)dst, x, sz) ? "" : " (same)");
            if (sz && memcmp((const void *)(uintptr_t)dst, x, sz)) {
                memcpy((void *)(uintptr_t)dst, x, sz);
                if (cpu_probe_on()) { cp.inline_updates++; cp.inline_update_bytes += sz; }
                guest_copy_invalidate(dst, dst + sz);
#if defined(__ANDROID__) || defined(__OHOS__)
                if (cbwin_wanted())
                    cbwin_invalidate_outside(&g_cbwin_cache,
                                             cbwin_seq_key(atomic_load_explicit(&cbwin_retire_gen, memory_order_acquire)),
                                             dst, dst + sz);
#endif
            }
            break;
        }
        case CMD_BARRIER: snapshots_flush_fb_dirty("barrier"); break;
        case CMD_FENCE_SYNC: {
            nvn_probe_cnt("fencesync_cmd");
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            // The game's own dynamic resolution (its 3D scene 1600x900 down to 1280x720 in 5% steps) goes by the GPU
            // time these show, and nothing else (its 20 fps step uses its CPU stopwatch: SavageWindRecomp's notes).
            // Its size changes reallocate the scaled targets every few frames (the dark leaves came at those steps):
            // the game is shown no GPU time - every counter of a presented frame the same - and stays at 1600x900;
            // Video > Internal resolution > Dynamic is ours (output_scale.c). The GPU timestamps of our submissions
            // stay (ADPF, the pacer). LARECOMP_GAME_DYNRES=1: the game's own, as before (POCO F7 Ultra, the Great
            // Plateau, 100 s: 105 of 991 frames at 1280x720 and 8 changes with it, none without, the same fps).
            static int game_dynres = -1;
            if (game_dynres < 0) game_dynres = getenv("LARECOMP_GAME_DYNRES") && atoi(getenv("LARECOMP_GAME_DYNRES")) != 0;
            bool frozen = mode == 1 || !game_dynres;
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (frozen && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            if ((uint64_t)(uintptr_t)out < GUEST_LO || (uint64_t)(uintptr_t)out >= GUEST_HI) {  // (not guest memory)
                static int bad;
                if (bad++ < 5) LOG("[nvn] ReportCounter record %p: destination %p is not guest memory, skipped\n", (void *)r, (void *)out);
                break;
            }
            // Type 1 is SAMPLES_PASSED, the game's occlusion test: a count of 0 told it everything it tested was
            // hidden, and what it thinks hidden it stops animating (birds, smoke and mist far off, frozen in the sky
            // until Link moved). It grows by a lot at every report, so any two give a difference: always visible.
            // (LARECOMP_SAMPLES_PASSED=0: zero, as before)
            static int samples = -1;
            static uint64_t samples_n;
            if (samples < 0) samples = !getenv("LARECOMP_SAMPLES_PASSED") || atoi(getenv("LARECOMP_SAMPLES_PASSED")) != 0;
            uint64_t pr0 = out[0], pr1 = out[1];  // (probe: what the game left in the slot since our last write)
            out[0] = type == 1 && samples ? (samples_n += 1u << 20) : 0;
            out[1] = frozen ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            if (!frozen && (mode == 0 || mode == 2)) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            nvn_probe_cnt("rc");
            nvn_probe_rc("nvn", type, (uint64_t)(uintptr_t)out, pr0, pr1, out[0], out[1]);
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                // (LARECOMP_TEST_SLOW_AT=<frame>:<count>: only those presented frames, 40 ms unless the delay is set:
                // the game's dynamic resolution drops at a known frame)
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull, slow_at, slow_n;
                if (delay < 0) {
                    delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                    const char *e = getenv("LARECOMP_TEST_SLOW_AT");
                    if (e && sscanf(e, "%llu:%llu", (unsigned long long *)&slow_at, (unsigned long long *)&slow_n) == 2 && delay <= 0) delay = 40;
                }
                bool in_window = !slow_n || (renderer_present_count() >= slow_at && renderer_present_count() < slow_at + slow_n);
                if (delay > 0 && in_window && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0 && !frozen) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
#if defined(__ANDROID__) || defined(__OHOS__)
                    if (vk_timing_trace_on()) { q->frame[q->n] = vk_frame_counter(); q->host_ns[q->n] = plat_now_ns(); }
#endif
                    q->out[q->n++] = out;
                }
#if defined(__ANDROID__) || defined(__OHOS__)
                else vk_timing_trace_query_failure(-1, 1, q->seq);
#endif
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x, r->x[5], r->x[6]); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3], r->x[5], r->x[6]); break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            wait_why = "buffer -> buffer copy";
            {   // LARECOMP_LOG_BUFCOPY=1: the first 30 (where in the frame, how large: each waits for the GPU here)
                static int log = -1, n;
                if (log < 0) log = getenv("LARECOMP_LOG_BUFCOPY") != NULL;
                if (log && n++ < 30) {
                    // (whether the GPU writes the source: its bytes before and after the wait)
                    uint64_t h0 = hmix(1469598103934665603ull, (const void *)(uintptr_t)r->x[0], r->x[2] < 4096 ? r->x[2] : 4096);
                    renderer_flush();
                    uint64_t h1 = hmix(1469598103934665603ull, (const void *)(uintptr_t)r->x[0], r->x[2] < 4096 ? r->x[2] : 4096);
                    LOG("[vk] frame %llu: buffer copy %llx -> %llx, %llu bytes; the source %s by the wait\n",
                        (unsigned long long)renderer_present_count(), (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                        (unsigned long long)r->x[2], h0 == h1 ? "unchanged" : "CHANGED");
                }
            }
            renderer_flush();
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            guest_copy_flush();
            break;
        default: break;
        }
        p += r->size;
    }
}

#if defined(__ANDROID__) || defined(__OHOS__)
// LARECOMP_VK_ASYNC=1: queued for the render thread (vulkan/async.c), which runs vk_execute_now
bool vk_async_on(void);
void vk_async_execute(uint64_t handle);
void vk_execute_now(uint64_t handle);
void backend_execute(uint64_t handle) {
    if (vk_async_on()) vk_async_execute(handle);
    else vk_execute_now(handle);
}
void vk_execute_now(uint64_t handle) {
#else
void backend_execute(uint64_t handle) {
#endif
#if defined(__ANDROID__) || defined(__OHOS__)
    if (prewarm_enabled()) prewarm_tick();
    compute_warm_tick();
    submit_thread_drain();
#endif
    PROF_T0();
    uint64_t pt_w0 = 0, pt_c0 = 0;
    if (perf_trace_on()) { pt_w0 = perf_trace_now_ns(); pt_c0 = perf_trace_thread_cpu_ns(); }
#if defined(__ANDROID__) || defined(__OHOS__)
    game_pending = true;  // (renderer_fence_seq)
#endif
    static int log_lists = -1;  // LARECOMP_LOG_LISTS=1: the command lists of one frame in 120 (draws, passes, time)
    if (log_lists < 0) log_lists = getenv("LARECOMP_LOG_LISTS") != NULL;
    uint64_t ll_d = stat_draws, ll_p = stat_passes, ll_t = log_lists ? plat_now_ns() : 0;
    exec_list(handle, 0);
    if (log_lists && renderer_present_count() % 120 == 0)
        LOG("[lists] frame %llu: list %llx %llu draws %llu passes %.2f ms\n", (unsigned long long)renderer_present_count(),
            (unsigned long long)handle, (unsigned long long)(stat_draws - ll_d), (unsigned long long)(stat_passes - ll_p),
            (plat_now_ns() - ll_t) / 1e6);
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
#if defined(__ANDROID__) || defined(__OHOS__)
    game_pending = false;
    if (prewarm_enabled()) prewarm_tick();
    compute_warm_tick();
#endif
    if (pt_w0) perf_trace_note_cpu(PERF_CPU_TRANSLATE, perf_trace_now_ns() - pt_w0, perf_trace_thread_cpu_ns() - pt_c0);
}

// What the Vulkan side holds, for the memory mappings log (platform/android.c): on a Mali the process's large mallocs
// and the driver's own maps grew all session long (#249 #264)
int vk_live_counts(char *out, int cap) {
    extern int vk_texture_count(void);
    extern uint64_t vk_texture_bytes(uint64_t *targets);
    uint64_t ring = 0, rt = 0, tex = vk_texture_bytes(&rt);
    for (int i = 0; i < nchunks; i++) ring += chunks[i].size;
    return snprintf(out, (size_t)cap, "programs %d, pipelines %d + compute %d, textures %d (%llu MB, render targets %llu MB), "
                    "ring %llu MB in %d, buffer cache %llu MB, known keys %zu programs / %zu pipelines; malloc grown by shader modules %lld MB, pipelines %lld MB + compute %lld MB, images %lld MB", atomic_load(&live_programs), atomic_load(&live_gpipes),
                    atomic_load(&live_cpipes), vk_texture_count(), (unsigned long long)(tex >> 20), (unsigned long long)(rt >> 20),
                    (unsigned long long)(ring >> 20), nchunks, (unsigned long long)(vc_bytes >> 20),
                    atomic_load(&program_keys), atomic_load(&pipeline_keys), atomic_load(&g_mgrow[MG_MODULE]) >> 20,
                    atomic_load(&g_mgrow[MG_GPIPE]) >> 20, atomic_load(&g_mgrow[MG_CPIPE]) >> 20,
                    atomic_load(&g_mgrow[MG_IMAGE]) >> 20);
}

// MLN lowering: guest address -> (VkBuffer, byte offset) for vertex / index / uniform / storage spans.  Vulkan-level
// accessor only; MLN does not see NVN command records or object state.
bool vk_guest_span(uint64_t addr, uint64_t size, VkBuffer *buf, uint64_t *off) {
    VkDeviceSize o = 0;
    if (!buf) return false;
    if (!guest_direct(addr, size, buf, &o)) return false;
    if (off) *off = (uint64_t)o;
    return true;
}

// MLN lowering: NVN/MLN vertex format id -> VkFormat (supported variant).  Vulkan-level mapping only.
VkFormat vk_mln_vertex_format(uint32_t fmt) { return vertex_format_supported(vertex_format(fmt)); }
