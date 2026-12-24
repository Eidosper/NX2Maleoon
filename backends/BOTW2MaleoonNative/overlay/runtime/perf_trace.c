// Lightweight CPU / GPU / present timeline summary. Enabled by LARECOMP_PERF_TRACE=1 (1 Hz [perf] line);
// LARECOMP_PERF_TRACE=2 also logs one [perf-frame] line per game frame. All counters are cheap accumulators; the
// only per-frame extras are a few clock_gettime calls and atomics. GPU timestamps are fed from exec.c's existing
// submission timing (cq_resolve), not a second query pool.
#include "perf_trace.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rt.h"

#define PT_FRAME_RING 128

typedef struct {
    uint64_t fid;
    uint64_t first_ns, last_ns;
    uint64_t active_ns, gap_ns;
    uint64_t submits;
    int64_t last_end;
    int used;
} PtFrame;

static struct {
    int inited;
    int level;
    uint64_t last_log_ns;
    uint64_t last_frame;
    // game handoff cadence (render thread, vk_present_now)
    uint64_t last_asked_ns;
    double game_period_ema_ns;
    double last_game_dt_ns;
    // game thread pacing snapshot (atomics, written by vk_pace_frame)
    _Atomic uint64_t game_period_ns;
    _Atomic uint64_t game_busy_ns;
    _Atomic uint64_t game_blocked_ns;
    // interval counters
    _Atomic uint64_t n_handoff;
    _Atomic uint64_t n_present_game;
    _Atomic uint64_t n_present_gen;
    _Atomic uint64_t n_translate;
    _Atomic uint64_t translate_wall_ns;
    _Atomic uint64_t translate_cpu_ns;
    _Atomic uint64_t n_present_half;
    _Atomic uint64_t present_wall_ns;
    _Atomic uint64_t present_cpu_ns;
    _Atomic uint64_t n_fg;
    _Atomic uint64_t fg_gen;
    _Atomic uint64_t fg_skip;
    _Atomic uint64_t fg_cpu_ns;
    _Atomic uint64_t gpu_subs;
    _Atomic uint64_t gpu_present_subs;
    _Atomic uint64_t gpu_active_ns;
    // last frame summaries for per-frame logging
    uint64_t last_translate_wall_ns, last_translate_cpu_ns;
    uint64_t last_present_wall_ns, last_present_cpu_ns;
    // presentation timestamps
    uint64_t last_actual_present_ns;
    double present_interval_ema_ns;
    // process CPU accounting
    uint64_t last_proc_cpu_ticks;
    uint64_t last_proc_sample_ns;
    unsigned long clk_tck;
    // gpu frame buckets (guarded by lock: cq_resolve may run on another thread)
    pthread_mutex_t lock;
    PtFrame frames[PT_FRAME_RING];
    double gpu_duty;        // last 1 s: avg active / EMA frame period
    double gpu_active_ms;   // last 1 s
    double gpu_span_ms;
    double gpu_gap_ms;
    double gpu_idle_ms;
    uint64_t gpu_frames_sampled;
    char fg_gate[96];
} PT;

static uint64_t pt_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t perf_trace_now_ns(void) { return pt_now(); }

uint64_t perf_trace_thread_cpu_ns(void) {
#if defined(__OHOS__) || defined(__ANDROID__) || defined(__linux__)
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
    return 0;
}

void perf_trace_init(void) {
    if (PT.inited) return;
    PT.inited = 1;
    const char *e = getenv("LARECOMP_PERF_TRACE");
    PT.level = e ? atoi(e) : 0;
    pthread_mutex_init(&PT.lock, NULL);
    PT.clk_tck = (unsigned long)sysconf(_SC_CLK_TCK);
    if (!PT.clk_tck) PT.clk_tck = 100;
    PT.last_log_ns = pt_now();
    PT.last_proc_sample_ns = PT.last_log_ns;
    PT.last_proc_cpu_ticks = 0;
    snprintf(PT.fg_gate, sizeof PT.fg_gate, "off");
}

int perf_trace_on(void) {
    if (!PT.inited) perf_trace_init();
    return PT.level > 0;
}

