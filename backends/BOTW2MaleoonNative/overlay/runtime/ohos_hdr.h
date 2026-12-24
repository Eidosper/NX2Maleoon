// BOTWRecomp OHOS: HDR10 / HDR Vivid output state and detection.
// Loaded once before Vulkan device/swapchain creation from botwrecomp_launcher.ini.
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OHOS_HDR_MODE_OFF = 0,
    OHOS_HDR_MODE_HDR10 = 1,
    OHOS_HDR_MODE_VIVID = 2,
};

// SDR -> HDR brightness curve presets (see ohos_hdr.c / stage_ohos_runtime.py present.frag).
enum {
    OHOS_HDR_CURVE_REFERENCE = 0,  // legacy: paper white only, max = white_nits
    OHOS_HDR_CURVE_NATURAL = 1,    // BT.2446 Method B style: OOTF gamma + soft highlight expansion (default)
    OHOS_HDR_CURVE_VIVID = 2,      // stronger highlight expansion
    OHOS_HDR_CURVE_CUSTOM = 3,     // user gamma/highlight values
};

void ohos_hdr_load(void);

int ohos_hdr_requested_mode(void);
int ohos_hdr_active_mode(void);
bool ohos_hdr_should_encode(void);
int ohos_hdr_white_nits(void);
int ohos_hdr_peak_nits(void);

// Per-frame push-constant tuning: out = { curve_active (0/1), gamma, highlight_gain, knee }.
void ohos_hdr_get_tune(float out[4]);
// Effective content peak after clamping highlight_gain to hdr_peak / hdr_white.
int ohos_hdr_content_max_nits(void);
// Live-reload the brightness keys (hdr_white / hdr_peak / hdr_curve / hdr_gamma / hdr_highlight) from launcher.ini.
// hdr_white is read per frame by the present shader; hdr_peak/content MaxCLL/static metadata are re-sent on the render
// thread via ohos_hdr_poll_live_metadata(). Only the HDR mode switch (hdr = off/hdr10/vivid) still needs a restart
// because the swapchain format/color space and device extensions are fixed at swapchain creation.
void ohos_hdr_reload_tuning(const char *ini);
// Called once per frame (vk_frame_end) on the render thread; no-op unless a live tuning change is pending.
void ohos_hdr_poll_live_metadata(void);

bool ohos_hdr_is_10bit_format(int vk_format);
const char *ohos_hdr_format_name(int vk_format);
const char *ohos_hdr_colorspace_name(int vk_colorspace);

// Called after device extension probing and before device creation.
void ohos_hdr_set_device_caps(bool hdr_metadata_ext, bool vivid_ext, bool vivid_feature);

// Called right after vkCreateSwapchainKHR. Applies VkHdrMetadataEXT and OHNativeWindow color space/static metadata,
// then decides whether HDR output is really active (10-bit + PQ + metadata). Never blocks SDR fallback.
void ohos_hdr_apply_swapchain(void *vk_device, void *vk_swapchain, void *oh_native_window,
                              int vk_format, int vk_colorspace);

// Per-frame video playback probe (HLE movie player state). Logs transitions and feeds the overlay.
void ohos_hdr_refresh_video(bool playing);
bool ohos_hdr_video_playing(void);
bool ohos_hdr_video_hdr_ok(void);

// Strings for the performance overlay (ASCII only, to fit the existing overlay font).
const char *ohos_hdr_detail(void);
const char *ohos_hdr_short(void);

#ifdef __cplusplus
}
#endif