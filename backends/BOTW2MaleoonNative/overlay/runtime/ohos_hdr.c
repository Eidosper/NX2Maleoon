// BOTWRecomp OHOS: HDR10 / HDR Vivid output state, detection and metadata.
#include "ohos_hdr.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#if defined(__OHOS__)
#include <SDL3/SDL.h>
#include <volk.h>
#include <native_buffer/buffer_common.h>
#include <native_window/external_window.h>
#endif

static bool g_loaded;
static int g_req = OHOS_HDR_MODE_OFF;
static int g_active = OHOS_HDR_MODE_OFF;
static int g_white_nits = 203;
static int g_peak_nits = 1000;
// Brightness curve tuning (BT.2446 Method B inspired; see stage_ohos_runtime.py present.frag). The gamma is an OOTF
// middle-tone adjustment after sRGB linearisation; highlight_gain is the linear display-light multiplier at SDR white
// (2.30 -> ~467 nit highlights at 203 nit paper white); the shoulder knee starts at 60% linear luminance (~80% SDR signal).
static int g_curve = OHOS_HDR_CURVE_NATURAL;
static float g_gamma = 1.10f;
static float g_highlight = 2.30f;
static float g_knee = 0.60f;
static int g_display_mask;      // bit0 HDR10, bit1 Vivid, bit2 HLG, bit3 AIHDR (ArkTS display.hdrFormats)
static int g_display_nits;

static bool g_ext_metadata;
static bool g_ext_vivid;
static bool g_feat_vivid;

static bool g_applied;
static bool g_surface_pq;
static bool g_native_cs_ok;
static bool g_native_meta_ok;
static bool g_native_vivid_meta;
static bool g_vk_meta_ok;
static bool g_vivid_downgraded;
static int g_fmt;
static int g_cs;
static char g_reason[64];
// Saved swapchain objects so brightness / metadata (hdr_white, hdr_peak, curve) can be re-applied live without a
// restart. g_meta_dirty is set from the settings (NAPI) thread and consumed on the render thread in vk_frame_end.
static void *g_saved_vk_device;
static void *g_saved_vk_swapchain;
static void *g_saved_nw;
static volatile int g_meta_dirty;

static char g_detail_base[176];
static char g_detail_buf[224];
static char g_short[12];

static bool g_video_playing;
static bool g_video_ok;

