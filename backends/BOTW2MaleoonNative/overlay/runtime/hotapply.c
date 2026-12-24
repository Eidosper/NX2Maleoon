// OHOS runtime hot-apply: the in-game settings page can apply most video/render/audio options without restarting the
// game. ArkTS saves botwrecompandroid.ini + botwrecomp_launcher.ini and calls the NAPI hotApplySettings(), which calls
// ohos_hot_apply_settings() here. Only fields the runtime reads every frame (or via a safe reload hook) are touched;
// startup-only options stay marked "需要重启游戏" in SettingsModel.ets.
#include <SDL3/SDL.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "settings.h"
#include "rt.h"
#include "ohos_hdr.h"
#include "ohos_rt.h"

extern void ohos_output_scale_reload(void);

static bool ini_get(const char *ini, const char *key, char *out, size_t cap) {
    FILE *f = fopen(ini, "r");
    if (!f) return false;
    bool found = false;
    char line[1200];
    while (fgets(line, sizeof line, f)) {
        char k[64] = {0}, v[1024] = {0};
        if (sscanf(line, " %63[^= ] = %1023[^\r\n]", k, v) < 2) continue;
        if (strcmp(k, key) != 0) continue;
        char *e = v + strlen(v);
        while (e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) --e;
        *e = '\0';
        snprintf(out, cap, "%s", v);
        found = true;
        break;
    }
    fclose(f);
    return found;
}

static void ini_path(char *out, size_t cap, const char *name) {
    const char *root = getenv("LARECOMP_DATA_ROOT");
    if (root && *root) snprintf(out, cap, "%s/%s", root, name);
    else snprintf(out, cap, "%s", name);
}

static int fps_mode_of(const char *v) {
    if (strcmp(v, "30") == 0) return 1;
    if (strcmp(v, "60") == 0) return 2;
    if (strcmp(v, "20") == 0) return 3;
    if (strcmp(v, "45") == 0) return 4;
    if (strcmp(v, "120") == 0) return 5;
    return 0;
}

static bool bool_of(const char *v) { return atoi(v) != 0; }

static bool truthy_of(const char *v) {
    return !strcasecmp(v, "1") || !strcasecmp(v, "on") || !strcasecmp(v, "true") || !strcasecmp(v, "yes");
}

