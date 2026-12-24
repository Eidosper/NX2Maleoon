// BOTWRecomp OHOS: in-game load test sampler (see ohos_loadtest.h).
#define _GNU_SOURCE
#include "ohos_loadtest.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "rt.h"
#include "ohos_hdr.h"
#include "ohos_soc.h"

#define LT_MAX_SAMPLES 65536
#define LT_WARMUP_SEC 3
#define LT_PATH "cache/load-test.txt"
#define LT_TMP  "cache/load-test.txt.tmp"

extern const char *vk_gpu_desc(void);
extern int vk_fg_status(const char **why);
extern void ohos_output_scale_last(int *out_w, int *out_h, int *scene_w, int *scene_h);

static _Atomic int g_pending_seconds;
static bool g_running;
static int g_req_seconds;
static uint64_t g_t0_ns;
static uint64_t g_sample_start_ns;
static uint64_t g_last_ns;
static bool g_have_sample_start;
static int g_ndts;
static double g_dt_ms[LT_MAX_SAMPLES];
static bool g_had_bad_clock;
static char g_summary[512];

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static double percentile_sorted(const double *a, int n, double p) {
    if (n <= 0) return 0;
    int idx = (int)ceil(p * n) - 1;
    if (idx < 0) idx = 0;
    if (idx >= n) idx = n - 1;
    return a[idx];
}

