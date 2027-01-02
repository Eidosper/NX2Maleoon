// Performance overlay on Android (the in-game menu's Show FPS, ui/menu.mm; on by default there): Swap2-Native's
// (android/.../PerformanceOverlay.java), drawn the same, on the same canvas units. A double tap on it switches the two
// modes (ui/touch_controls.mm), a finger drags it anywhere on the screen (g_settings.overlay_pos):
// - Compact, one line (520 x 34; about 600 with a driver badge): the frame rate (with frame generation, the game's > the
//   shown), the frame time, the app's RAM, the SoC's and the battery's temperature.
// - Detailed (270 x 286): the GPU's maker (or the driver's badge) and name, the frame rate and time, charts of the frame rate, frame
//   time and RAM (96 samples of 500 ms: 48 s), the GPU's time a frame, the CPU clusters' clock caps, the temperatures
//   and battery level, the phone's free memory and Android's thermal state.
// - Frame rate only: the number alone (a Discord ask: "way too many numbers").
// Settings (Video): size 40-150 % (75 % Swap2's), opacity 20-100 %, the background 0-100 % (0: the text alone, outlined),
// the frame rate colored against the rate aimed at, and a switch per item (g_settings.overlay_*): in the detailed view an
// item switched off reads "--", as there; on the compact line it's left out and the line is shorter. The readings: runtime/platform/android.c plat_device_stats (the battery and
// thermal state from the activity, reportDeviceStats), the CPU caps from cpufreq (each cluster's scaling_max_freq),
// frame generation from vulkan/lsfg/lsfg_present.c.
// The 1% low (its own switch, off by default: OVERLAY_LOW1; compact and detailed): the slowest 1% of the game's frames
// over the last 10 s (ui/low1.h), timed here from one game frame's overlay to the next. Each generated frame draws the
// overlay too (vulkan/device.c vk_present_generated): those draws are skipped, so they don't hide a stutter.
// LARECOMP_LOW1_LOG=1: its value in the log each second.
// The driver's badge (orange, TURNIP's since the start): only when a driver the user chose runs, not the system's -
// TURNIP, PANVK, RADV, ADRENO, MALI... (vulkan/device.c vk_driver_badge).
#if defined(__ANDROID__) || defined(__OHOS__)
#include <SDL3/SDL.h>
#include <ctype.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"

extern "C" {
#include "platform.h"
#include "../settings.h"
#include "../../ohos_hdr.h"
#include "../../ohos_rt.h"
const char *vk_gpu_desc(void);  // vulkan/device.c: "<device> - <driver>"
const char *vk_driver_badge(const char **full);  // vulkan/device.c: "TURNIP"... ("" the system's driver)
double vk_frame_gpu_ms(void);   // vulkan/exec.c
uint64_t renderer_present_count(void);  // vulkan/device.c: the game's frames
int vk_fg_status(const char **why);     // vulkan/lsfg/lsfg_present.c: 1 generating, 2 on and waiting, 0 off, -1 unavailable
int vk_vrs_mode(void);                  // vulkan/exec.c: 1 when VRS is active (LARECOMP_VRS)
int vk_bg_compile_busy(void);           // vulkan/exec.c: 1 while background shader/pipeline compile or prewarm runs
void vk_bg_compile_info(int *active, int *queued, int *max_age_ms);  // vulkan/exec.c: running/queued jobs, longest age
bool framepace_on(void);                // hle/framepace.c: the frame pacer runs the game (else its own 30)
int framepace_target(void);             // hle/framepace.c: the frame rate aimed at now (0: no limit)
uint64_t vk_frame_counter(void);        // vulkan/device.c: the window's presents of game frames
bool vk_present_generated(void);        // vulkan/device.c: a generated frame's overlay is being drawn
unsigned vk_background_count(void);     // vulkan/device.c: the times the app went to the background
unsigned rt_reboot_count(void);         // main.c: the game's restarts and returns to the start screen
void ohos_output_scale_last(int *out_w, int *out_h, int *scene_w, int *scene_h);  // nvn/output_scale.c: current sizes
void vk_mln_present_res(int *sw, int *sh, int *ow, int *oh, int *xeg);  // nvn/vulkan/device.c: last MLN direct present sizes
const char *mln_lowering_name(void);  // nvn/mln/mln_backend.c: NVN / Vulkan / Mln perf overlay tag
}
#include "low1.h"

extern ImFont *g_overlay_font;  // ui/menu.mm: Android's Roboto (Swap2-Native's draws with Android's sans-serif)
extern float g_screen_dp;       // ui/menu.mm: the screen's px a dp, and its height in pixels
extern int g_screen_h_px;