int perf_trace_level(void) {
    if (!PT.inited) perf_trace_init();
    return PT.level;
}

static void pt_u64_add(_Atomic uint64_t *p, uint64_t v) {
    atomic_fetch_add_explicit(p, v, memory_order_relaxed);
}

static uint64_t pt_u64_take(_Atomic uint64_t *p) {
    return atomic_exchange_explicit(p, 0, memory_order_relaxed);
}

void perf_trace_note_handoff(uint64_t asked_ns) {
    if (!perf_trace_on() || !asked_ns) return;
    PT.last_game_dt_ns = 0;
    if (PT.last_asked_ns && asked_ns > PT.last_asked_ns) {
        uint64_t dt = asked_ns - PT.last_asked_ns;
        if (dt > 1000000ull && dt < 500000000ull) {
            PT.last_game_dt_ns = (double)dt;
            PT.game_period_ema_ns = PT.game_period_ema_ns > 0
                ? PT.game_period_ema_ns * 0.9 + (double)dt * 0.1 : (double)dt;
        }
    }
    PT.last_asked_ns = asked_ns;
    pt_u64_add(&PT.n_handoff, 1);
}

void perf_trace_note_game_pace(uint64_t period_ns, uint64_t busy_ns, uint64_t blocked_ns) {
    if (!perf_trace_on()) return;
    atomic_store_explicit(&PT.game_period_ns, period_ns, memory_order_relaxed);
    atomic_store_explicit(&PT.game_busy_ns, busy_ns, memory_order_relaxed);
    atomic_store_explicit(&PT.game_blocked_ns, blocked_ns, memory_order_relaxed);
}

void perf_trace_note_cpu(int kind, uint64_t wall_ns, uint64_t cpu_ns) {
    if (!perf_trace_on()) return;
    switch (kind) {
    case PERF_CPU_TRANSLATE:
        pt_u64_add(&PT.n_translate, 1);
        pt_u64_add(&PT.translate_wall_ns, wall_ns);
        pt_u64_add(&PT.translate_cpu_ns, cpu_ns);
        PT.last_translate_wall_ns = wall_ns;
        PT.last_translate_cpu_ns = cpu_ns;
        break;
    case PERF_CPU_PRESENT:
        pt_u64_add(&PT.n_present_half, 1);
        pt_u64_add(&PT.present_wall_ns, wall_ns);
        pt_u64_add(&PT.present_cpu_ns, cpu_ns);
        PT.last_present_wall_ns = wall_ns;
        PT.last_present_cpu_ns = cpu_ns;
        break;
    case PERF_CPU_FG:
        pt_u64_add(&PT.fg_cpu_ns, cpu_ns);
        break;
    default:
        break;
    }
}

void perf_trace_gpu_submit(int64_t gpu_start_ns, int64_t gpu_end_ns, int presentation, uint64_t seq,
                           uint64_t host_submit_ns, uint64_t frame_id, int64_t offset_ns, int calibrated) {
    (void)seq;
    (void)host_submit_ns;
    (void)offset_ns;
    (void)calibrated;
    if (!perf_trace_on() || gpu_end_ns <= gpu_start_ns) return;
    uint64_t active = (uint64_t)(gpu_end_ns - gpu_start_ns);
    pt_u64_add(&PT.gpu_subs, 1);
    if (presentation) pt_u64_add(&PT.gpu_present_subs, 1);
    pt_u64_add(&PT.gpu_active_ns, active);
    pthread_mutex_lock(&PT.lock);
    PtFrame *f = &PT.frames[frame_id % PT_FRAME_RING];
    if (!f->used || f->fid != frame_id) {
        memset(f, 0, sizeof *f);
        f->used = 1;
        f->fid = frame_id;
        f->first_ns = (uint64_t)gpu_start_ns;
        f->last_ns = (uint64_t)gpu_end_ns;
        f->last_end = gpu_end_ns;
    } else {
        if ((uint64_t)gpu_start_ns < f->first_ns) f->first_ns = (uint64_t)gpu_start_ns;
        if ((uint64_t)gpu_end_ns > f->last_ns) f->last_ns = (uint64_t)gpu_end_ns;
        if (f->last_end > 0 && gpu_start_ns > f->last_end) f->gap_ns += (uint64_t)(gpu_start_ns - f->last_end);
        if (gpu_end_ns > f->last_end) f->last_end = gpu_end_ns;
    }
    f->active_ns += active;
    f->submits++;
    pthread_mutex_unlock(&PT.lock);
}