static void loadtest_finalize(uint64_t now_ns) {
    g_running = false;
    double elapsed = g_have_sample_start && now_ns > g_sample_start_ns ? (double)(now_ns - g_sample_start_ns) / 1e9 : 0;
    int n = g_ndts;
    double *sorted = NULL;
    double avg = 0, p50 = 0, p95 = 0, p99 = 0, min_ms = 0, max_ms = 0, low1_fps = 0;
    if (n > 0) {
        sorted = (double *)malloc((size_t)n * sizeof(double));
        if (sorted) memcpy(sorted, g_dt_ms, (size_t)n * sizeof(double));
    }
    if (sorted) {
        qsort(sorted, (size_t)n, sizeof(double), cmp_double);
        double sum = 0;
        for (int i = 0; i < n; i++) sum += sorted[i];
        avg = sum / n;
        min_ms = sorted[0];
        max_ms = sorted[n - 1];
        p50 = percentile_sorted(sorted, n, 0.50);
        p95 = percentile_sorted(sorted, n, 0.95);
        p99 = percentile_sorted(sorted, n, 0.99);
        int worst_n = (int)ceil(n * 0.01);
        if (worst_n < 1) worst_n = 1;
        double worst_sum = 0;
        for (int i = 0; i < worst_n; i++) worst_sum += sorted[n - 1 - i];
        double worst_avg = worst_sum / worst_n;
        low1_fps = worst_avg > 0 ? 1000.0 / worst_avg : 0;
        free(sorted);
    }
    double fps_avg = avg > 0 ? 1000.0 / avg : 0;
    int out_w = 0, out_h = 0, scene_w = 0, scene_h = 0;
    ohos_output_scale_last(&out_w, &out_h, &scene_w, &scene_h);
    const char *gpu = vk_gpu_desc ? vk_gpu_desc() : "";
    const char *fg_why = "";
    int fg = vk_fg_status ? vk_fg_status(&fg_why) : 0;
    int hdr_mode = ohos_hdr_active_mode();
    snprintf(g_summary, sizeof g_summary,
             "frames=%d avg=%.2ffps avg_ms=%.2f p95=%.2f p99=%.2f low1=%.2ffps",
             n, fps_avg, avg, p95, p99, low1_fps);
    LOG("[loadtest] done: %s sampled=%.1fs scene=%dx%d out=%dx%d profile=%s\n",
        g_summary, elapsed, scene_w, scene_h, out_w, out_h, ohos_affinity_profile());

    mkdir("cache", 0755);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S", &tm);
    char soc[512];
    snprintf(soc, sizeof soc, "%s", ohos_soc_summary());
    // Keep one line per field; strip newlines just in case.
    for (char *p = soc; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    FILE *f = fopen(LT_TMP, "wb");
    if (f) {
        fprintf(f,
                "magic=BOTWLT1\n"
                "status=%s\n"
                "requested_seconds=%d\n"
                "sampled_seconds=%.2f\n"
                "frames=%d\n"
                "fps_avg=%.2f\n"
                "frametime_avg_ms=%.3f\n"
                "frametime_p50_ms=%.3f\n"
                "frametime_p95_ms=%.3f\n"
                "frametime_p99_ms=%.3f\n"
                "frametime_min_ms=%.3f\n"
                "frametime_max_ms=%.3f\n"
                "low1_fps=%.2f\n"
                "scene_width=%d\nscene_height=%d\nout_width=%d\nout_height=%d\n"
                "gpu=%s\nsoc=%s\naffinity_profile=%s\naffinity_effective=%d\n"
                "frame_gen_status=%d\nhdr_mode=%d\n"
                "timestamp=%s\n",
                (n >= 30 && elapsed >= 1.0) ? "done" : "insufficient_frames", g_req_seconds, elapsed, n,
                fps_avg, avg, p50, p95, p99, min_ms, max_ms, low1_fps, scene_w, scene_h, out_w, out_h,
                gpu ? gpu : "", soc, ohos_affinity_profile(), ohos_affinity_effective() ? 1 : 0,
                fg, hdr_mode, stamp);
        fclose(f);
        remove(LT_PATH);
        if (rename(LT_TMP, LT_PATH) != 0) remove(LT_TMP);
    }
    g_ndts = 0;
    g_have_sample_start = false;
}

void ohos_loadtest_on_frame(uint64_t now_ns) {
    int pending = atomic_exchange(&g_pending_seconds, 0);
    if (!g_running) {
        if (pending > 0) {
            g_running = true;
            g_req_seconds = pending;
            g_t0_ns = now_ns;
            g_last_ns = now_ns;
            g_sample_start_ns = 0;
            g_have_sample_start = false;
            g_ndts = 0;
            g_had_bad_clock = false;
            LOG("[loadtest] armed: %d s sampling after %d s warmup\n", g_req_seconds, LT_WARMUP_SEC);
        } else {
            return;
        }
    } else if (pending > 0) {
        atomic_store(&g_pending_seconds, pending);  // keep a start request that arrived mid-run
        return;
    }
    if (now_ns < g_last_ns) {
        // system clock went backwards; restart the run conservatively
        g_t0_ns = now_ns;
        g_last_ns = now_ns;
        g_sample_start_ns = 0;
        g_have_sample_start = false;
        g_ndts = 0;
        g_had_bad_clock = true;
        return;
    }
    uint64_t dt_ns = now_ns - g_last_ns;
    g_last_ns = now_ns;
    uint64_t warm_ns = (uint64_t)LT_WARMUP_SEC * 1000000000ull;
    uint64_t total_ns = (uint64_t)(LT_WARMUP_SEC + g_req_seconds) * 1000000000ull;
    if (now_ns - g_t0_ns < warm_ns) return;
    if (!g_have_sample_start) {
        g_sample_start_ns = now_ns;
        g_have_sample_start = true;
        return;  // first post-warmup interval spans panel/close transition: skip it
    }
    double ms = (double)dt_ns / 1e6;
    if (ms >= 0.1 && ms <= 5000.0 && g_ndts < LT_MAX_SAMPLES) g_dt_ms[g_ndts++] = ms;
    if (now_ns - g_t0_ns >= total_ns) loadtest_finalize(now_ns);
}

int ohos_loadtest_start(int seconds) {
    if (seconds <= 0) {
        g_running = false;
        atomic_store(&g_pending_seconds, 0);
        g_ndts = 0;
        return 1;
    }
    if (seconds < 10) seconds = 10;
    if (seconds > 300) seconds = 300;
    atomic_store(&g_pending_seconds, seconds);
    LOG("[loadtest] start requested: %d s (takes effect on the next presented game frame)\n", seconds);
    return 1;
}

int ohos_loadtest_running(void) { return g_running ? 1 : 0; }
const char *ohos_loadtest_last_summary(void) { return g_summary; }