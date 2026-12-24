// Output resolution, shared by the Metal and Vulkan backends (each calls output_scale() once per presented frame).
// BOTW draws its 3D scene into targets of 1600x900 (docked; its own dynamic resolution goes down to 1280x720) and
// composes it into its final 1920x1080 image with the HUD. The final image's targets are allocated at (sx, sy) times
// their size - the window's resolution, so the HUD is sharp - and the scene's at (scene_sx, scene_sy) times theirs
// (vulkan/textures.c RS_OUT / RS_SCENE); the image is then drawn into (vx, vy, vw, vh) of the window. Video tab
// "Internal resolution" (g_settings.res_mode) sets the scene's, "Output resolution" (g_settings.out_lines) caps the
// final image's (else the window's):
//   Match display  the scene at the size it takes in the final image
//   1x .. 4x       N times the Switch's docked scene: 900 lines x N; capped to the GPU's 16384-pixel texture limit
//   .75x / .50x / .25x  of Match display
//   Dynamic        Match display, lowered in steps while the GPU can't hold the frame rate and raised again when it
//                  can (each change reallocates the render targets: a short hitch, so it changes rarely, with hysteresis)
// Aspect "扩大视野" (aspect=expand, parsed to ASPECT_UNLOCKED for the runtime's widescreen hooks): first lay out the
// non-expanded 16:9 picture in the window (fit = min(dw/1920, dh/1080)); the leftover strip is either left/right
// (window wider than 16:9) or top/bottom (window narrower, landscape). The view is then extended along that strip's
// axis only (horizontal FOV * shape, or vertical FOV / shape), keeping the 16:9 base's pixel density; resolution
// limits (render_max_height / output_height / 1/2 native) size that base picture, and the extension strip comes on
// top of it (10:7 fold: 1440p base = 2560x1440, expanded canvas 2560x~1795). Portrait and unhooked games stay 16:9.
// Test overrides: LARECOMP_SCALE=<f> (the scene's height = 900 x f), LARECOMP_WIDE_TEST=<f> (a window of that shape -
// its aspect over 16:9 - in the middle of the real one, as if the screen were that).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"
#include "output_scale.h"
#include "../framepace.h"
#include <stdatomic.h>

#define MAX_TEX 16384.0
#define SCENE_LINES 900.0  // (BOTW's docked 3D scene: 1600x900)

// Dynamic resolution: a factor on the Match display scale, 0.5 .. 1 in 0.05 steps.
static double g_dyn = 1.0;
static double g_dyn_gpu_sum, g_dyn_dt_sum, g_last_t;
static int g_dyn_n, g_dyn_gpu_n, g_dyn_good;
static double g_dyn_cool_until, g_dyn_probe_wait = 5.0, g_dyn_probe_at;
static double g_dyn_last_raise = -100;

// BOTWRecomp OHOS: the launcher settings page exposes exact target heights instead of upstream's fixed 900p
// multiples / display-relative shares. It writes them to botwrecomp_launcher.ini (same folder as the runtime's cwd);
// we read them once here so the upstream settings parser stays untouched:
//   render_max_height  = 720 | 900 | 1080 | 1440 | 2160 | -1 (1/2 native; 3D scene target)
//   resolution_dynamic = 0 | 1                    (1: scale between 50% and 100% of render_max_height)
//   output_height      = 0 | 540 | 720 | 900 | 1080 | 1440 | 2160 | -1 (0: fit screen at native resolution, no 2K cap;
//                        -1: 1/2 native; 2160: 4K, preview only)
//   quality_preview    = 0 | 1                    (1: unlock 4K and supersampling; 0: clamp both to safe values)
//   supersample        = 100 | 125 | 150 | 200    (3D scene supersampling percent on top of render_max_height; preview only)
// 4K and supersampling are part of the "画质预览" mode: without quality_preview they are clamped to 1440 lines / 100%.
// "1/2 native" is half the linear resolution of the game image shown on this display: for screens narrower than 16:9
// (unfolded 3:2 / 10:7 / 16:10 folds) the 16:9 image is width-limited, so it is half the width; for 16:9 and wider it is
// half the height. "扩大视野" keeps that 16:9 base picture as the resolution reference and adds the expansion strip on
// top (top/bottom bars -> taller canvas, left/right bars -> wider canvas). It adapts when the window/fold changes.
// The upstream settings keys stay as a fallback when the launcher ini has no render_max_height (older installs,
// tests and the Android/desktop builds).
static _Atomic int g_oh_reload_req;
static int g_oh_init, g_oh_valid, g_oh_max_h = 900, g_oh_dyn, g_oh_out_h, g_oh_preview, g_oh_ssaa = 100;