static bool ini_get(const char *ini, const char *key, char *out, size_t cap) {
    FILE *f = fopen(ini, "r");
    if (!f) return false;
    bool found = false;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char k[64] = {0}, v[448] = {0};
        if (sscanf(line, " %63[^= ] = %447[^\r\n]", k, v) < 2) continue;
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

static const char *req_name(int mode) {
    return mode == OHOS_HDR_MODE_HDR10 ? "HDR10" : mode == OHOS_HDR_MODE_VIVID ? "HDR Vivid" : "off";
}

static const char *curve_name(int curve) {
    switch (curve) {
        case OHOS_HDR_CURVE_REFERENCE: return "reference";
        case OHOS_HDR_CURVE_VIVID: return "vivid";
        case OHOS_HDR_CURVE_CUSTOM: return "custom";
        default: return "natural";
    }
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static bool parse_tuning(const char *ini, int *curve, float *gamma, float *highlight, bool log) {
    char v[128] = {0};
    int nc = g_curve;
    float ng = g_gamma, nh = g_highlight;
    int nw = g_white_nits, np = g_peak_nits;
    if (ini_get(ini, "hdr_curve", v, sizeof v)) {
        if (strcasecmp(v, "reference") == 0) nc = OHOS_HDR_CURVE_REFERENCE;
        else if (strcasecmp(v, "vivid") == 0) nc = OHOS_HDR_CURVE_VIVID;
        else if (strcasecmp(v, "custom") == 0) nc = OHOS_HDR_CURVE_CUSTOM;
        else nc = OHOS_HDR_CURVE_NATURAL;
    }
    if (ini_get(ini, "hdr_gamma", v, sizeof v)) {
        float f = (float)atof(v);
        if (f > 0.0f) ng = clampf(f, 0.85f, 1.30f);
    }
    if (ini_get(ini, "hdr_highlight", v, sizeof v)) {
        float f = (float)atof(v);
        // Highlight gain up to 40x so a 203-nit paper white with an 8000-nit panel peak (HDR phones, 10% window) can
        // actually be driven; effective_highlight_gain() still caps it at hdr_peak / hdr_white.
        if (f > 0.0f) nh = clampf(f, 1.0f, 40.0f);
    }
    if (ini_get(ini, "hdr_white", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 100 && n <= 600) nw = n;
    }
    if (ini_get(ini, "hdr_peak", v, sizeof v)) {
        int n = atoi(v);
        // PQ / HDR10 static metadata ceiling is 10000 nit; 8000 nit (typical phone 10%-window peak) is in range.
        if (n >= 100 && n <= 10000) np = n;
    }
    bool changed = nc != g_curve || fabsf(ng - g_gamma) > 0.0005f || fabsf(nh - g_highlight) > 0.0005f ||
                   nw != g_white_nits || np != g_peak_nits;
    g_curve = nc;
    g_gamma = ng;
    g_highlight = nh;
    g_white_nits = nw;
    g_peak_nits = np;
    if (log || changed)
        LOG("[hdr] curve: mode=%s gamma=%.2f highlight=%.2f knee=%.2f effective_max=%dnit (white=%dnit peak=%dnit)\n",
            curve_name(g_curve), g_gamma, g_highlight, g_knee, ohos_hdr_content_max_nits(), g_white_nits, g_peak_nits);
    if (curve) *curve = g_curve;
    if (gamma) *gamma = g_gamma;
    if (highlight) *highlight = g_highlight;
    return changed;
}

static void panel_label(char *out, size_t cap) {
    if (g_display_mask <= 0) {
        snprintf(out, cap, "-");
        return;
    }
    size_t n = 0;
    out[0] = '\0';
    if (g_display_mask & 1) n += snprintf(out + n, cap - n, "%sH10", n ? "+" : "");
    if (g_display_mask & 2) n += snprintf(out + n, cap - n, "%sVi", n ? "+" : "");
    if (g_display_mask & 4) n += snprintf(out + n, cap - n, "%sHLG", n ? "+" : "");
    if (g_display_mask & 8) n += snprintf(out + n, cap - n, "%sAI", n ? "+" : "");
    if (!n) snprintf(out, cap, "-");
}

static void rebuild_detail(void) {
    char panel[32];
    panel_label(panel, sizeof panel);
    if (g_req == OHOS_HDR_MODE_OFF) {
        snprintf(g_detail_base, sizeof g_detail_base, "HDR OFF (SDR) | panel:%s", panel);
        g_short[0] = '\0';
    } else if (g_active != OHOS_HDR_MODE_OFF) {
        const char *fmt = ohos_hdr_format_name(g_fmt);
        const char *cs = ohos_hdr_colorspace_name(g_cs);
        const char *mode = g_active == OHOS_HDR_MODE_VIVID ? "VIVID" : "HDR10";
        int cmax = ohos_hdr_content_max_nits();
        if (g_vivid_downgraded)
            snprintf(g_detail_base, sizeof g_detail_base, "HDR %s (Vivid n/a) | %s/%s | %dnit/%dmax | panel:%s", mode, fmt, cs,
                     g_white_nits, cmax, panel);
        else
            snprintf(g_detail_base, sizeof g_detail_base, "HDR %s | %s/%s | %dnit/%dmax | panel:%s", mode, fmt, cs, g_white_nits,
                     cmax, panel);
        snprintf(g_short, sizeof g_short, "%s", g_active == OHOS_HDR_MODE_VIVID ? "VIVID" : "HDR10");
    } else {
        const char *mode = g_req == OHOS_HDR_MODE_VIVID ? "VIVID" : "HDR10";
        snprintf(g_detail_base, sizeof g_detail_base, "HDR %s FAILED: %s | panel:%s", mode, g_reason[0] ? g_reason : "?",
                 panel);
        snprintf(g_short, sizeof g_short, "HDR!");
    }
}

void ohos_hdr_load(void) {
    if (g_loaded) return;
    g_loaded = true;
    char path[512];
    const char *root = getenv("LARECOMP_DATA_ROOT");
    if (root && *root) snprintf(path, sizeof path, "%s/botwrecomp_launcher.ini", root);
    else snprintf(path, sizeof path, "botwrecomp_launcher.ini");
    char v[128] = {0};
    const char *he = getenv("LARECOMP_HDR");  // diagnostic override: off / hdr10 / vivid
    if (he && *he) {
        if (strcasecmp(he, "hdr10") == 0) g_req = OHOS_HDR_MODE_HDR10;
        else if (strcasecmp(he, "vivid") == 0) g_req = OHOS_HDR_MODE_VIVID;
        else g_req = OHOS_HDR_MODE_OFF;
        LOG("[hdr] requested override from LARECOMP_HDR=%s\n", he);
    } else if (ini_get(path, "hdr", v, sizeof v)) {
        if (strcasecmp(v, "hdr10") == 0) g_req = OHOS_HDR_MODE_HDR10;
        else if (strcasecmp(v, "vivid") == 0) g_req = OHOS_HDR_MODE_VIVID;
        else g_req = OHOS_HDR_MODE_OFF;
    }
    if (ini_get(path, "hdr_white", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 100 && n <= 600) g_white_nits = n;
    }
    if (ini_get(path, "hdr_peak", v, sizeof v)) {
        int n = atoi(v);
        if (n >= 100 && n <= 10000) g_peak_nits = n;
    }
    if (ini_get(path, "display_hdr_mask", v, sizeof v)) g_display_mask = atoi(v);
    if (ini_get(path, "display_hdr_nits", v, sizeof v)) g_display_nits = atoi(v);
    parse_tuning(path, NULL, NULL, NULL, true);
    LOG("[hdr] config: requested=%s white=%dnit peak=%dnit display_mask=%d display_nits=%d (%s)\n", req_name(g_req),
        g_white_nits, g_peak_nits, g_display_mask, g_display_nits, path);
}

int ohos_hdr_requested_mode(void) { return g_req; }
int ohos_hdr_active_mode(void) { return g_active; }
bool ohos_hdr_should_encode(void) { return g_active != OHOS_HDR_MODE_OFF; }
int ohos_hdr_white_nits(void) { return g_white_nits; }
int ohos_hdr_peak_nits(void) { return g_peak_nits; }

static float effective_highlight_gain(void) {
    if (g_curve == OHOS_HDR_CURVE_REFERENCE) return 1.0f;
    float white = (float)(g_white_nits > 0 ? g_white_nits : 203);
    float cap = (float)g_peak_nits / white;
    if (cap < 0.1f) cap = 0.1f;
    return clampf(g_highlight, 0.1f, cap);
}

int ohos_hdr_content_max_nits(void) {
    int n = (int)lroundf((float)g_white_nits * effective_highlight_gain());
    if (n > g_peak_nits) n = g_peak_nits;
    if (n < 1) n = 1;
    return n;
}

void ohos_hdr_get_tune(float out[4]) {
    if (!out) return;
    bool reference = g_curve == OHOS_HDR_CURVE_REFERENCE;
    out[0] = reference ? 0.0f : 1.0f;
    out[1] = reference ? 1.0f : g_gamma;
    out[2] = effective_highlight_gain();
    out[3] = g_knee;
}

#if defined(__OHOS__)
// Build and push HDR static metadata (both the native window path and VK_EXT_hdr_metadata). Called on the render
// thread from ohos_hdr_poll_live_metadata() so vkSetHdrMetadataEXT is externally synchronised with the swapchain.
static void apply_live_metadata(void) {
    if (!g_applied || g_req == OHOS_HDR_MODE_OFF || g_active == OHOS_HDR_MODE_OFF) return;
    int vk_ok = 0, nw_ok = 0;
    int cmax = ohos_hdr_content_max_nits();
    if (g_saved_nw) {
        OHNativeWindow *nw = (OHNativeWindow *)g_saved_nw;
        OH_NativeBuffer_StaticMetadata smd = {0};
        smd.smpte2086.displayPrimaryRed.x = 0.708f;
        smd.smpte2086.displayPrimaryRed.y = 0.292f;
        smd.smpte2086.displayPrimaryGreen.x = 0.170f;
        smd.smpte2086.displayPrimaryGreen.y = 0.797f;
        smd.smpte2086.displayPrimaryBlue.x = 0.131f;
        smd.smpte2086.displayPrimaryBlue.y = 0.046f;
        smd.smpte2086.whitePoint.x = 0.3127f;
        smd.smpte2086.whitePoint.y = 0.3290f;
        smd.smpte2086.maxLuminance = (float)g_peak_nits;
        smd.smpte2086.minLuminance = 0.0001f;
        smd.cta861.maxContentLightLevel = (float)cmax;
        smd.cta861.maxFrameAverageLightLevel = fminf((float)cmax, (float)g_white_nits * 0.5f);
        int32_t mtype = g_native_vivid_meta ? OH_VIDEO_HDR_VIVID : OH_VIDEO_HDR_HDR10;
        int rc_type = OH_NativeWindow_SetMetadataValue(nw, OH_HDR_METADATA_TYPE, (int32_t)sizeof(mtype), (uint8_t *)&mtype);
        int rc_static =
            OH_NativeWindow_SetMetadataValue(nw, OH_HDR_STATIC_METADATA, (int32_t)sizeof(smd), (uint8_t *)&smd);
        nw_ok = rc_type == 0 && rc_static == 0;
        g_native_meta_ok = g_native_meta_ok || nw_ok;
        LOG("[hdr] live native metadata: type=%d rc_type=%d rc_static=%d\n", (int)mtype, rc_type, rc_static);
    }
    if (g_saved_vk_device && g_saved_vk_swapchain && g_ext_metadata) {
        PFN_vkSetHdrMetadataEXT set_hdr =
            (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr((VkDevice)g_saved_vk_device, "vkSetHdrMetadataEXT");
        if (set_hdr) {
            VkHdrMetadataEXT md;
            memset(&md, 0, sizeof md);
            md.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
            md.displayPrimaryRed.x = 0.708f;
            md.displayPrimaryRed.y = 0.292f;
            md.displayPrimaryGreen.x = 0.170f;
            md.displayPrimaryGreen.y = 0.797f;
            md.displayPrimaryBlue.x = 0.131f;
            md.displayPrimaryBlue.y = 0.046f;
            md.whitePoint.x = 0.3127f;
            md.whitePoint.y = 0.3290f;
            md.minLuminance = 0.0001f;
            md.maxLuminance = (float)g_peak_nits;
            md.maxContentLightLevel = (float)cmax;
            md.maxFrameAverageLightLevel = fminf((float)cmax, (float)g_white_nits * 0.5f);
            VkSwapchainKHR sc = (VkSwapchainKHR)g_saved_vk_swapchain;
            set_hdr((VkDevice)g_saved_vk_device, 1, &sc, &md);
            vk_ok = 1;
            g_vk_meta_ok = true;
        }
    }
    LOG("[hdr] live metadata applied: white=%dnit peak=%dnit content_max=%dnit vk=%d native=%d\n", g_white_nits,
        g_peak_nits, cmax, vk_ok, nw_ok);
}
#endif

void ohos_hdr_reload_tuning(const char *ini) {
    if (!ini || !*ini) return;
    bool changed = parse_tuning(ini, NULL, NULL, NULL, false);
    if (!changed) return;
    rebuild_detail();
    // Mark for the next frame; white_nits itself is read per frame by vk_present_rotate so the brightness curve and
    // paper white change immediately, while the static metadata is re-sent on the render thread at frame end.
    g_meta_dirty = 1;
}

// Per-frame hook (vk_frame_end, render thread): pushes updated static metadata after a live tuning/white/peak change.
void ohos_hdr_poll_live_metadata(void) {
    if (!g_meta_dirty) return;
    g_meta_dirty = 0;
    rebuild_detail();
#if defined(__OHOS__)
    apply_live_metadata();
#endif
}

bool ohos_hdr_is_10bit_format(int vk_format) {
#if defined(__OHOS__)
    return vk_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || vk_format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
           vk_format == VK_FORMAT_A2B10G10R10_SNORM_PACK32 || vk_format == VK_FORMAT_A2R10G10B10_SNORM_PACK32;
#else
    (void)vk_format;
    return false;
#endif
}

const char *ohos_hdr_format_name(int vk_format) {
#if defined(__OHOS__)
    switch (vk_format) {
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10G10R10";
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "A2R10G10B10";
        case VK_FORMAT_A2B10G10R10_SNORM_PACK32: return "A2B10G10R10S";
        case VK_FORMAT_A2R10G10B10_SNORM_PACK32: return "A2R10G10B10S";
        case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8";
        case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8";
        case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
        case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
        case VK_FORMAT_R16G16B16A16_SFLOAT: return "RGBA16F";
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return "B10G11R11";
        default: break;
    }
#endif
    static char buf[24];
    snprintf(buf, sizeof buf, "fmt%x", (unsigned)vk_format);
    return buf;
}

const char *ohos_hdr_colorspace_name(int vk_colorspace) {
#if defined(__OHOS__)
    switch (vk_colorspace) {
        case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: return "SRGB";
        case VK_COLOR_SPACE_HDR10_ST2084_EXT: return "HDR10_PQ";
        case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: return "SRGB_LIN";
        case VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT: return "P3";
        case VK_COLOR_SPACE_HDR10_HLG_EXT: return "HLG";
        case VK_COLOR_SPACE_DOLBYVISION_EXT: return "DV";
        case VK_COLOR_SPACE_PASS_THROUGH_EXT: return "PASS";
        default: break;
    }
#endif
    static char buf[24];
    snprintf(buf, sizeof buf, "cs%x", (unsigned)vk_colorspace);
    return buf;
}

void ohos_hdr_set_device_caps(bool hdr_metadata_ext, bool vivid_ext, bool vivid_feature) {
    g_ext_metadata = hdr_metadata_ext;
    g_ext_vivid = vivid_ext;
    g_feat_vivid = vivid_feature;
}

void ohos_hdr_apply_swapchain(void *vk_device, void *vk_swapchain, void *oh_native_window, int vk_format,
                              int vk_colorspace) {
    g_applied = true;
    g_active = OHOS_HDR_MODE_OFF;
    g_surface_pq = false;
    g_native_cs_ok = false;
    g_native_meta_ok = false;
    g_native_vivid_meta = false;
    g_vk_meta_ok = false;
    g_vivid_downgraded = false;
    g_fmt = vk_format;
    g_cs = vk_colorspace;
    g_reason[0] = '\0';
    g_saved_vk_device = vk_device;
    g_saved_vk_swapchain = vk_swapchain;
    g_saved_nw = oh_native_window;
    g_meta_dirty = 0;

    if (g_req == OHOS_HDR_MODE_OFF) {
        rebuild_detail();
        return;
    }
    bool tenbit = ohos_hdr_is_10bit_format(vk_format);
#if defined(__OHOS__)
    g_surface_pq = vk_colorspace == VK_COLOR_SPACE_HDR10_ST2084_EXT;

    // OHNativeWindow metadata/color space: the OHOS compositor's path (independent from Vulkan's swapchain tags).
    OHNativeWindow *nw = (OHNativeWindow *)oh_native_window;
    int rc_cs = -1, rc_csg = -1;
    if (nw) {
        OH_NativeBuffer_ColorSpace before = OH_COLORSPACE_NONE;
        (void)OH_NativeWindow_GetColorSpace(nw, &before);
        rc_cs = OH_NativeWindow_SetColorSpace(nw, OH_COLORSPACE_BT2020_PQ_FULL);
        OH_NativeBuffer_ColorSpace after = OH_COLORSPACE_NONE;
        rc_csg = OH_NativeWindow_GetColorSpace(nw, &after);
        if (rc_cs == 0 && rc_csg == 0 &&
            (after == OH_COLORSPACE_BT2020_PQ_FULL || after == OH_COLORSPACE_BT2020_PQ_LIMIT ||
             after == OH_COLORSPACE_DISPLAY_BT2020_PQ))
            g_native_cs_ok = true;
        LOG("[hdr] native window colorSpace: before=%d set_rc=%d readback_rc=%d after=%d -> %s\n", (int)before, rc_cs, rc_csg,
            (int)after, g_native_cs_ok ? "PQ_OK" : "no_pq");

        OH_NativeBuffer_StaticMetadata smd = {0};
        smd.smpte2086.displayPrimaryRed.x = 0.708f;
        smd.smpte2086.displayPrimaryRed.y = 0.292f;
        smd.smpte2086.displayPrimaryGreen.x = 0.170f;
        smd.smpte2086.displayPrimaryGreen.y = 0.797f;
        smd.smpte2086.displayPrimaryBlue.x = 0.131f;
        smd.smpte2086.displayPrimaryBlue.y = 0.046f;
        smd.smpte2086.whitePoint.x = 0.3127f;
        smd.smpte2086.whitePoint.y = 0.3290f;
        smd.smpte2086.maxLuminance = (float)g_peak_nits;
        smd.smpte2086.minLuminance = 0.0001f;
        int cmax = ohos_hdr_content_max_nits();
        smd.cta861.maxContentLightLevel = (float)cmax;
        smd.cta861.maxFrameAverageLightLevel = fminf((float)cmax, (float)g_white_nits * 0.5f);

        // Prefer native Vivid metadata when Vivid is requested and the panel advertises it (or capability is unknown).
        bool panel_vivid = (g_display_mask & 2) != 0 || g_display_mask == 0;
        int32_t mtype = (g_req == OHOS_HDR_MODE_VIVID && panel_vivid) ? OH_VIDEO_HDR_VIVID : OH_VIDEO_HDR_HDR10;
        int rc_type = OH_NativeWindow_SetMetadataValue(nw, OH_HDR_METADATA_TYPE, (int32_t)sizeof(mtype), (uint8_t *)&mtype);
        int rc_static =
            OH_NativeWindow_SetMetadataValue(nw, OH_HDR_STATIC_METADATA, (int32_t)sizeof(smd), (uint8_t *)&smd);
        g_native_meta_ok = rc_type == 0 && rc_static == 0;
        g_native_vivid_meta = g_native_meta_ok && mtype == OH_VIDEO_HDR_VIVID;
        LOG("[hdr] native window metadata: type=%d rc_type=%d rc_static=%d -> %s\n", (int)mtype, rc_type, rc_static,
            g_native_meta_ok ? "ok" : "failed");
    } else {
        LOG("[hdr] native window pointer unavailable; relying on Vulkan swapchain colorSpace/metadata\n");
    }

    // Vulkan HDR static metadata (VK_EXT_hdr_metadata). Vivid dynamic metadata is not generated by this SDR game;
    // Vivid is requested through the OHOS native metadata type above (and the VK_HUAWEI feature when present).
    PFN_vkSetHdrMetadataEXT set_hdr = NULL;
    if (g_ext_metadata && vk_device)
        set_hdr = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr((VkDevice)vk_device, "vkSetHdrMetadataEXT");
    if (set_hdr && vk_swapchain) {
        VkHdrMetadataEXT md;
        memset(&md, 0, sizeof md);
        md.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
        md.displayPrimaryRed.x = 0.708f;
        md.displayPrimaryRed.y = 0.292f;
        md.displayPrimaryGreen.x = 0.170f;
        md.displayPrimaryGreen.y = 0.797f;
        md.displayPrimaryBlue.x = 0.131f;
        md.displayPrimaryBlue.y = 0.046f;
        md.whitePoint.x = 0.3127f;
        md.whitePoint.y = 0.3290f;
        md.minLuminance = 0.0001f;
        md.maxLuminance = (float)g_peak_nits;
        int cmax = ohos_hdr_content_max_nits();
        md.maxContentLightLevel = (float)cmax;
        md.maxFrameAverageLightLevel = fminf((float)cmax, (float)g_white_nits * 0.5f);
        VkSwapchainKHR sc = (VkSwapchainKHR)vk_swapchain;
        set_hdr((VkDevice)vk_device, 1, &sc, &md);
        g_vk_meta_ok = true;
    }
    LOG("[hdr] vulkan metadata: ext=%d pfn=%d applied=%d; vivid ext=%d feature=%d\n", g_ext_metadata ? 1 : 0,
        set_hdr ? 1 : 0, g_vk_meta_ok ? 1 : 0, g_ext_vivid ? 1 : 0, g_feat_vivid ? 1 : 0);
#else
    g_surface_pq = false;
#endif

    bool pq_ok = g_surface_pq || g_native_cs_ok;
    bool meta_ok = g_vk_meta_ok || g_native_meta_ok;
    if (!tenbit) snprintf(g_reason, sizeof g_reason, "no 10-bit format");
    else if (!pq_ok) snprintf(g_reason, sizeof g_reason, "no PQ colorSpace");
    else if (!meta_ok) snprintf(g_reason, sizeof g_reason, "no HDR metadata");

    if (tenbit && pq_ok && meta_ok) {
        if (g_req == OHOS_HDR_MODE_HDR10) {
            g_active = OHOS_HDR_MODE_HDR10;
        } else {
            bool panel_vivid = (g_display_mask & 2) != 0 || g_display_mask == 0;
            bool vivid_ok = panel_vivid && ((g_ext_vivid && g_feat_vivid) || g_native_vivid_meta);
            if (vivid_ok) g_active = OHOS_HDR_MODE_VIVID;
            else {
                g_active = OHOS_HDR_MODE_HDR10;
                g_vivid_downgraded = true;
            }
        }
    }
    rebuild_detail();

    const char *fmt = ohos_hdr_format_name(vk_format);
    const char *cs = ohos_hdr_colorspace_name(vk_colorspace);
    const char *an = g_active == OHOS_HDR_MODE_VIVID ? "VIVID" : g_active == OHOS_HDR_MODE_HDR10 ? "HDR10" : "SDR(fallback)";
    LOG("[hdr] swapchain: fmt=%#x (%s) cs=%#x (%s) surface_pq=%d native_cs=%d native_meta=%d vk_meta=%d -> active=%s%s%s%s "
        "white=%d peak=%d\n",
        (unsigned)vk_format, fmt, (unsigned)vk_colorspace, cs, g_surface_pq ? 1 : 0, g_native_cs_ok ? 1 : 0,
        g_native_meta_ok ? 1 : 0, g_vk_meta_ok ? 1 : 0, an, g_vivid_downgraded ? " (Vivid n/a, HDR10)" : "",
        g_reason[0] ? " reason=" : "", g_reason, g_white_nits, g_peak_nits);
}

const char *ohos_hdr_detail(void) {
    if (!g_applied && !g_loaded) ohos_hdr_load();
    if (g_video_playing) {
        snprintf(g_detail_buf, sizeof g_detail_buf, "%s | VID HDR:%s", g_detail_base, g_video_ok ? "ON" : "NO");
        return g_detail_buf;
    }
    return g_detail_base;
}

const char *ohos_hdr_short(void) { return g_short; }

void ohos_hdr_refresh_video(bool playing) {
    if (playing == g_video_playing) return;
    g_video_playing = playing;
    g_video_ok = ohos_hdr_should_encode();
    if (playing) {
        LOG("[hdr] video check: movie playback start; source=SDR(VP9) hdr_active=%d output=%s -> video HDR %s\n",
            g_active, g_active == OHOS_HDR_MODE_VIVID ? "HDR Vivid" : g_active == OHOS_HDR_MODE_HDR10 ? "HDR10" : "SDR",
            g_video_ok ? "ON (frames go through BT.2020/PQ output)" : "NO (HDR inactive, SDR output)");
    } else {
        LOG("[hdr] video check: movie playback end\n");
    }
}

bool ohos_hdr_video_playing(void) { return g_video_playing; }
bool ohos_hdr_video_hdr_ok(void) { return g_video_ok; }