// Where it was last drawn (pixels: x, y, w, h): ui/touch_controls.mm drags it with a finger (g_settings.overlay_pos)
float g_perf_rect[4];

// OHOS auto-transparency (setting 浮窗自动透明 = g_settings.overlay_auto_transparent, default on):
//   idle      70 % transparent (30 % opacity), still readable over the game
//   tapped    fully opaque for 4 s, then fades back to the idle transparency (ui/touch_controls.mm calls
//             perf_overlay_tap() on a tap on the strip); off: the fixed g_settings.overlay_opacity as before
#define PERF_IDLE_TRANSPARENCY 0.70f
#define PERF_TAP_OPAQUE_NS 4000000000ull
static uint64_t perf_tap_until_ns;   // (UI thread only: touch_controls_event and perf_overlay_draw)
extern "C" void perf_overlay_tap(void) {
    perf_tap_until_ns = SDL_GetTicksNS() + PERF_TAP_OPAQUE_NS;
}

// In-game test identity: LARECOMP_TEST_ID (#006) + LARECOMP_TEST_CODE (G1-IPA), set per variant by the test script.
// Shown in the performance window header (detail) and as the first chip (compact), so every screenshot/log identifies the test.
static const char *perf_test_tag(void) {
    static int done;
    static char tag[64];
    if (!done) {
        done = 1;
        const char *id = getenv("LARECOMP_TEST_ID"), *code = getenv("LARECOMP_TEST_CODE");
        if (id && *id && code && *code) snprintf(tag, sizeof tag, "#%s %s", id, code);
        else if (code && *code) snprintf(tag, sizeof tag, "%s", code);
        else if (id && *id) snprintf(tag, sizeof tag, "#%s", id);
    }
    return tag;
}

static void place_top(ImVec2 display, ImVec2 size, float margin) {  // 右上角：FPS 叠加固定在右上，不跟随拖动位置
    ImVec2 p(display.x - size.x - margin, margin);
    p.x = fminf(fmaxf(p.x, 0), fmaxf(display.x - size.x, 0));
    p.y = fminf(fmaxf(p.y, 0), fmaxf(display.y - size.y, 0));
    ImGui::SetNextWindowPos(p);
    ImGui::SetNextWindowSize(size);
}

// The CPU clusters' caps (cpufreq policies, read once, in order): kHz, 0 unreadable
#define NCL 4
static struct { char dir[64]; long cap_khz; } cl[NCL];
static int ncl = -1;
static long read_long(const char *path) {
    FILE *f = fopen(path, "re");
    long v = -1;
    if (f) {
        if (fscanf(f, "%ld", &v) != 1) v = -1;
        fclose(f);
    }
    return v;
}
static void read_caps(void) {
    if (ncl < 0) {
        ncl = 0;
        for (int p = 0; p < 16 && ncl < NCL; p++) {
            char path[96];
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_max_freq", p);
            if (read_long(path) <= 0) continue;
            snprintf(cl[ncl].dir, sizeof cl[ncl].dir, "/sys/devices/system/cpu/cpufreq/policy%d", p);
            ncl++;
        }
    }
    for (int i = 0; i < ncl; i++) {
        char path[96];
        snprintf(path, sizeof path, "%s/scaling_max_freq", cl[i].dir);
        cl[i].cap_khz = read_long(path);
    }
}

static long mem_total_mb(void) {
    static long t = -1;
    if (t < 0) {
        long kb = 0;
        FILE *f = fopen("/proc/meminfo", "re");
        if (f) {
            if (fscanf(f, "MemTotal: %ld kB", &kb) != 1) kb = 0;
            fclose(f);
        }
        t = kb >> 10;
    }
    return t;
}

