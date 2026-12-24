// BOTWRecomp OHOS: XEngine Kit GPU spatial upscaler (experimental, opt-in via Video > Upscaler > HarmonyOS).
// The runtime keeps its existing FSR1 / SGSR1 path as a safe fallback if libxengine.so or XEG_spatial_upscale is absent.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// True only after ohos_xeg_probe() observed XEG_spatial_upscale from HMS_XEG_EnumerateDeviceExtensionProperties().
bool ohos_xeg_has_spatial_upscale(void);

// Record one XEngine spatial upscale: src (iw x ih) -> dst (ow x oh) on command buffer `cb`.
// vk_dev/cb/src/dst are opaque pointers so callers do not need to expose Vulkan headers here.
// Returns false if XEngine is unavailable / creation failed; caller must then fall back to SGSR1 or skip upscaling.
// On success the caller still owns the images; the output image is written in VK_IMAGE_LAYOUT_GENERAL.
bool ohos_xeg_spatial_upscale(void *vk_dev, void *cb, void *src_view, void *dst_view,
                              uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh,
                              int vk_format, float sharpness);

#ifdef __cplusplus
}
#endif