// RT-P0: ray tracing policy, capability gate and status for the BOTW recomp OHOS runtime.
// No Vulkan calls live here; see ohos_rt_render.c for the capture/BLAS/TLAS/XEG RTAO implementation.
#include "ohos_rt.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define LOG_RT(...) do { fprintf(stderr, "[rt] " __VA_ARGS__); fflush(stderr); } while (0)

static bool g_cfg_loaded;
static _Atomic bool g_requested;
static int g_mode = OHOS_RT_MODE_OFF;
static int g_ao_strength = 50;
static int g_shadow_strength = 20;
static int g_reflection_strength = 0;   // RT-P3 prototype: opt-in, default off until water mask validated on device
static int g_water_material = 22;        // BOTW G-buffer material class for water (TOTK/BOTW deferred research)
static uint32_t g_refl_mask[8];          // material IDs that enter the reflection ray-gen (water + wet ground list)
static int g_wetness = 35;               // wet-ground reflection blend scale 0..100 (%)
static int g_wet_count;                  // number of explicit wet-ground IDs configured (excluding water)
static float g_temporal_blend = 0.20f;
static float g_shadow_tmax = 45.0f;
static float g_shadow_cull = 50.0f;

static bool g_probed;
static bool g_hw_vk_rt;
static bool g_xeg_rt_any;
static bool g_xeg_shadow_ao;
static bool g_xeg_reflection;
static bool g_xeg_rtgi;

static bool g_effective;
static bool g_mask_ready;
static char g_status[160] = "off";
static char g_fail[160];

static bool ini_get(const char *ini, const char *key, char *out, size_t cap) {
    FILE *f = fopen(ini, "r");
    if (!f) return false;
    char line[512];
    size_t kl = strlen(key);
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '#' || *p == ';' || *p == '[') continue;
        if (strncasecmp(p, key, kl) != 0) continue;
        p += kl;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '=' && *p != ':') continue;
        p++;
        while (*p && isspace((unsigned char)*p)) p++;
        char *e = p + strlen(p);
        while (e > p && isspace((unsigned char)e[-1])) *--e = 0;
        snprintf(out, cap, "%s", p);
        found = true;
        break;
    }
    fclose(f);
    return found;
}

static bool truthy(const char *v) {
    if (!v) return false;
    return !strcasecmp(v, "1") || !strcasecmp(v, "on") || !strcasecmp(v, "true") || !strcasecmp(v, "yes");
}