// Drawing on Swap2's canvas: o its top left, u pixels a unit; text at a baseline, as Android's drawText
static ImDrawList *dl;
static ImFont *font;
static ImVec2 o;
static float u;
static float bg = 1;    // the background's opacity (g_settings.overlay_bg): the panels' rects (bg_rect)
static bool outline;    // a thin background: the text outlined in black, to read over the game
static float layer_opacity = 1;  // multiplier on every colour's alpha (fixed opacity, or auto-transparency idle/tap)
static ImU32 argb(uint32_t c) {
    float a = (float)(c >> 24) * layer_opacity;
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    return IM_COL32((c >> 16) & 255, (c >> 8) & 255, c & 255, (int)lroundf(a));
}
static void rect(float x0, float y0, float x1, float y1, float r, uint32_t c) {
    dl->AddRectFilled(ImVec2(o.x + x0 * u, o.y + y0 * u), ImVec2(o.x + x1 * u, o.y + y1 * u), argb(c), r * u);
}
static void bg_rect(float x0, float y0, float x1, float y1, float r, uint32_t c) {  // (none at 0 %)
    uint32_t a = (uint32_t)lroundf((c >> 24) * bg);
    if (a) rect(x0, y0, x1, y1, r, (a << 24) | (c & 0xFFFFFF));
}
static float text_w(const char *s, float size) { return font->CalcTextSizeA(size * u, FLT_MAX, 0, s).x / u; }
static void text(const char *s, float x, float y, float size, uint32_t c) {
    float px = size * u;
    ImVec2 at(o.x + x * u, o.y + y * u - font->Ascent * px / font->FontSize);
    if (outline) {
        float d = fmaxf(1.0f, px * 0.07f);
        static const float k[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-0.7f, -0.7f}, {0.7f, -0.7f}, {-0.7f, 0.7f}, {0.7f, 0.7f}};
        for (const auto &e : k) dl->AddText(font, px, ImVec2(at.x + e[0] * d, at.y + e[1] * d), IM_COL32(0, 0, 0, (int)lroundf(200 * layer_opacity)), s);
    }
    dl->AddText(font, px, at, argb(c), s);
}
static void text_fit(const char *s, float x, float y, float size, uint32_t c, float maxw) {
    char b[256];
    snprintf(b, sizeof b, "%s", s);
    for (int n = (int)strlen(b); n > 1 && text_w(b, size) > maxw;) b[--n] = 0;
    text(b, x, y, size, c);
}
// Color the frame rate: green holding the rate aimed at, yellow a little under, red well under
static uint32_t fps_color(float fps, uint32_t plain) {
    if (!g_settings.overlay_fps_color || !isfinite(fps)) return plain;
    int t = framepace_on() ? framepace_target() : 30;
    if (t <= 0) return plain;  // (no limit: nothing to hold)
    return fps >= t * 0.95f ? 0xFF5BE37D : fps >= t * 0.8f ? 0xFFFFD25A : 0xFFFF6B6B;
}
static void badge(const char *label, float x, float y, float w, uint32_t fill, uint32_t c) {
    rect(x, y, x + w, y + 20, 5, fill);
    text(label, x + 6, y + 14, 10, c);
}
static const char *number(char *b, float n) {  // one decimal, "--" when unknown
    if (isfinite(n)) snprintf(b, 16, "%.1f", n);
    else strcpy(b, "--");
    return b;
}

#define HN 96  // chart samples (every 500 ms: 48 s)
static float hist[3][HN];
static int hcount, hnext;
static void chart(int metric, float x, float y, float w, float h, uint32_t color, const char *label) {
    bg_rect(x, y, x + w, y + h, 4, 0xFF1B293D);
    float mx = 1;
    for (int i = 0; i < hcount; i++)
        if (isfinite(hist[metric][i])) mx = fmaxf(mx, hist[metric][i]);
    ImVec2 pts[HN];
    int n = 0;
    float px0 = x + 4, pw = w - 8, ptop = y + 15, pbase = y + h - 5;
    for (int i = 0; i <= hcount; i++) {
        float v = i < hcount ? hist[metric][(hnext - hcount + i + HN) % HN] : NAN;
        if (isfinite(v)) {
            pts[n++] = ImVec2(o.x + (px0 + pw * i / 95.0f) * u, o.y + (pbase - (pbase - ptop) * v / mx) * u);
        } else {
            if (n > 1) dl->AddPolyline(pts, n, argb(color), 0, 1.4f * u);
            n = 0;
        }
    }
    text(label, x + 5, y + 11, 8, 0xFFAFC0D6);
}