void perf_trace_note_present(int game, int generated) {
    if (!perf_trace_on()) return;
    if (game) pt_u64_add(&PT.n_present_game, 1);
    if (generated) pt_u64_add(&PT.n_present_gen, 1);
}

void perf_trace_note_present_time(uint64_t actual_present_ns) {
    if (!perf_trace_on() || !actual_present_ns) return;
    if (PT.last_actual_present_ns && actual_present_ns > PT.last_actual_present_ns) {
        uint64_t dt = actual_present_ns - PT.last_actual_present_ns;
        if (dt > 2000000ull && dt < 200000000ull)
            PT.present_interval_ema_ns = PT.present_interval_ema_ns > 0
                ? PT.present_interval_ema_ns * 0.9 + (double)dt * 0.1 : (double)dt;
    }
    PT.last_actual_present_ns = actual_present_ns;
}

void perf_trace_fg(int generated, int skipped, uint64_t cpu_ns) {
    if (!perf_trace_on()) return;
    pt_u64_add(&PT.n_fg, 1);
    if (generated) pt_u64_add(&PT.fg_gen, 1);
    if (skipped) pt_u64_add(&PT.fg_skip, 1);
    pt_u64_add(&PT.fg_cpu_ns, cpu_ns);
}

void perf_trace_set_fg_gate(const char *why) {
    if (!perf_trace_on() || !why) return;
    if (strcmp(PT.fg_gate, why) != 0) snprintf(PT.fg_gate, sizeof PT.fg_gate, "%s", why);
}

double perf_trace_gpu_duty(void) {
    if (!PT.inited) return -1;
    return PT.gpu_frames_sampled ? PT.gpu_duty : -1;
}

double perf_trace_game_period_ms(void) {
    if (!PT.inited || PT.game_period_ema_ns <= 0) return -1;
    return PT.game_period_ema_ns / 1e6;
}

// ---- process/system sampling (1 Hz) ----
static uint64_t pt_proc_cpu_ticks(void) {
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *p = strrchr(buf, ')');
    if (!p) return 0;
    p++;
    // fields after comm: state(3) ... utime(14), stime(15)
    unsigned long long ut = 0, st = 0;
    int field = 3;
    char *save = NULL;
    for (char *tok = strtok_r(p, " ", &save); tok; tok = strtok_r(NULL, " ", &save), field++) {
        if (field == 14) ut = strtoull(tok, NULL, 10);
        else if (field == 15) { st = strtoull(tok, NULL, 10); break; }
    }
    return (uint64_t)(ut + st);
}

static long pt_rss_kb(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    unsigned long long size = 0, resident = 0;
    int r = fscanf(f, "%llu %llu", &size, &resident);
    fclose(f);
    if (r != 2) return -1;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    return (long)((resident * (unsigned long long)ps) / 1024);
}

static void pt_meminfo_kb(long *avail, long *swap_free) {
    *avail = -1, *swap_free = -1;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof line, f)) {
        long v = 0;
        if (sscanf(line, "MemAvailable: %ld kB", &v) == 1) *avail = v;
        else if (sscanf(line, "SwapFree: %ld kB", &v) == 1) *swap_free = v;
    }
    fclose(f);
}

static double pt_avg_div(uint64_t sum, uint64_t n) {
    return n ? (double)sum / (double)n : -1;
}