// Returns the number of runtime settings actually changed. Safe to call before the runtime is running (it just
// updates the globals; the next start rereads the same files anyway).
int ohos_hot_apply_settings(void) {
    char ini[1200], launch[1200], v[1024];
    ini_path(ini, sizeof ini, "botwrecompandroid.ini");
    ini_path(launch, sizeof launch, "botwrecomp_launcher.ini");
    int applied = 0;

    // Video / runtime: frame rate target
    if (ini_get(ini, "frame_rate", v, sizeof v)) {
        int mode = fps_mode_of(v);
        if (g_settings.fps_mode != mode) {
            g_settings.fps_mode = mode;
            LOG("[hotapply] frame_rate = %s (fps_mode %d)\n", v, mode);
            applied++;
        }
        setenv("BOTWRECOMP_EXPECTED_FPS", v, 1);
        // Environment variables outrank SDL_HINT_NORMAL, so use OVERRIDE: it replaces the startup env value and runs our
        // SDL_AddHintCallback listener (SDL_openharmony.c), re-sending the expected frame-rate range to ArkUI.
        if (!SDL_SetHintWithPriority("BOTWRECOMP_EXPECTED_FPS", v, SDL_HINT_OVERRIDE))
            LOG("[hotapply] SDL_SetHintWithPriority(BOTWRECOMP_EXPECTED_FPS=%s) failed: %s\n", v, SDL_GetError());
    }

    // Color post pass (read every frame in vulkan/exec.c)
    if (ini_get(ini, "color_saturation", v, sizeof v)) g_settings.color_saturation = (float)atof(v), applied++;
    if (ini_get(ini, "color_contrast", v, sizeof v)) g_settings.color_contrast = (float)atof(v), applied++;
    if (ini_get(ini, "color_brightness", v, sizeof v)) g_settings.color_brightness = (float)atof(v), applied++;

    // Performance overlay (ui/menu.mm + ui/perf_overlay.mm read these every frame)
    if (ini_get(ini, "show_fps", v, sizeof v)) g_settings.show_fps = bool_of(v), applied++;
    if (ini_get(ini, "overlay", v, sizeof v)) {
        g_settings.overlay_style = strcmp(v, "compact") == 0 ? 1 : strcmp(v, "fps") == 0 ? 2 : 0;
        applied++;
    }
    if (ini_get(ini, "overlay_auto_transparent", v, sizeof v)) {
        g_settings.overlay_auto_transparent = bool_of(v);
        applied++;
    }
    // Pipeline prewarm (vulkan/exec.c prewarm_enabled() reads g_settings.pipe_prewarm live)
    if (ini_get(ini, "pipe_prewarm", v, sizeof v)) {
        g_settings.pipe_prewarm = bool_of(v);
        applied++;
    }
    if (ini_get(ini, "pipe_prewarm_max", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 64 && n <= 18432) {
            g_settings.pipe_prewarm_max = n;
            applied++;
        }
    }

    // Render toggles (vulkan/exec.c reads these while building each frame's draw list)
    if (ini_get(ini, "shadows", v, sizeof v)) g_settings.shadows = bool_of(v), applied++;
    if (ini_get(ini, "bloom", v, sizeof v)) g_settings.bloom = bool_of(v), applied++;
    if (ini_get(ini, "depth_of_field", v, sizeof v)) g_settings.depth_of_field = bool_of(v), applied++;
    if (ini_get(ini, "ambient_occlusion", v, sizeof v)) g_settings.ambient_occlusion = bool_of(v), applied++;
    if (ini_get(ini, "local_lights", v, sizeof v)) g_settings.local_lights = bool_of(v), applied++;
    if (ini_get(ini, "light_shafts", v, sizeof v)) g_settings.light_shafts = bool_of(v), applied++;

    // Upscaler / AA / scaling filter / aspect / cutscene unlock (read per frame)
    if (ini_get(ini, "upscaler", v, sizeof v)) {
        g_settings.upscaler = strcmp(v, "fsr1") == 0 ? UPSCALE_FSR1 :
                              strcmp(v, "sgsr1") == 0 ? UPSCALE_SGSR1 :
                              strcmp(v, "harmony") == 0 ? UPSCALE_HARMONY : UPSCALE_BILINEAR;
        applied++;
    }
    if (ini_get(ini, "sharpness", v, sizeof v)) {
        float s = (float)atof(v);
        g_settings.sharpness = fminf(fmaxf(s, 0.0f), 1.0f);
        applied++;
    }
    if (ini_get(ini, "lut", v, sizeof v)) {
        g_settings.lut_enabled = strcmp(v, "on") == 0 || strcmp(v, "1") == 0 || strcmp(v, "true") == 0;
        applied++;
    }
    if (ini_get(ini, "lut_strength", v, sizeof v)) {
        g_settings.lut_strength = fminf(fmaxf((float)atof(v), 0.0f), 1.0f);
        applied++;
    }
    if (ini_get(ini, "antialias", v, sizeof v)) {
        g_settings.antialias = strcmp(v, "smaa") == 0 ? AA_SMAA : strcmp(v, "fxaa") == 0 ? AA_FXAA : AA_OFF;
        applied++;
    }
    if (ini_get(ini, "scaling_filter", v, sizeof v)) {
        g_settings.scale_filter = strcmp(v, "nearest") == 0 ? SCALE_FILTER_NEAREST :
                                  strcmp(v, "bicubic") == 0 ? SCALE_FILTER_BICUBIC :
                                  strcmp(v, "fsr1") == 0 ? SCALE_FILTER_FSR1 : SCALE_FILTER_BILINEAR;
        applied++;
    }
    if (ini_get(ini, "aspect", v, sizeof v)) {
        // "expand" (OHOS 扩大视野) and legacy "unlocked" both map to the runtime's widescreen expansion hooks;
        // the layout camera locks its aspect at boot, so the launcher marks this option "需要重启游戏".
        g_settings.aspect = strcmp(v, "original") == 0 ? ASPECT_ORIGINAL : ASPECT_UNLOCKED;
        applied++;
    }
    if (ini_get(ini, "cutscenes_60", v, sizeof v)) g_settings.event_fps_unlock = bool_of(v), applied++;

    // Audio / controller (input.c, audio.c read these every frame/sample)
    if (ini_get(ini, "volume", v, sizeof v)) g_settings.volume = (float)atof(v), applied++;
    if (ini_get(ini, "vibration", v, sizeof v)) g_settings.vibration = atoi(v), applied++;
    if (ini_get(ini, "vibration_phone", v, sizeof v)) g_settings.vibration_phone = bool_of(v), applied++;
    if (ini_get(ini, "motion", v, sizeof v)) g_settings.motion = bool_of(v), applied++;
    if (ini_get(ini, "stick_deadzone", v, sizeof v)) {
        float dz = (float)atof(v);
        g_settings.stick_deadzone = fminf(fmaxf(dz, 0.0f), 0.4f);
        applied++;
    }

    // Ray tracing live switch: turning RT OFF takes effect immediately on the next frame (all RT hooks are gated on
    // ohos_rt_requested / ohos_rt_effective now). Turning RT ON in a running session still prefers a restart so the
    // RT pipeline-seed namespace (pipeline-*-rt) is selected at startup; the launcher's RayTrace card does that.
    if (!getenv("BOTW_RAYTRACING") && ini_get(launch, "raytracing", v, sizeof v)) {
        bool want = truthy_of(v);
        bool cur = ohos_rt_requested();
        if (!want && cur) {
            ohos_rt_set_requested(false);
            LOG("[hotapply] raytracing = off (live disable; RT passes stop next frame)\n");
            applied++;
        } else if (want && !cur) {
            LOG("[hotapply] raytracing = on requested; needs \"apply and restart\" to rebuild RT pipelines/seed namespace\n");
        }
    }

    // Resolution / dynamic resolution / output: reread botwrecomp_launcher.ini on the render thread next frame.
    // Always request the reload: the ArkTS page may only be changing a resolution field.
    ohos_output_scale_reload();
    // HDR brightness curve (hdr_curve / hdr_gamma / hdr_highlight) is read per frame as present push constants,
    // so tuning applies live; hdr_white / hdr_peak still need a restart because swapchain metadata is static.
    ohos_hdr_reload_tuning(launch);
    LOG("[hotapply] runtime settings applied (%d fields) with output-scale reload\n", applied);
    return applied;
}