// Called from the ArkTS side (via hotapply.c) when the in-game settings page applies resolution/output changes
// without restarting the game. output_scale() runs on the render thread every frame, so only set a request flag here
// and let the render thread reread botwrecomp_launcher.ini at the start of the next frame.
void ohos_output_scale_reload(void) {
    atomic_store_explicit(&g_oh_reload_req, 1, memory_order_release);
}

static void oh_res_reset_dyn(void) {
    g_dyn = 1.0;
    g_dyn_gpu_sum = g_dyn_dt_sum = 0;
    g_dyn_n = g_dyn_gpu_n = g_dyn_good = 0;
    g_dyn_cool_until = g_dyn_probe_wait = 0;
    g_dyn_probe_wait = 5.0;
    g_dyn_probe_at = g_dyn_last_raise = 0;
    g_dyn_last_raise = -100;
    g_last_t = 0;
}

static void oh_res_load(void) {
    if (atomic_exchange_explicit(&g_oh_reload_req, 0, memory_order_acq_rel)) {
        g_oh_init = 0;
        g_oh_valid = 0;
        g_oh_max_h = 900;
        g_oh_dyn = 0;
        g_oh_out_h = 0;
        g_oh_preview = 0;
        g_oh_ssaa = 100;
        oh_res_reset_dyn();
        LOG("[res] hot reload: rereading botwrecomp_launcher.ini\n");
    }
    if (g_oh_init) return;
    g_oh_init = 1;
    FILE *f = fopen("botwrecomp_launcher.ini", "r");
    if (!f) return;
    char line[256];
    int max_h = 0, dyn = 0, out_h = 0, preview = 0, ssaa = 100;
    while (fgets(line, sizeof line, f)) {
        int v = 0;
        if (sscanf(line, "render_max_height = %d", &v) == 1) max_h = v;
        else if (sscanf(line, "resolution_dynamic = %d", &v) == 1) dyn = v != 0;
        else if (sscanf(line, "output_height = %d", &v) == 1) out_h = v;
        else if (sscanf(line, "quality_preview = %d", &v) == 1) preview = v != 0;
        else if (sscanf(line, "supersample = %d", &v) == 1) ssaa = v;
    }
    fclose(f);
    if (max_h != -1 && (max_h < 360 || max_h > 4320)) return;
    // "画质预览" gate: 4K render/output and supersampling only run while the preview mode is on. A stale or hand-edited
    // ini with preview off falls back to the highest normal profile (1440 lines, 100%).
    if (!preview) {
        if (max_h != -1 && max_h > 1440) max_h = 1440;
        if (out_h > 1440 && out_h != -1) out_h = 1440;
        ssaa = 100;
    } else if (ssaa != 125 && ssaa != 150 && ssaa != 200) {
        ssaa = 100;
    }
    if (out_h < -1 || (out_h > 0 && (out_h < 360 || out_h > 4320))) out_h = 0;
    g_oh_max_h = max_h;
    g_oh_dyn = dyn;
    g_oh_out_h = out_h;
    g_oh_preview = preview;
    g_oh_ssaa = ssaa;
    g_oh_valid = 1;
    char max_s[48], out_s[48];
    if (g_oh_max_h == -1) snprintf(max_s, sizeof max_s, "1/2 native");
    else if (g_oh_max_h == 2160) snprintf(max_s, sizeof max_s, "4K 2160p");
    else snprintf(max_s, sizeof max_s, "%dp", g_oh_max_h);
    if (g_oh_out_h == -1) snprintf(out_s, sizeof out_s, "1/2 native");
    else if (g_oh_out_h == 1440) snprintf(out_s, sizeof out_s, "2K 1440p");
    else if (g_oh_out_h == 2160) snprintf(out_s, sizeof out_s, "4K 2160p");
    else if (g_oh_out_h > 0) snprintf(out_s, sizeof out_s, "%dp capped", g_oh_out_h);
    else snprintf(out_s, sizeof out_s, "auto (follow scene max)");
    LOG("[res] launcher: scene max %s, %s, output %s, quality_preview %s, supersample %d%%\n", max_s,
        g_oh_dyn ? "dynamic 50-100%" : "fixed", out_s, g_oh_preview ? "on" : "off", g_oh_ssaa);
}