void perf_trace_frame_log(uint64_t frame, uint64_t asked_ns) {
    if (perf_trace_level() < 2) return;
    LOG("[perf-frame] t=%.3f frame=%llu asked_dt=%.2f tr=%.2f/%.2f pr=%.2f/%.2f T=%.2f\n",
        pt_now() / 1e9, (unsigned long long)frame, PT.last_game_dt_ns / 1e6,
        PT.last_translate_wall_ns / 1e6, PT.last_translate_cpu_ns / 1e6,
        PT.last_present_wall_ns / 1e6, PT.last_present_cpu_ns / 1e6,
        PT.game_period_ema_ns / 1e6);
    (void)asked_ns;
}

void perf_trace_tick(uint64_t frame) {
    if (!perf_trace_on()) return;
    uint64_t now = pt_now();
    if (now - PT.last_log_ns < 1000000000ull) return;
    double dt = (double)(now - PT.last_log_ns) / 1e9;
    if (dt <= 0) dt = 1;
    PT.last_log_ns = now;
    PT.last_frame = frame;

    uint64_t n_handoff = pt_u64_take(&PT.n_handoff);
    uint64_t n_pg = pt_u64_take(&PT.n_present_game);
    uint64_t n_pgen = pt_u64_take(&PT.n_present_gen);
    uint64_t n_tr = pt_u64_take(&PT.n_translate);
    uint64_t tr_wall = pt_u64_take(&PT.translate_wall_ns);
    uint64_t tr_cpu = pt_u64_take(&PT.translate_cpu_ns);
    uint64_t n_pr = pt_u64_take(&PT.n_present_half);
    uint64_t pr_wall = pt_u64_take(&PT.present_wall_ns);
    uint64_t pr_cpu = pt_u64_take(&PT.present_cpu_ns);
    uint64_t n_fg = pt_u64_take(&PT.n_fg);
    uint64_t fg_gen = pt_u64_take(&PT.fg_gen);
    uint64_t fg_skip = pt_u64_take(&PT.fg_skip);
    uint64_t fg_cpu = pt_u64_take(&PT.fg_cpu_ns);
    uint64_t gpu_subs = pt_u64_take(&PT.gpu_subs);
    uint64_t gpu_pres_subs = pt_u64_take(&PT.gpu_present_subs);
    uint64_t gpu_active = pt_u64_take(&PT.gpu_active_ns);

    // average over the last completed per-frame GPU buckets (query results lag a few frames)
    double span_sum = 0, active_sum = 0, gap_sum = 0;
    int nf = 0;
    pthread_mutex_lock(&PT.lock);
    for (int i = 0; i < PT_FRAME_RING; i++) {
        PtFrame *f = &PT.frames[i];
        if (!f->used || !f->submits) continue;
        if (frame >= 24 && (f->fid + 24 < frame || f->fid + 2 > frame)) continue;
        double span = f->last_ns > f->first_ns ? (double)(f->last_ns - f->first_ns) : 0;
        span_sum += span;
        active_sum += (double)f->active_ns;
        gap_sum += (double)f->gap_ns;
        nf++;
    }
    pthread_mutex_unlock(&PT.lock);
    double avg_span = nf ? span_sum / nf : -1;
    double avg_active = nf ? active_sum / nf : (gpu_subs ? (double)gpu_active / gpu_subs : -1);
    double avg_gap = nf ? gap_sum / nf : -1;
    double period_ns = PT.game_period_ema_ns > 0 ? PT.game_period_ema_ns : 0;
    double idle = (avg_span >= 0 && period_ns > 0 && period_ns > avg_span) ? period_ns - avg_span : -1;
    if (avg_active >= 0 && period_ns > 0) {
        PT.gpu_duty = avg_active / period_ns;
        PT.gpu_frames_sampled = 1;
    } else {
        PT.gpu_duty = -1;
        PT.gpu_frames_sampled = 0;
    }
    PT.gpu_active_ms = avg_active >= 0 ? avg_active / 1e6 : -1;
    PT.gpu_span_ms = avg_span >= 0 ? avg_span / 1e6 : -1;
    PT.gpu_gap_ms = avg_gap >= 0 ? avg_gap / 1e6 : -1;
    PT.gpu_idle_ms = idle >= 0 ? idle / 1e6 : -1;

    double game_fps = n_handoff / dt;
    double present_fps = (double)(n_pg + n_pgen) / dt;
    double period_ms = period_ns / 1e6;
    double game_busy_ms = (double)atomic_load_explicit(&PT.game_busy_ns, memory_order_relaxed) / 1e6;
    double game_blocked_ms = (double)atomic_load_explicit(&PT.game_blocked_ns, memory_order_relaxed) / 1e6;

    uint64_t ticks = pt_proc_cpu_ticks();
    double proc_cpu_pct = -1;
    if (ticks && PT.last_proc_cpu_ticks && now > PT.last_proc_sample_ns) {
        double cpu_s = (double)(ticks - PT.last_proc_cpu_ticks) / (double)PT.clk_tck;
        double wall_s = (double)(now - PT.last_proc_sample_ns) / 1e9;
        if (wall_s > 0.1) proc_cpu_pct = 100.0 * cpu_s / wall_s;
    }
    PT.last_proc_cpu_ticks = ticks;
    PT.last_proc_sample_ns = now;
    long rss_kb = pt_rss_kb(), avail_kb = -1, swap_free_kb = -1;
    pt_meminfo_kb(&avail_kb, &swap_free_kb);

    double tr_w = n_tr ? (double)tr_wall / n_tr / 1e6 : -1;
    double tr_c = n_tr ? (double)tr_cpu / n_tr / 1e6 : -1;
    double pr_w = n_pr ? (double)pr_wall / n_pr / 1e6 : -1;
    double pr_c = n_pr ? (double)pr_cpu / n_pr / 1e6 : -1;
    double fg_c = n_fg ? (double)fg_cpu / n_fg / 1e6 : -1;

    LOG("[perf] t=%.1f frame=%llu game_fps=%.1f present_fps=%.1f T=%.2fms | "
        "cpu[game=%.2f blocked=%.2f render_wall=%.2f render_cpu=%.2f present_wall=%.2f present_cpu=%.2f fg=%.2f] | "
        "gpu[active=%.2f span=%.2f gap=%.2f idle=%.2f duty=%.0f%% subs=%llu/%llu] | "
        "fg[gen=%llu skip=%llu gate=%s] | sys[proc_cpu=%.0f%% rss=%.0fMB avail=%.0fMB swap_free=%.0fMB] present_int=%.2fms\n",
        now / 1e9, (unsigned long long)frame, game_fps, present_fps, period_ms,
        game_busy_ms, game_blocked_ms, tr_w, tr_c, pr_w, pr_c, fg_c,
        PT.gpu_active_ms, PT.gpu_span_ms, PT.gpu_gap_ms, PT.gpu_idle_ms, PT.gpu_duty * 100.0,
        (unsigned long long)gpu_subs, (unsigned long long)gpu_pres_subs,
        (unsigned long long)fg_gen, (unsigned long long)fg_skip, PT.fg_gate,
        proc_cpu_pct, rss_kb >= 0 ? rss_kb / 1024.0 : -1, avail_kb >= 0 ? avail_kb / 1024.0 : -1,
        swap_free_kb >= 0 ? swap_free_kb / 1024.0 : -1,
        PT.present_interval_ema_ns > 0 ? PT.present_interval_ema_ns / 1e6 : -1.0);

    // PGO profile flush hook (Batch 11): an instrumented build dumps its profile once, ~85s into the run, so a
    // force-stopped app still leaves a usable .profraw. In normal builds the weak symbol is absent (no-op).
    static int pgo_dump = -1, pgo_done;
    static uint64_t pgo_t0;
    if (pgo_dump < 0) {
        const char *e = getenv("LARECOMP_PGO_DUMP");
        pgo_dump = e && *e && atoi(e) != 0;
    }
    if (!pgo_t0) pgo_t0 = now;
    if (pgo_dump && !pgo_done && now - pgo_t0 >= 85000000000ull) {
        pgo_done = 1;
        extern int __llvm_profile_write_file(void) __attribute__((weak));
        if (__llvm_profile_write_file) {
            int pry = __llvm_profile_write_file();
            LOG("[pgo] profile written rc=%d after %.1fs\n", pry, (now - pgo_t0) / 1e9);
        }
    }
}