// The 1% low (ui/low1.h): each game frame's time, from the overlay's last draw for a game frame to this one. Only frames
// that follow on from each other count: the window starts over after a frame the overlay missed (Show FPS off a while,
// no window image), a time in the background, a restart of the game or a return to the start screen, the menu (it
// covers the game: none of its frames count) and frame generation switched on or off. The time up to the draw after
// the one that started it over is not a frame either: it can hold what caused it (the pause in the background, a
// restart's teardown). Its value once a second.
static Low1 low1;
static float low1_update(uint64_t now, bool menu_open) {
    static uint64_t last_ns, last_frame, next_ns;
    static unsigned last_bg, last_reboots;
    static int last_gen = -1;
    static bool skip;
    static float value = NAN;
    static int log_on = -1;
    if (log_on < 0) log_on = getenv("LARECOMP_LOW1_LOG") && atoi(getenv("LARECOMP_LOW1_LOG"));
    if (vk_present_generated()) return value;  // (a generated frame: the game's frame comes after it, and counts)
    uint64_t frame = vk_frame_counter();
    unsigned bg = vk_background_count(), reboots = rt_reboot_count();
    int gen = vk_fg_status(NULL) >= 1;
    bool follows = !menu_open && frame == last_frame + 1 && bg == last_bg && reboots == last_reboots && gen == last_gen;
    if (!follows) {
        if (log_on && low1.count)
            fprintf(stderr, "[low1] window starts over (%s)\n", menu_open ? "menu" : bg != last_bg ? "background"
                    : reboots != last_reboots ? "restart" : gen != last_gen ? "frame generation" : "frames missed");
        low1_reset(&low1);
        value = NAN, next_ns = now + 1000000000ull, skip = true;
    } else if (skip || !last_ns)
        skip = false;  // (timing starts again from this draw)
    else
        low1_add(&low1, now, (float)((now - last_ns) / 1e6));
    last_ns = menu_open ? 0 : now, last_frame = frame, last_bg = bg, last_reboots = reboots, last_gen = gen;
    if (now >= next_ns) {
        value = low1_fps(&low1, now);
        next_ns = now + 1000000000ull;
        if (log_on) fprintf(stderr, "[low1] %.1f fps (%d frames kept)\n", value, low1.count);
    }
    return value;
}