// OHOS display scaling: the swapchain is resized to physical pixels, so a 10:7 unfolded screen only shows the 16:9
// picture in a width-limited ~80% high box. Return the picture's target lines (not the window's full height) so the
// caller can size the swapchain to contain exactly that many content lines; the compositor then upscales it to the
// screen. Follows the same auto rule as output_scale(): the configured scene maximum.
int oh_output_swap_content_lines(int window_w, int window_h) {
    oh_res_load();
    if (!g_oh_valid || window_w <= 0 || window_h <= 0) return 0;
    double fit = fmin((double)window_w / 1920.0, (double)window_h / 1080.0);
    if (fit <= 0.0) return 0;
    if (g_oh_out_h == -1) {
        double half = 540.0 * fit;
        if (half < 360.0) half = 360.0;
        return (int)lround(half);
    }
    if (g_oh_out_h > 0) return g_oh_out_h;
    double scene_max = g_oh_max_h == -1 ? 540.0 * fit : g_oh_max_h > 0 ? (double)g_oh_max_h : 1080.0;
    double lines = scene_max;
    if (lines < 360.0) lines = 360.0;
    if (lines > 4320.0) lines = 4320.0;
    return (int)lround(lines);
}

static void dyn_update(double now, double gpu_ms) {
    double dt = g_last_t > 0 ? (now - g_last_t) * 1000.0 : 16.7;
    g_last_t = now;
    if (dt > 250) return;  // (loading, menus, a stall: not the GPU's steady state)
    double want = framepace_on() && framepace_target() > 0 ? 1000.0 / framepace_target() : 1000.0 / 30;  // (ms a frame)
#ifdef __ANDROID__
    // the frame rate it keeps: 60 with Frame rate at 60 fps, else 30 - Auto's 60 comes by itself where the GPU has room.
    // (Aiming at Auto's tries for 60 took the scale to its floor while the game stayed at 30: POCO F7 Ultra, 2026-10-25)
    want = fps_mode_now() == 2 || fps_mode_now() == 4 || fps_mode_now() == 5 ? want : fps_mode_now() == 3 ? 1000.0 / 20 : 1000.0 / 30;  // (45: its 22 ms; 120: 8.3)
#endif
    g_dyn_dt_sum += dt;
    g_dyn_n++;
    if (gpu_ms >= 0) { g_dyn_gpu_sum += gpu_ms; g_dyn_gpu_n++; }
    if (g_dyn_n < 30) return;  // decide every ~half second
    double avg_dt = g_dyn_dt_sum / g_dyn_n, avg_gpu = g_dyn_gpu_n ? g_dyn_gpu_sum / g_dyn_gpu_n : -1;
    g_dyn_dt_sum = g_dyn_gpu_sum = 0;
    g_dyn_n = g_dyn_gpu_n = 0;
    if (now < g_dyn_cool_until) return;
    double prev = g_dyn;
    // With the GPU's time: slow frames lower the scale only while the GPU is busy most of them - else the CPU holds
    // them, and a smaller image doesn't help (on the POCO 36 ms frames with 25 ms of GPU kept lowering it)
    bool slow = avg_gpu >= 0 ? avg_gpu > want * 0.87 || (avg_dt > want * 1.08 && avg_gpu > want * 0.7)
                             : avg_dt > want * 1.04;
    if (slow) {
        g_dyn = fmax(0.5, g_dyn - (avg_dt > want * 1.3 ? 0.1 : 0.05));
        g_dyn_good = 0;
        if (now - g_dyn_last_raise < 3.0) g_dyn_probe_wait = fmin(g_dyn_probe_wait * 2, 60.0);  // raised too eagerly
    } else if (g_dyn < 1.0) {
        g_dyn_good++;
        // with GPU timing: raise when there is clear headroom; without (Vulkan): probe upwards now and then
        // (with it too, a raise that had to be taken back soon waits longer before the next: g_dyn_probe_wait - the
        // POCO swung 0.55 <-> 0.70 every couple of seconds, each change reallocating the targets)
        bool room = avg_gpu >= 0 ? avg_gpu < want * 0.63 && g_dyn_good >= 4 && now >= g_dyn_probe_at
                                 : now >= g_dyn_probe_at && g_dyn_good >= 2 * (int)g_dyn_probe_wait;
        if (room) { g_dyn = fmin(1.0, g_dyn + 0.05); g_dyn_good = 0; g_dyn_last_raise = now; g_dyn_probe_at = now + g_dyn_probe_wait; }
    }
    g_dyn = round(g_dyn * 20) / 20;
    if (g_dyn != prev) {
        g_dyn_cool_until = now + 1.5;
        LOG("[dynres] %.2f -> %.2f (frame %.1f ms, gpu %.1f ms)\n", prev, g_dyn, avg_dt, avg_gpu);
    }
}