static void load_config(void) {
    if (g_cfg_loaded) return;
    g_cfg_loaded = true;
    char path[512];
    const char *root = getenv("LARECOMP_DATA_ROOT");
    if (root && *root) snprintf(path, sizeof path, "%s/botwrecomp_launcher.ini", root);
    else snprintf(path, sizeof path, "botwrecomp_launcher.ini");

    const char *env = getenv("BOTW_RAYTRACING");
    char v[64] = {0};
    bool requested = false;
    if (env && *env) {
        requested = truthy(env);
    } else if (ini_get(path, "raytracing", v, sizeof v)) {
        requested = truthy(v);
    }
    if (ini_get(path, "rt_mode", v, sizeof v)) {
        if (!strcasecmp(v, "off") || !strcasecmp(v, "0")) g_mode = OHOS_RT_MODE_OFF;
        else if (!strcasecmp(v, "ao") || !strcasecmp(v, "rtao") || !strcasecmp(v, "rt_ao")) g_mode = OHOS_RT_MODE_AO;
    } else if (requested) {
        g_mode = OHOS_RT_MODE_AO;  // RT-P2a is AO-only; shadow/reflection arrive in later phases.
    }
    atomic_store_explicit(&g_requested, requested, memory_order_release);
    if (ini_get(path, "rt_ao_strength", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 0 && n <= 100) g_ao_strength = n;
    }
    if (ini_get(path, "rt_shadow_strength", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 0 && n <= 100) g_shadow_strength = n;
    }
    if (ini_get(path, "rt_reflection_strength", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 0 && n <= 100) g_reflection_strength = n;
    }
    if (ini_get(path, "rt_water_material", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 0 && n <= 255) g_water_material = n;
    }
    if (ini_get(path, "rt_wetness", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 0 && n <= 100) g_wetness = n;
    }
    {
        char list[256] = {0};
        g_wet_count = 0;
        memset(g_refl_mask, 0, sizeof g_refl_mask);
        if (g_water_material >= 0 && g_water_material <= 255)
            g_refl_mask[g_water_material >> 5] |= 1u << (g_water_material & 31);
        if (ini_get(path, "rt_wet_materials", list, sizeof list)) {
            const char *p = list;
            while (*p) {
                while (*p && !isdigit((unsigned char)*p) && *p != '-') p++;
                if (!*p) break;
                char *e = NULL;
                long n = strtol(p, &e, 10);
                if (e == p) break;
                p = e;
                if (n >= 0 && n <= 255) {
                    uint32_t bit = 1u << ((int)n & 31);
                    if (!(g_refl_mask[(int)n >> 5] & bit)) g_wet_count++;
                    g_refl_mask[(int)n >> 5] |= bit;
                }
            }
        }
    }
    if (ini_get(path, "rt_temporal_blend", v, sizeof v)) {
        float x = (float)atof(v);
        if (x >= 0.01f && x <= 1.0f) g_temporal_blend = x;
    }
    if (ini_get(path, "rt_shadow_tmax", v, sizeof v)) {
        float x = (float)atof(v);
        if (x >= 1.0f && x <= 300.0f) g_shadow_tmax = x;
    }
    if (ini_get(path, "rt_shadow_cull", v, sizeof v)) {
        float x = (float)atof(v);
        if (x >= 1.0f && x <= 500.0f) g_shadow_cull = x;
    }
    if (requested && g_mode == OHOS_RT_MODE_OFF) g_mode = OHOS_RT_MODE_AO;
    LOG_RT("config: requested=%d mode=%s ao_strength=%d%% shadow_strength=%d%% reflection_strength=%d%% water_mat=%d wet_ids=%d wetness=%d%% temporal_blend=%.2f shadow_tmax=%.0f shadow_cull=%.0f (%s)\n",
           requested ? 1 : 0, ohos_rt_mode_name(g_mode), g_ao_strength, g_shadow_strength, g_reflection_strength,
           g_water_material, g_wet_count, g_wetness, (double)g_temporal_blend, (double)g_shadow_tmax, (double)g_shadow_cull, path);
}

bool ohos_rt_requested(void) {
    load_config();
    return atomic_load_explicit(&g_requested, memory_order_acquire);
}

void ohos_rt_set_requested(bool on) {
    load_config();
    bool prev = atomic_exchange_explicit(&g_requested, on, memory_order_acq_rel);
    g_mode = on ? OHOS_RT_MODE_AO : OHOS_RT_MODE_OFF;
    if (!on) g_mask_ready = false;
    LOG_RT("live switch: requested %d -> %d (mode=%s, effective=%d)\n", prev ? 1 : 0, on ? 1 : 0,
           ohos_rt_mode_name(g_mode), (on && g_effective) ? 1 : 0);
}

int ohos_rt_mode_requested(void) {
    load_config();
    return ohos_rt_requested() ? g_mode : OHOS_RT_MODE_OFF;
}

const char *ohos_rt_mode_name(int mode) {
    switch (mode) {
    case OHOS_RT_MODE_AO: return "rtao";
    default: return "off";
    }
}

int ohos_rt_ao_strength(void) {
    load_config();
    return g_ao_strength;
}

int ohos_rt_shadow_strength(void) {
    load_config();
    return g_shadow_strength;
}

int ohos_rt_reflection_strength(void) {
    load_config();
    return g_reflection_strength;
}

int ohos_rt_water_material(void) {
    load_config();
    return g_water_material;
}

void ohos_rt_reflection_mask(uint32_t out_mask[8]) {
    load_config();
    memcpy(out_mask, g_refl_mask, sizeof g_refl_mask);
}

int ohos_rt_wetness(void) {
    load_config();
    return g_wetness;
}

int ohos_rt_wet_material_count(void) {
    load_config();
    return g_wet_count;
}

float ohos_rt_temporal_blend(void) {
    load_config();
    return g_temporal_blend;
}

float ohos_rt_shadow_tmax(void) {
    load_config();
    return g_shadow_tmax;
}

float ohos_rt_shadow_cull(void) {
    load_config();
    return g_shadow_cull;
}

