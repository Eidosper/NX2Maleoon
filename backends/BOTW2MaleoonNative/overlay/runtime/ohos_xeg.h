// BOTWRecomp OHOS: diagnostic probe of XEngine (libxengine.so) capabilities on the current GPU.
// Stage-3 features (XEngine spatial / neural upscale, RT reflection / shadow-AO / RTGI) will read this status
// before exposing their toggles. This probe only writes cache/xeg-caps.txt and a log line; it never changes rendering.
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void ohos_xeg_probe(void *vk_physical_device);

// Set by ohos_xeg_probe() when HMS_XEG_EnumerateDeviceExtensionProperties() reported XEG_spatial_upscale.
bool ohos_xeg_has_spatial_upscale(void);
// True when HMS_XEG_EnumerateDeviceExtensionProperties() reported XEG_adaptive_vrs.
bool ohos_xeg_has_adaptive_vrs(void);

// True only when Vulkan reported all three ray-tracing extensions AND their feature bits are enabled
// (VK_KHR_ray_query + VK_KHR_acceleration_structure + VK_KHR_ray_tracing_pipeline).
bool ohos_xeg_hw_rt_support(void);
// Any XEngine RT extension advertised (XEG_rt_reflection / XEG_rt_shadow_ao / XEG_rtgi).
bool ohos_xeg_rt_extensions(void);
// Per-effect XEngine RT extensions (RT-P0 gating: each effect is gated on its own extension).
bool ohos_xeg_has_rt_shadow_ao(void);
bool ohos_xeg_has_rt_reflection(void);
bool ohos_xeg_has_rtgi(void);
// True only when libframegeneration.so, all 7 HMS_FG_* symbols and HMS_FG_IsFrameGenerationSupported(1) are present.
bool ohos_xeg_fg_support(void);

#ifdef __cplusplus
}
#endif