// Called each frame the overlay is on (ui/menu.mm), the menu open or not: hidden under it (#142), but the 1% low sees it
void perf_overlay_draw(ImVec2 display, float scale, bool menu_open) {
    // the readings, twice a second (Swap2's samples)
    static uint64_t next_ns, t0, game0, last_sample;
    static int frames;
    static float shown = NAN, game_fps = NAN, gpu_ms = NAN;
    static int fg = 0;
    static PlatDeviceStats ds;
    uint64_t now = SDL_GetTicksNS();
    int items = g_settings.overlay_items;
    // b324: simple FPS-only badge (overlay = fps): just the frame rate in the top-right corner, no charts/stats.
    if (g_settings.overlay_style == 2) {
        static uint64_t s_next, s_t0;
        static int s_frames;
        static float s_fps = NAN;
        s_frames++;
        if (now >= s_next) {
            if (s_t0) s_fps = (float)((double)s_frames * 1e9 / (double)(now - s_t0));
            s_frames = 0, s_t0 = now, s_next = now + 500000000ull;
        }
        if (menu_open) return;
        ImFont *f = g_overlay_font ? g_overlay_font : ImGui::GetFont();
        float fscale = (g_settings.overlay_scale >= 40 && g_settings.overlay_scale <= 150 ? g_settings.overlay_scale : 75) / 75.0f;
        float px = 28.0f * scale * fscale;
        if (px < 16.0f) px = 16.0f;
        char buf[48], num[24];
        snprintf(buf, sizeof buf, "%s FPS", number(num, s_fps));
        ImVec2 ts = f->CalcTextSizeA(px, FLT_MAX, 0, buf);
        float pad = 8.0f * scale, margin = 14.0f * scale;
        float bw = ts.x + pad * 2, bh = ts.y + pad * 2;
        ImVec2 p(fmaxf(display.x - margin - bw, 0), margin);
        ImDrawList *fg = ImGui::GetForegroundDrawList();
        fg->AddRectFilled(p, ImVec2(p.x + bw, p.y + bh), IM_COL32(8, 14, 24, 150), 6.0f * scale);
        fg->AddRect(p, ImVec2(p.x + bw, p.y + bh), IM_COL32(80, 219, 235, 150), 6.0f * scale, 0, 1.5f * scale);
        uint32_t fc = fps_color(s_fps, 0xFF6DE6EF);
        fg->AddText(f, px, ImVec2(p.x + pad, p.y + pad),
                    IM_COL32((fc >> 16) & 255, (fc >> 8) & 255, fc & 255, (fc >> 24) & 255), buf);
        return;
    }
    // (switched off, it keeps nothing: switched on again, the frames missed meanwhile start it over)
    float low1v = items & OVERLAY_LOW1 ? low1_update(now, menu_open) : NAN;
    if (menu_open) return;
    frames++;
    if (now >= next_ns) {
        uint64_t g = renderer_present_count();
        if (t0) {
            double dt = (now - t0) / 1e9;
            shown = (float)(frames / dt);
            game_fps = (float)((g - game0) / dt);
        }
        game0 = g, frames = 0, t0 = now;
        next_ns = now + 500000000ull;
        double gm = vk_frame_gpu_ms();
        gpu_ms = gm > 0 ? (float)gm : NAN;
        plat_device_stats(&ds);
        read_caps();
        fg = vk_fg_status(NULL);
        bool gen = fg == 1 || fg == 2;
        float fps = gen ? game_fps : shown;
        if (last_sample && now - last_sample > 2000000000ull) hcount = hnext = 0;  // (hidden a while: a new history)
        last_sample = now;
        hist[0][hnext] = items & OVERLAY_FPS ? fps : NAN;
        hist[1][hnext] = items & OVERLAY_FPS && fps > 0 ? 1000.0f / fps : NAN;
        hist[2][hnext] = items & OVERLAY_MEMORY ? (float)ds.rss_mb : NAN;
        hnext = (hnext + 1) % HN;
        if (hcount < HN) hcount++;
    }

    // what is shown (an item switched off reads "--")
    bool gen = fg == 1 || fg == 2;
    float fps = NAN, presented = NAN, ms = NAN, gms = NAN, soc = NAN, bat = NAN;
    int level = -1, thermal = -1;
    long rss = -1, total = 0, avail = 0;
    char cpu[64] = "--";
    if (items & OVERLAY_FPS) {
        fps = gen ? game_fps : shown, presented = shown;
        ms = fps > 0 ? 1000.0f / fps : NAN;
    }
    if (items & OVERLAY_GPU) gms = gpu_ms;
    if (items & OVERLAY_MEMORY) rss = ds.rss_mb, total = mem_total_mb(), avail = ds.avail_mb;
    if (items & OVERLAY_BATTERY) {
        soc = ds.soc_temp_c > 0 ? ds.soc_temp_c : NAN, bat = ds.batt_temp_c > 0 ? ds.batt_temp_c : NAN;
        level = ds.batt_pct >= 0 ? (int)lroundf(ds.batt_pct) : -1;
    }
    if (items & OVERLAY_THROTTLE) thermal = ds.thermal;
    if (items & OVERLAY_CPU) {
        int n = 0;
        for (int i = 0; i < ncl; i++)
            if (cl[i].cap_khz > 0) n += snprintf(cpu + n, sizeof cpu - n, "%s%ld", n ? " / " : "", cl[i].cap_khz / 1000);
        if (n) snprintf(cpu + n, sizeof cpu - n, " MHz");
    }

    // the GPU: its name, maker and driver (one the user chose, not the system's, is marked: it changes what runs)
    static char gpu[96];
    static const char *brand = "GPU", *drv = "", *drv_full = "";
    if (!gpu[0]) {
        const char *d = vk_gpu_desc();
        const char *sep = strstr(d, " - ");
        if (d[0]) {
            snprintf(gpu, sizeof gpu, "%.*s", sep ? (int)(sep - d) : (int)strlen(d), d);
            drv = vk_driver_badge(&drv_full);
            char low[96];
            for (int i = 0; i < (int)sizeof low; i++) low[i] = (char)tolower((unsigned char)gpu[i]);
            brand = strstr(low, "adreno") ? "QUALCOMM" : strstr(low, "mali") || strstr(low, "immortalis") ? "ARM"
                    : strstr(low, "nvidia") ? "NVIDIA" : strstr(low, "xclipse") ? "SAMSUNG" : "GPU";
        }
    }

    bool detail = g_settings.overlay_style == 0;  // 完全模式；简洁模式（compact 及旧 fps 配置）统一为横向单行
    bg = (g_settings.overlay_bg >= 0 && g_settings.overlay_bg <= 100 ? g_settings.overlay_bg : 100) / 100.0f;
    outline = bg < 0.35f;
    float size = (g_settings.overlay_scale >= 40 && g_settings.overlay_scale <= 150 ? g_settings.overlay_scale : 75) / 100.0f;
    float base_alpha = (g_settings.overlay_opacity >= 20 && g_settings.overlay_opacity <= 100 ? g_settings.overlay_opacity : 100) / 100.0f;
    if (g_settings.overlay_auto_transparent) {
        float target = now < perf_tap_until_ns ? 1.0f : (1.0f - PERF_IDLE_TRANSPARENCY);
        static float eased = -1;
        static uint64_t eased_ns;
        float dt = eased_ns && now > eased_ns ? (float)((now - eased_ns) / 1e9) : 1.0f;
        if (eased < 0) eased = target;
        eased += (target - eased) * fminf(1.0f, dt * 12.0f);
        if (fabsf(eased - target) < 0.002f) eased = target;
        eased_ns = now;
        layer_opacity = eased;
    } else {
        layer_opacity = base_alpha;
    }
    float alpha = layer_opacity;
    char a[16], b[16], f[48];
    if (isfinite(presented) && presented > fps + 1) snprintf(f, sizeof f, "%s > %s FPS", number(a, fps), number(b, presented));
    else snprintf(f, sizeof f, "%s FPS", number(a, fps));
    char ram[24];
    if (rss < 0) strcpy(ram, "--");
    else snprintf(ram, sizeof ram, "%ld MB", rss);
    // current sizes: 3D scene render resolution (follows the dynamic resolution steps) > output resolution
    int out_w = 0, out_h = 0, scene_w = 0, scene_h = 0;
    ohos_output_scale_last(&out_w, &out_h, &scene_w, &scene_h);
    // MLN direct present does not go through output_scale: report the image the game presented (its own render size,
    // e.g. 1280x720 handheld / 1920x1080 docked) and what the window got (the fitted box, XEG-upscaled when active).
    int mw = 0, mh = 0, mow = 0, moh = 0, mxeg = 0;
    vk_mln_present_res(&mw, &mh, &mow, &moh, &mxeg);
    if (mw > 0 && mh > 0 && mow > 0 && moh > 0) { scene_w = mw; scene_h = mh; out_w = mow; out_h = moh; }
    char res[48];
    if (scene_w > 0 && scene_h > 0 && out_w > 0 && out_h > 0)
        snprintf(res, sizeof res, "%dx%d>%dx%d%s", scene_w, scene_h, out_w, out_h, mxeg ? " XEG" : "");
    else strcpy(res, "--");

    bool rt_on = ohos_rt_effective() != 0;
    bool vrs_on = vk_vrs_mode() != 0;
    uint32_t rt_col = 0xFF8DFF9C;
    char res_line[128];
    int rn = snprintf(res_line, sizeof res_line, "%s %s", mln_lowering_name(), res);
    if (rt_on && rn > 0 && rn < (int)sizeof res_line) rn += snprintf(res_line + rn, sizeof res_line - rn, " | RayTrace");
    if (vrs_on && rn > 0 && rn < (int)sizeof res_line) rn += snprintf(res_line + rn, sizeof res_line - rn, " | VRS");
    font = g_overlay_font ? g_overlay_font : ImGui::GetFont();
    uint32_t fcol = fps_color(fps, 0xFF6DE6EF);
    // 简洁模式：横向单行，每项按最宽读数预留宽度，关闭的项直接省略
    static const float CGAP = 14;
    char cs[8][64];
    float cw[8], csz[8] = {15, 13, 13, 13, 13, 13, 12, 12};
    const uint32_t ccol[8] = {fcol, 0xFFFFFFFF, 0xFFFFCE78, 0xFFE3EAF5, 0xFFFFD477, 0xFFFFD477, 0xFF8FE3F2, rt_col};
    const int cbit[8] = {OVERLAY_FPS, OVERLAY_FPS, OVERLAY_LOW1, OVERLAY_MEMORY, OVERLAY_BATTERY, OVERLAY_BATTERY, -1, -1};
    const char *widest[8] = {gen ? "88.8 > 88.8 FPS" : "88.8 FPS", "888.8 ms", "1% LOW 88.8", "RAM 8888 MB", "SoC 88.8\xc2\xb0",
                             "BAT 88.8\xc2\xb0", "Vulkan 8888x8888>8888x8888 | RayTrace | VRS", ""};
    char low1s[24];
    snprintf(low1s, sizeof low1s, "1%% LOW %s", number(a, low1v));
    snprintf(cs[0], sizeof cs[0], "%s", f);
    snprintf(cs[1], sizeof cs[1], "%s ms", number(a, ms));
    snprintf(cs[2], sizeof cs[2], "%s", low1s);
    snprintf(cs[3], sizeof cs[3], "RAM %s", ram);
    snprintf(cs[4], sizeof cs[4], "SoC %s\xc2\xb0", number(a, soc));
    snprintf(cs[5], sizeof cs[5], "BAT %s\xc2\xb0", number(a, bat));
    snprintf(cs[6], sizeof cs[6], "%s", res_line);
    cs[7][0] = 0;

    const char *hdr_tag = ohos_hdr_short();
    const char *hdr_detail = ohos_hdr_detail();
    uint32_t hdr_col = ohos_hdr_should_encode() ? 0xFF8DFF9C : (ohos_hdr_requested_mode() != 0 ? 0xFFFF9F43 : 0xFF92A5BC);
    bool custom = drv[0] != 0;
    float bw = custom ? fmaxf(56, text_w(drv, 9) + 12) : 0;
    const char *ttag = perf_test_tag();
    float tw = ttag[0] ? fmaxf(text_w(ttag, 13), text_w("#000 G1-IPA-VS", 13)) : 0;

    float W, H;
    if (!detail) {
        float cx = 14;
        if (tw > 0) cx += tw;
        int shown_items = 0;
        for (int i = 0; i < 8; i++) {
            cw[i] = 0;
            if (!cs[i][0]) continue;
            if (cbit[i] >= 0 && !(items & cbit[i])) continue;
            cw[i] = fmaxf(text_w(cs[i], csz[i]), text_w(widest[i], csz[i]));
            cx += cw[i] + ((shown_items || tw > 0) ? CGAP : 0);
            shown_items++;
        }
        bool show_hdr_tag = hdr_tag && hdr_tag[0];
        if ((shown_items || tw > 0) && (show_hdr_tag || custom)) cx += CGAP;
        if (show_hdr_tag) {
            cx += text_w(hdr_tag, 13);
            if (custom) cx += CGAP;
        }
        if (custom) cx += bw;
        cx += 14;
        if (!shown_items && !custom && !show_hdr_tag && tw <= 0) {  // (the simple line with nothing on it)
            g_perf_rect[2] = g_perf_rect[3] = 0;
            return;
        }
        W = cx, H = 32;
    } else {
        W = 860, H = 72;  // 横向置顶仪表条：身份/HDR | 帧率 | 三张迷你曲线 | 系统状态
    }
    // a unit is a dp, as Swap2's (this draws at the swapchain's size, the screen's scaled by display.y / its height)
    u = (g_screen_dp > 0 ? g_screen_dp : 2.75f) * size * (g_screen_h_px > 0 ? display.y / g_screen_h_px : scale);
    u = fminf(u, fminf(display.x / W, display.y / H));
    place_top(display, ImVec2(W * u, H * u), 6.0f * u);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##perf", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs |
                                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    dl = ImGui::GetWindowDrawList();
    o = ImGui::GetWindowPos();
    g_perf_rect[0] = o.x, g_perf_rect[1] = o.y, g_perf_rect[2] = W * u, g_perf_rect[3] = H * u;

    bg_rect(0, 0, W, H, 10, 0xE6101829);
    bg_rect(0, 7, 3, H - 14, 2, 0xFF50DBEB);
    if (!detail) {
        float x = 14;
        bool first = true;
        if (tw > 0) {
            text(ttag, x, 22, 13, 0xFFFFE08A);
            x += tw + CGAP;
            first = false;
        }
        for (int i = 0; i < 8; i++) {
            if (!cs[i][0]) continue;
            if (cbit[i] >= 0 && !(items & cbit[i])) continue;
            if (!first) rect(x - CGAP * 0.5f, 8, x - CGAP * 0.5f + 0.7f, H - 8, 0, 0x335E8AA8);
            text(cs[i], x, 22, csz[i], ccol[i]);
            x += cw[i] + CGAP;
            first = false;
        }
        if (hdr_tag && hdr_tag[0]) {
            if (!first) rect(x - CGAP * 0.5f, 8, x - CGAP * 0.5f + 0.7f, H - 8, 0, 0x335E8AA8);
            text(hdr_tag, x, 22, 13, hdr_col);
            x += text_w(hdr_tag, 13) + (custom ? CGAP : 0);
            first = false;
        }
        if (custom) badge(drv, x - 2, 6, bw, 0xFF4A2A12, 0xFFFF9F43);
    } else {
        // 左区：标题 / GPU / 当下分辨率 / HDR 状态（有测试编号时用高亮测试标签替代标题）
        if (ttag[0]) text_fit(ttag, 14, 16, 10, 0xFFFFE08A, 152);
        else text("BOTW / MONITOR", 14, 16, 9, 0xFF92A5BC);
        if (custom) badge(drv, 206 - bw, 6, bw, 0xFF4A2A12, 0xFFFF9F43);
        else {
            float pw = fmaxf(34, text_w(brand, 8) + 10);
            bg_rect(206 - pw, 6, 206, 23, 4, 0xFF203A50);
            text_fit(brand, 206 - pw + 5, 18, 8, 0xFF6DE6EF, pw - 10);
        }
        text_fit(gpu[0] ? gpu : "GPU", 14, 34, 11.5f, 0xFFFFFFFF, 192);
        {
            // 分辨率 | RayTrace | VRS：光追和 VRS 开启才显示（无 ON/OFF 字样）
            text_fit(res_line, 14, 46.5f, 8.5f, rt_on || vrs_on ? 0xFF8DFF9C : 0xFF8FE3F2, 192);
        }
        if (ohos_hdr_should_encode())
            text_fit(hdr_detail && hdr_detail[0] ? hdr_detail : "HDR", 14, 60, 8.5f, hdr_col, 192);
        rect(216, 10, 216.7f, H - 10, 0, 0x335E8AA8);
        // 帧率区
        text("FRAME RATE", 228, 16, 8, 0xFF92A5BC);
        if (vk_bg_compile_busy()) {
            int ca = 0, cq = 0, cage = 0;
            char ctag[32];
            vk_bg_compile_info(&ca, &cq, &cage);
            if (ca > 0 && cq > 0 && cage >= 1) snprintf(ctag, sizeof ctag, "COMPILE %d+%d %ds", ca, cq, cage);
            else if (ca > 0 && cq > 0) snprintf(ctag, sizeof ctag, "COMPILE %d+%d", ca, cq);
            else if (ca > 0 && cage >= 1) snprintf(ctag, sizeof ctag, "COMPILE %d %ds", ca, cage);
            else if (ca > 0) snprintf(ctag, sizeof ctag, "COMPILE %d", ca);
            else if (cq > 0) snprintf(ctag, sizeof ctag, "COMPILE +%d", cq);
            else snprintf(ctag, sizeof ctag, "COMPILE");
            float csize = 7.4f, cw = text_w(ctag, csize);
            float cavail = 338 - (228 + text_w("FRAME RATE", 8) + 5);
            while (csize > 5.4f && cw > cavail) { csize -= 0.4f; cw = text_w(ctag, csize); }
            bg_rect(340 - cw - 3.5f, 6.5f, 340, 22, 4, 0x33FF9F43);
            text(ctag, 338 - cw, 16, csize, 0xFFFFC46B);
        }
        char fa[16], msa[16], lwa[16], msline[72];
        number(fa, fps);
        float fw = text_w(fa, 22);
        text(fa, 228, 43, 22, fcol);
        text("FPS", 228 + fw + 4, 43, 9, fcol);
        if (items & OVERLAY_LOW1)
            snprintf(msline, sizeof msline, "%s ms  L:%s%s", number(msa, ms), number(lwa, low1v),
                     gen && presented > fps + 1 ? " G" : "");
        else
            snprintf(msline, sizeof msline, "%s ms%s", number(msa, ms), gen && presented > fps + 1 ? "  GAME" : "");
        text_fit(msline, 228, 58, 8.5f, 0xFFE3EAF5, 106);
        rect(342, 10, 342.7f, H - 10, 0, 0x335E8AA8);
        // 迷你曲线区：FPS / ms / RAM 横向并排
        chart(0, 352, 16, 94, 40, 0xFF50DBEB, "FPS");
        chart(1, 454, 16, 94, 40, 0xFFFFCE78, "MS");
        chart(2, 556, 16, 94, 40, 0xFFA699FF, "RAM MB");
        rect(660, 10, 660.7f, H - 10, 0, 0x335E8AA8);
        // 系统状态区：四行（GPU/内存、CPU、温度/电量、可用内存/热状态），适配 72 高度
        float sx = 672, sr = 846;
        char line[160], v1[16], v2[16];
        snprintf(line, sizeof line, "GPU %s ms", number(v1, gms));
        text_fit(line, sx, 17.0f, 9, 0xFFE3EAF5, 72);
        snprintf(line, sizeof line, "RAM %s", ram);
        text(line, sr - fminf(text_w(line, 9), 96), 17.0f, 9, 0xFFE3EAF5);
        snprintf(line, sizeof line, "CPU %s", cpu);
        text_fit(line, sx, 31.5f, 8.5f, 0xFFB9C7D8, sr - sx);
        char lv[8];
        if (level < 0) strcpy(lv, "--");
        else snprintf(lv, sizeof lv, "%d%%", level);
        snprintf(line, sizeof line, "SoC %s\xc2\xb0  BAT %s\xc2\xb0  %s", number(v1, soc), number(v2, bat), lv);
        text_fit(line, sx, 46.0f, 9.0f, 0xFFFFD477, sr - sx);
        char fr[32], th[8];
        if (total <= 0) strcpy(fr, "--");
        else snprintf(fr, sizeof fr, "%.1f / %.1f GB", avail / 1024.0f, total / 1024.0f);
        if (thermal < 0) strcpy(th, "--");
        else snprintf(th, sizeof th, "%d", thermal);
        snprintf(line, sizeof line, "Free %s  T:%s", fr, th);
        text_fit(line, sx, 60.5f, 8.5f, 0xFFE3EAF5, sr - sx);
    }
    ImGui::Dummy(ImVec2(W * u, H * u));
    ImGui::End();
    ImGui::PopStyleVar(3);
}
#endif