double output_scale_dynamic_factor(void) { return g_dyn; }

// OHOS performance overlay (ui/perf_overlay.mm): the sizes of the last presented frame, in pixels: the final
// composed image (output, 1920 x 1080 x sx/sy) and the 3D scene (1600 x 900 x scene_sx/scene_sy, which follows the
// dynamic resolution factor every time it steps). 0 until the first frame.
static _Atomic int g_last_ow, g_last_oh, g_last_sw, g_last_sh;
void ohos_output_scale_last(int *out_w, int *out_h, int *scene_w, int *scene_h) {
    if (out_w) *out_w = atomic_load_explicit(&g_last_ow, memory_order_relaxed);
    if (out_h) *out_h = atomic_load_explicit(&g_last_oh, memory_order_relaxed);
    if (scene_w) *scene_w = atomic_load_explicit(&g_last_sw, memory_order_relaxed);
    if (scene_h) *scene_h = atomic_load_explicit(&g_last_sh, memory_order_relaxed);
}

// Handheld mode (launcher console_mode=handheld -> LARECOMP_HANDHELD=1) reports 1280x720 to the game: its final
// image and layout are 1280x720, while docked uses 1920x1080 and a 1600x900 3D scene. The output/scene scales below
// are multipliers on those game-logical sizes; these helpers keep the 16:9 box, resolution caps and 1/2-native math
// in real screen lines in both modes.
static bool ohos_handheld(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("LARECOMP_HANDHELD");
        v = e && atoi(e) == 1;
    }
    return v != 0;
}