void ohos_rt_set_hw_support(bool vk_rt, bool xeg_rt_any, bool xeg_rt_shadow_ao, bool xeg_rt_reflection, bool xeg_rtgi) {
    g_probed = true;
    g_hw_vk_rt = vk_rt;
    g_xeg_rt_any = xeg_rt_any;
    g_xeg_shadow_ao = xeg_rt_shadow_ao;
    g_xeg_reflection = xeg_rt_reflection;
    g_xeg_rtgi = xeg_rtgi;
    LOG_RT("caps: vk_rt=%d xeg_rt=%d shadow_ao=%d reflection=%d rtgi=%d\n", vk_rt ? 1 : 0, xeg_rt_any ? 1 : 0,
           xeg_rt_shadow_ao ? 1 : 0, xeg_rt_reflection ? 1 : 0, xeg_rtgi ? 1 : 0);
}

bool ohos_rt_hw_supported(void) { return g_probed && g_hw_vk_rt && g_xeg_shadow_ao; }
bool ohos_rt_xeg_shadow_ao(void) { return g_probed && g_xeg_shadow_ao; }
bool ohos_rt_xeg_reflection(void) { return g_probed && g_xeg_reflection; }
bool ohos_rt_xeg_rtgi(void) { return g_probed && g_xeg_rtgi; }

// The renderer (ohos_rt_render.c) decides the real state: requested + hardware gate + successful init.
// Gating on the live requested flag makes the in-game RayTrace switch take effect on the very next frame.
bool ohos_rt_effective(void) { return ohos_rt_requested() && g_effective; }
bool ohos_rt_ao_available(void) { return ohos_rt_effective() && g_mask_ready; }
bool ohos_rt_mask_ready(void) { return ohos_rt_effective() && g_mask_ready; }

void ohos_rt_set_effective(bool on, const char *status) {
    if (on && g_fail[0]) on = false;  // a runtime failure is sticky for this session (safe fallback)
    g_effective = on;
    if (status && *status) {
        snprintf(g_status, sizeof g_status, "%s", status);
        if (!on) snprintf(g_fail, sizeof g_fail, "%s", status);
    }
    if (!on) g_mask_ready = false;
}

void ohos_rt_set_mask_ready(bool ready) { g_mask_ready = ready; }

static void rappend(char *out, size_t cap, size_t *off, const char *fmt, ...) {
    if (!out || !off || *off >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n > 0) *off += (size_t)n < cap - *off ? (size_t)n : cap - *off - 1;
}

void ohos_rt_append_report(char *out, size_t cap, size_t *off) {
    if (!out || !off) return;
    load_config();
    const char *rt_status = g_fail[0] ? g_fail : g_status;
    bool requested = ohos_rt_requested();
    bool eff = requested && g_effective && !g_fail[0];
    rappend(out, cap, off, "raytracing_requested=%d\n", requested ? 1 : 0);
    rappend(out, cap, off, "hw_rt_vk=%d\n", (g_probed && g_hw_vk_rt) ? 1 : 0);
    rappend(out, cap, off, "rt_supported=%d\n", ohos_rt_hw_supported() ? 1 : 0);
    rappend(out, cap, off, "rt_mode_requested=%s\n", ohos_rt_mode_name(g_mode));
    rappend(out, cap, off, "rt_ao_strength=%d\n", g_ao_strength);
    rappend(out, cap, off, "rt_shadow_strength=%d\n", g_shadow_strength);
    rappend(out, cap, off, "rt_reflection_strength=%d\n", g_reflection_strength);
    rappend(out, cap, off, "rt_wetness=%d wet_ids=%d\n", g_wetness, g_wet_count);
    rappend(out, cap, off, "rt_water_material=%d\n", g_water_material);
    rappend(out, cap, off, "rt_temporal_blend=%.2f\n", (double)g_temporal_blend);
    rappend(out, cap, off, "rt_shadow_tmax=%.0f\n", (double)g_shadow_tmax);
    rappend(out, cap, off, "rt_shadow_cull=%.0f\n", (double)g_shadow_cull);
    rappend(out, cap, off, "rt_xeg_rt_shadow_ao=%d\n", g_xeg_shadow_ao ? 1 : 0);
    rappend(out, cap, off, "rt_xeg_rt_reflection=%d\n", g_xeg_reflection ? 1 : 0);
    rappend(out, cap, off, "rt_xeg_rtgi=%d\n", g_xeg_rtgi ? 1 : 0);
    rappend(out, cap, off, "rt_effective=%d\n", eff ? 1 : 0);
    rappend(out, cap, off, "rt_status=%s\n", rt_status);
    rappend(out, cap, off, "rt_render_path=%s\n", eff ? "maxwell-capture/gbuffer -> blas/tlas -> xeg-rtao+rt-shadow -> post-composite" : "off");
}