void output_scale(double dw, double dh, bool reshape_allowed, double now, double gpu_ms, OutScale *o) {
    if (!(dw > 0 && dh > 0 && isfinite(dw) && isfinite(dh))) {
        *o = (OutScale){.sx = 0.1, .sy = 0.1, .scene_sx = 0.1, .scene_sy = 0.1, .shape = 1.0};
        return;
    }
    double fit = fmin(dw / 1920.0, dh / 1080.0);   // the non-expanded 16:9 picture's fit scale (for a 1920x1080 box)
    // Game-logical sizes: docked final 1920x1080 / scene 1600x900, handheld final 1280x720 / scene 1280x720.
    bool handheld = ohos_handheld();
    double out_logical_w = handheld ? 1280.0 : 1920.0;
    double out_logical_h = handheld ? 720.0 : 1080.0;
    double scene_logical_w = handheld ? 1280.0 : 1600.0;
    double scene_logical_h = handheld ? 720.0 : 900.0;
    double out_fit = fmin(dw / out_logical_w, dh / out_logical_h);  // 1.5 * fit in handheld, same 16:9 box
    static bool env_init;
    static double forced, wide_test;
    static double exp_last_shape = -2.0, exp_last_dw, exp_last_dh;
    if (!env_init) {
        env_init = true;
        forced = getenv("LARECOMP_SCALE") ? atof(getenv("LARECOMP_SCALE")) : 0;
        if (!isfinite(forced) || forced <= 0) forced = 0;
        wide_test = getenv("LARECOMP_WIDE_TEST") ? atof(getenv("LARECOMP_WIDE_TEST")) : 0;
        if (!isfinite(wide_test) || wide_test <= 0 || wide_test > 16.0) wide_test = 0;
    }
    double ox = 0, oy = 0;  // (LARECOMP_WIDE_TEST: a window of that shape in the middle of the real one, as a screen)
    if (wide_test > 0) {
        double ww = fmin(dw, dh * 16.0 / 9.0 * wide_test), wh = ww / (16.0 / 9.0 * wide_test);
        ox = (dw - ww) / 2, oy = (dh - wh) / 2, dw = ww, dh = wh;
        fit = fmin(dw / 1920.0, dh / 1080.0);
        out_fit = fmin(dw / out_logical_w, dh / out_logical_h);
    }
    double shape = (dw / dh) / (16.0 / 9.0);
    // Unlocked ("扩大视野"): the bars the non-expanded 16:9 box would have tell the expansion axis:
    //   shape > 1 (wider window): bars left/right -> widen the horizontal FOV, base height unchanged;
    //   shape < 1 (narrower landscape window): bars top/bottom -> extend the vertical FOV, base width unchanged.
    // Portrait (dw < dh) and unhooked versions (reshape_allowed false) keep the centered 16:9 image with bars.
    bool reshape = reshape_allowed && (shape > 1.005 || (shape < 0.995 && dw >= dh));
    bool expand_h = reshape && shape > 1.005;
    bool expand_v = reshape && shape < 0.995;
    if (!reshape) shape = 1.0;
    // "1/2 native" is half the base 16:9 picture's lines in this window (before expansion): narrower than 16:9 is
    // width-limited (half the width = 540 * fit lines), 16:9 and wider height-limited (also 540 * fit). The expanded
    // canvas then adds the top/bottom or left/right extension strip on top of that base.
    double half_base_lines = 540.0 * fit;
    if (half_base_lines < 360.0) half_base_lines = 360.0;
    if (half_base_lines > 4320.0) half_base_lines = 4320.0;
    double half_canvas_lines = expand_v ? half_base_lines / shape : half_base_lines;
    static double half_logged;
    if ((g_oh_valid && (g_oh_max_h == -1 || g_oh_out_h == -1)) && fabs(half_base_lines - half_logged) >= 0.5) {
        half_logged = half_base_lines;
        LOG("[res] 1/2 native: window %.0fx%.0f, base 16:9 %.0f lines (%s), half-base %.0f lines -> expanded canvas %.0f lines\n",
            dw, dh, 1080.0 * fit, expand_h ? "bars left/right" : expand_v ? "bars top/bottom" : "no bars",
            half_base_lines, half_canvas_lines);
    }
    // the final image: base 16:9 picture at the window's fit (then capped to Output resolution's 16:9 lines), then
    // expanded. `base_scale` multiplies the game's logical output size (1920x1080 docked, 1280x720 handheld).
    double base_scale = fmax(out_fit, 0.1);
    double base_height = out_logical_h * base_scale;  // real 16:9 picture lines (= 1080 * fit in both modes)
    bool out_auto = false;
    {   // Video tab "Output resolution" (g_settings.out_lines): the 16:9 base picture at most that many lines; the
        // expanded strip is extra. Scaled up to the window when presented. (LARECOMP_OUT_LINES=<n> for tests: the same,
        // over the setting)
        static double env_lines = -1;
        if (env_lines < 0) env_lines = getenv("LARECOMP_OUT_LINES") ? atof(getenv("LARECOMP_OUT_LINES")) : 0;
        oh_res_load();
        double out_lines = 0;
        if (env_lines > 0) {
            out_lines = env_lines;
        } else if (g_oh_valid) {
            // Launcher output height (-1 = 1/2 native; >0 = that many base 16:9 lines). Auto (0) follows the
            // configured scene maximum (the "渲染最高分辨率" row) as the final compose height: 720p scene ->
            // 720p compose, 900p -> 900p, 1080p -> 1080p, 2K -> 2K, 4K preview -> 4K, 1/2 native -> its half-native
            // lines. Dynamic resolution only lowers the 3D scene below that maximum; HUD/menu compose stays stable
            // at the maximum instead of resizing every step. This avoids rendering a 3K native final image (and its
            // FXAA/SGSR1/color passes) for a 450p-900p scene, while not upscaling the final image beyond the scene's
            // own maximum either. The present pass still fits/scales it to the window.
            out_auto = g_oh_out_h == 0;
            double scene_max = g_oh_max_h == -1 ? half_base_lines : g_oh_max_h > 0 ? (double)g_oh_max_h : 1080.0;
            double auto_lines = scene_max > 0 ? scene_max : 1080.0;
            if (auto_lines < 360.0) auto_lines = 360.0;
            if (auto_lines > 4320.0) auto_lines = 4320.0;
            out_lines = g_oh_out_h == -1 ? half_base_lines : g_oh_out_h > 0 ? (double)g_oh_out_h
                      : g_oh_out_h == 0 ? auto_lines : 0.0;
        } else {
            out_auto = g_settings.out_lines == OUT_AUTO;  // (Auto: 1080 lines at most)
            // Auto with RAM saving on (vulkan/exec.c vk_low_ram - the weak devices): 720. On a Galaxy Tab A9+ (Adreno
            // 619, 1920x1200) the scene's upscale and the final image's passes at 1080 lines took ~23 of the frame's
            // ~74 ms of GPU; 720 lines: 13.2 -> 14.7 fps in the world (2026-11-14)
            extern bool vk_low_ram(void);
            out_lines = out_auto ? (vk_low_ram() ? 720.0 : 1080.0) : (double)g_settings.out_lines;
        }
        if (out_lines > 0 && base_height > out_lines) {
            base_scale *= out_lines / base_height;
        } else if (g_oh_valid && g_oh_preview && !out_auto && out_lines > base_height) {
            // 画质预览: an explicit 4K (or >window) output really renders the final image at that size and lets the
            // present pass scale it down to the window (supersampled final image/HUD); normal modes remain capped to
            // the window's fit so they never waste GPU on a larger-than-screen final image.
            base_scale = out_lines / out_logical_h;
        }
    }
    double sx = base_scale * (expand_h ? shape : 1.0);
    double sy = base_scale / (expand_v ? shape : 1.0);
    double cap = fmin(MAX_TEX / (out_logical_w * sx), MAX_TEX / (out_logical_h * sy));
    if (cap < 1.0) { sx *= cap; sy *= cap; }
    o->sx = sx; o->sy = sy; o->shape = shape;
    // The 3D scene, in real screen lines of the mode's logical scene (900 docked, 720 handheld): the 16:9 base
    // picture's size (Match display / N times the Switch's), then expanded along the bar axis.
    double hs_base;
    int mode = g_settings.res_mode;
    if (forced > 0) {
        // test override: the scene's expanded height is 900 x forced (so the base is smaller on a tall window)
        hs_base = forced * (scene_logical_h / 900.0) * (expand_v ? shape : 1.0);
    } else if (g_oh_valid) {
        // Exact target height from the launcher: fixed locks the 16:9 base; dynamic lowers it from the same maximum to
        // 50% (e.g. 2K base: 720p .. 1440p, plus the expansion strip on narrow/wide windows). render_max_height is in
        // real screen lines; hs_base is a multiplier on the logical scene height; -1 is the "1/2 native" value from
        // this window above.
        double base_lines = g_oh_max_h == -1 ? half_base_lines : (double)g_oh_max_h;
        double target = base_lines / scene_logical_h;
        double ss = g_oh_ssaa / 100.0;  // (1.0 unless 画质预览's supersampling is on)
        if (g_oh_dyn) { dyn_update(now, gpu_ms); hs_base = target * g_dyn * ss; }
        else hs_base = target * ss;
    } else if (mode >= 1 && mode <= 8) {
        hs_base = mode * (scene_logical_h / 900.0);
    } else {
        hs_base = base_scale * out_logical_h / scene_logical_h;  // Match display
        // (Auto output: the shares below are of the screen's lines, as they were before it - only the final image is
        // smaller - and at most the scene's size in it: 50% on a 1440-line screen stays 720 lines, 75% is 1080)
        double base = out_auto ? fmax(fit, 0.1) * 1080.0 / scene_logical_h : hs_base, share = 1.0;
        if (mode == RES_DYNAMIC) { dyn_update(now, gpu_ms); share = g_dyn; }
        else if (mode == RES_Q75) share = 0.75;
        else if (mode == RES_Q25) share = 0.25;
        else if (mode == RES_Q50) share = 0.5;
        if (mode != RES_MATCH) hs_base = fmin(base * share, hs_base);
    }
    hs_base = fmax(hs_base, 0.1);
    o->scene_sx = hs_base * (expand_h ? shape : 1.0);
    o->scene_sy = hs_base / (expand_v ? shape : 1.0);
    double scap = fmin(MAX_TEX / (scene_logical_w * o->scene_sx), MAX_TEX / (scene_logical_h * o->scene_sy));
    if (scap < 1.0) { o->scene_sx *= scap; o->scene_sy *= scap; }
    if (g_oh_valid && g_oh_ssaa != 100) {
        static int ss_logged;
        if (ss_logged != g_oh_ssaa) {
            ss_logged = g_oh_ssaa;
            LOG("[res] supersample %d%%: scene %.0fx%.0f\n", g_oh_ssaa, scene_logical_w * o->scene_sx,
                scene_logical_h * o->scene_sy);
        }
    }
    if (reshape) {
        if (fabs(shape - exp_last_shape) > 0.001 || dw != exp_last_dw || dh != exp_last_dh) {
            exp_last_shape = shape; exp_last_dw = dw; exp_last_dh = dh;
            LOG("[expand] window %.0fx%.0f: base 16:9 %.0fx%.0f, bars %s -> %s FOV (shape %.3f), render %.0fx%.0f, scene %.0fx%.0f%s\n",
                dw, dh, 1920.0 * fit, 1080.0 * fit, expand_h ? "left/right" : "top/bottom",
                expand_h ? "horizontal" : "vertical", shape, out_logical_w * o->sx, out_logical_h * o->sy,
                scene_logical_w * o->scene_sx, scene_logical_h * o->scene_sy, handheld ? " [handheld]" : "");
        }
    } else {
        exp_last_shape = -2.0;
    }
    // where the image goes in the window: fills it when reshaped, else a fitted 16:9 box
    if (reshape) { o->vw = dw; o->vh = dh; }
    else { o->vw = 1920.0 * fit; o->vh = 1080.0 * fit; }
    o->vx = ox + (dw - o->vw) / 2; o->vy = oy + (dh - o->vh) / 2;
    atomic_store_explicit(&g_last_ow, (int)lround(out_logical_w * o->sx), memory_order_relaxed);
    atomic_store_explicit(&g_last_oh, (int)lround(out_logical_h * o->sy), memory_order_relaxed);
    atomic_store_explicit(&g_last_sw, (int)lround(scene_logical_w * o->scene_sx), memory_order_relaxed);
    atomic_store_explicit(&g_last_sh, (int)lround(scene_logical_h * o->scene_sy), memory_order_relaxed);
}
