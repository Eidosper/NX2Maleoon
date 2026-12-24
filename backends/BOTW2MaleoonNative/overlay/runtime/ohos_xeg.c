// BOTWRecomp OHOS: XEngine / ray-tracing capability probe (diagnostic only, no rendering change).
#include "ohos_xeg.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "rt.h"
#include "ohos_rt.h"

#if defined(__OHOS__)
#include <dlfcn.h>
#include <volk.h>

#define XEG_CAPS_PATH "cache/xeg-caps.txt"
#define XEG_CAPS_TMP  "cache/xeg-caps.txt.tmp"
#define XEG_NAME_CAP 256

typedef struct {
    char extensionName[XEG_NAME_CAP];
    uint32_t version;
} OhosXegExtensionProperties;

typedef VkResult (VKAPI_PTR *PFN_OhosXegEnumerate)(VkPhysicalDevice, uint32_t*, OhosXegExtensionProperties*);

static bool g_xeg_probed;
static bool g_xeg_has_spatial;
static bool g_xeg_has_adaptive_vrs;
static bool g_hw_rt_vk;
static bool g_xeg_rt_any;
static bool g_xeg_rt_shadow_ao;
static bool g_xeg_rt_reflection;
static bool g_xeg_rtgi;
static bool g_fg_supported;
static void *g_xeg_lib;

bool ohos_xeg_has_spatial_upscale(void) { return g_xeg_probed && g_xeg_has_spatial; }
bool ohos_xeg_has_adaptive_vrs(void) { return g_xeg_probed && g_xeg_has_adaptive_vrs; }
bool ohos_xeg_hw_rt_support(void) { return g_xeg_probed && g_hw_rt_vk; }
bool ohos_xeg_rt_extensions(void) { return g_xeg_probed && g_xeg_rt_any; }
bool ohos_xeg_has_rt_shadow_ao(void) { return g_xeg_probed && g_xeg_rt_shadow_ao; }
bool ohos_xeg_has_rt_reflection(void) { return g_xeg_probed && g_xeg_rt_reflection; }
bool ohos_xeg_has_rtgi(void) { return g_xeg_probed && g_xeg_rtgi; }
bool ohos_xeg_fg_support(void) { return g_xeg_probed && g_fg_supported; }

static bool has_name(const char *const *names, uint32_t n, const char *want) {
    for (uint32_t i = 0; i < n; i++)
        if (names[i] && strcmp(names[i], want) == 0) return true;
    return false;
}

static void appendf(char *out, size_t cap, size_t *off, const char *fmt, ...) {
    if (*off >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n > 0) *off += (size_t)n < cap - *off ? (size_t)n : cap - *off - 1;
}

void ohos_xeg_probe(void *vk_physical_device) {
    if (g_xeg_probed) return;
    g_xeg_probed = true;
    VkPhysicalDevice phys = (VkPhysicalDevice)vk_physical_device;

    char out[4096];
    size_t off = 0;
    memset(out, 0, sizeof out);

    // Vulkan device extensions and ray-tracing feature bits (driver truth, separate from XEngine wrappers).
    uint32_t ne = 0;
    const char *ext_names[256];
    char ext_store[256][64];
    uint32_t ext_n = 0;
    VkResult vk_ext_res = VK_INCOMPLETE;
    if (phys && vkEnumerateDeviceExtensionProperties) {
        vk_ext_res = vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, NULL);
        if (vk_ext_res == VK_SUCCESS && ne > 0) {
            VkExtensionProperties *ep = calloc(ne, sizeof *ep);
            if (ep) {
                if (vkEnumerateDeviceExtensionProperties(phys, NULL, &ne, ep) == VK_SUCCESS) {
                    for (uint32_t i = 0; i < ne && ext_n < sizeof ext_names / sizeof *ext_names; i++) {
                        snprintf(ext_store[ext_n], sizeof ext_store[i], "%s", ep[i].extensionName);
                        ext_names[ext_n++] = ext_store[i];
                    }
                }
                free(ep);
            }
        }
    }
    bool vk_rq = has_name(ext_names, ext_n, "VK_KHR_ray_query");
    bool vk_as = has_name(ext_names, ext_n, "VK_KHR_acceleration_structure");
    bool vk_rtp = has_name(ext_names, ext_n, "VK_KHR_ray_tracing_pipeline");
    bool vk_sr = has_name(ext_names, ext_n, "VK_EXT_super_resolution");
    bool vk_fsr = has_name(ext_names, ext_n, "VK_KHR_fragment_shading_rate");

    int f_rq = -1, f_as = -1, f_rtp = -1, f_vrs_pipe = -1, f_vrs_attach = -1;
#if defined(VK_KHR_RAY_QUERY_EXTENSION_NAME)
    if (phys && vkGetPhysicalDeviceFeatures2 && (vk_rq || vk_as || vk_rtp)) {
        VkPhysicalDeviceRayQueryFeaturesKHR rq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &rq};
        rq.pNext = &as;
        as.pNext = &rtp;
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        f_rq = rq.rayQuery ? 1 : 0;
        f_as = as.accelerationStructure ? 1 : 0;
        f_rtp = rtp.rayTracingPipeline ? 1 : 0;
    }
    if (phys && vkGetPhysicalDeviceFeatures2 && vk_fsr) {
        VkPhysicalDeviceFragmentShadingRateFeaturesKHR vf = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &vf};
        vkGetPhysicalDeviceFeatures2(phys, &f2);
        f_vrs_pipe = vf.pipelineFragmentShadingRate ? 1 : 0;
        f_vrs_attach = vf.attachmentFragmentShadingRate ? 1 : 0;
    }
#endif

    // XEngine extensions: libxengine.so + HMS_XEG_EnumerateDeviceExtensionProperties.
    bool lib_ok = false, sym_ok = false;
    VkResult xeg_res = VK_ERROR_FEATURE_NOT_PRESENT;
    uint32_t xeg_n = 0;
    char xeg_names[2048];
    xeg_names[0] = 0;
    size_t xeg_off = 0;
    g_xeg_lib = dlopen("libxengine.so", RTLD_NOW | RTLD_LOCAL);
    if (g_xeg_lib) {
        lib_ok = true;
        PFN_OhosXegEnumerate fn = (PFN_OhosXegEnumerate)dlsym(g_xeg_lib, "HMS_XEG_EnumerateDeviceExtensionProperties");
        if (fn && phys) {
            sym_ok = true;
            uint32_t count = 0;
            xeg_res = fn(phys, &count, NULL);
            if (xeg_res == VK_SUCCESS && count > 0 && count <= 128) {
                OhosXegExtensionProperties *props = calloc(count, sizeof *props);
                if (props) {
                    uint32_t got = count;
                    VkResult r2 = fn(phys, &got, props);
                    if (r2 == VK_SUCCESS || r2 == VK_INCOMPLETE) {
                        xeg_n = got < count ? got : count;
                        for (uint32_t i = 0; i < xeg_n; i++) {
                            if (i) appendf(xeg_names, sizeof xeg_names, &xeg_off, ",");
                            appendf(xeg_names, sizeof xeg_names, &xeg_off, "%s", props[i].extensionName);
                        }
                    }
                    free(props);
                }
            }
        }
    }

    g_xeg_has_spatial = strstr(xeg_names, "XEG_spatial_upscale") != NULL;
    g_xeg_has_adaptive_vrs = strstr(xeg_names, "XEG_adaptive_vrs") != NULL;
    g_xeg_rt_shadow_ao = strstr(xeg_names, "XEG_rt_shadow_ao") != NULL;
    g_xeg_rt_reflection = strstr(xeg_names, "XEG_rt_reflection") != NULL;
    g_xeg_rtgi = strstr(xeg_names, "XEG_rtgi") != NULL;
    g_xeg_rt_any = g_xeg_rt_shadow_ao || g_xeg_rt_reflection || g_xeg_rtgi;
    g_hw_rt_vk = vk_rq && vk_as && vk_rtp && f_rq == 1 && f_as == 1 && f_rtp == 1;
    // GraphicsAccelerateKit FrameGeneration (libframegeneration.so): the system frame interpolation/extrapolation API
// (HMS_FG_*_VK in graphics_game_sdk/frame_generation_vk.h). Probe the library/symbols here; the actual integration
// needs the game's color/depth images, camera matrices and a present loop (still to be wired behind frame_gen=on).
    bool fg_lib_ok = false, fg_sym_ok = false;
    int fg_syms = 0;
    int fg_gpu_interp = -1, fg_gpu_extrap = -1, fg_ai_interp = -1;
    void *fg_lib = dlopen("libframegeneration.so", RTLD_NOW | RTLD_LOCAL);
    if (fg_lib) {
        fg_lib_ok = true;
        static const char *const fg_need[] = {
            "HMS_FG_CreateContext_VK", "HMS_FG_SetAlgorithmMode_VK", "HMS_FG_SetResolution_VK",
            "HMS_FG_CreateImage_VK", "HMS_FG_Dispatch_VK", "HMS_FG_Activate_VK",
            "HMS_FG_IsFrameGenerationSupported",
        };
        for (unsigned i = 0; i < sizeof fg_need / sizeof *fg_need; i++)
            if (dlsym(fg_lib, fg_need[i])) fg_syms++;
        fg_sym_ok = fg_syms == (int)(sizeof fg_need / sizeof *fg_need);
        bool (*fg_supported)(int) = (bool (*)(int))dlsym(fg_lib, "HMS_FG_IsFrameGenerationSupported");
        if (fg_supported) {
            // FG_FeatureType: 1 INTERPOLATION_GPU_VULKAN, 3 EXTRAPOLATION_GPU_VULKAN, 4 INTERPOLATION_AI_VULKAN
            fg_gpu_interp = fg_supported(1) ? 1 : 0;
            fg_gpu_extrap = fg_supported(3) ? 1 : 0;
            fg_ai_interp = fg_supported(4) ? 1 : 0;
        }
    }
    g_fg_supported = fg_lib_ok && fg_sym_ok && fg_gpu_interp == 1;
    ohos_rt_set_hw_support(g_hw_rt_vk, g_xeg_rt_any, g_xeg_rt_shadow_ao, g_xeg_rt_reflection, g_xeg_rtgi);

    const char *xeg_list[] = {
        "XEG_spatial_upscale", "XEG_neural_upscale", "XEG_temporal_upscale", "XEG_adaptive_vrs",
        "XEG_rt_reflection", "XEG_rt_shadow_ao", "XEG_rtgi", "XEG_hps_radix_sort",
    };
    appendf(out, sizeof out, &off, "magic=BOTWXEG1\n");
    appendf(out, sizeof out, &off, "lib=%s\n", lib_ok ? "ok" : "missing");
    appendf(out, sizeof out, &off, "symbol=%s\n", sym_ok ? "ok" : (lib_ok ? "missing" : "n/a"));
    appendf(out, sizeof out, &off, "xeg_count=%u\n", xeg_n);
    appendf(out, sizeof out, &off, "xeg_extensions=%s\n", xeg_names);
    for (unsigned i = 0; i < sizeof xeg_list / sizeof *xeg_list; i++) {
        char key[64];
        snprintf(key, sizeof key, "%s", xeg_list[i]);
        bool on = strstr(xeg_names, key) != NULL;
        appendf(out, sizeof out, &off, "xeg_%s=%d\n", key + 4, on ? 1 : 0);
    }
    appendf(out, sizeof out, &off, "vk_ray_query=%d\n", vk_rq ? 1 : 0);
    appendf(out, sizeof out, &off, "vk_acceleration_structure=%d\n", vk_as ? 1 : 0);
    appendf(out, sizeof out, &off, "vk_ray_tracing_pipeline=%d\n", vk_rtp ? 1 : 0);
    appendf(out, sizeof out, &off, "vk_ext_super_resolution=%d\n", vk_sr ? 1 : 0);
    appendf(out, sizeof out, &off, "vk_fragment_shading_rate=%d\n", vk_fsr ? 1 : 0);
    appendf(out, sizeof out, &off, "feat_fragment_shading_rate_pipeline=%d\n", f_vrs_pipe);
    appendf(out, sizeof out, &off, "feat_fragment_shading_rate_attachment=%d\n", f_vrs_attach);
    appendf(out, sizeof out, &off, "feat_ray_query=%d\n", f_rq);
    appendf(out, sizeof out, &off, "feat_acceleration_structure=%d\n", f_as);
    appendf(out, sizeof out, &off, "feat_ray_tracing_pipeline=%d\n", f_rtp);
    appendf(out, sizeof out, &off, "fg_lib=%s\n", fg_lib_ok ? "ok" : "missing");
    appendf(out, sizeof out, &off, "fg_symbol=%s\n", fg_sym_ok ? "ok" : (fg_lib_ok ? "missing" : "n/a"));
    appendf(out, sizeof out, &off, "fg_symbols=%d\n", fg_syms);
    appendf(out, sizeof out, &off, "fg_supported_gpu_interp=%d\n", fg_gpu_interp);
    appendf(out, sizeof out, &off, "fg_supported_gpu_extrap=%d\n", fg_gpu_extrap);
    appendf(out, sizeof out, &off, "fg_supported_ai_interp=%d\n", fg_ai_interp);
    appendf(out, sizeof out, &off, "xeg_rt_extensions=%d\n", g_xeg_rt_any ? 1 : 0);
    appendf(out, sizeof out, &off, "xeg_spatial_supported=%d\n", g_xeg_has_spatial ? 1 : 0);
    appendf(out, sizeof out, &off, "fg_vk_supported=%d\n", g_fg_supported ? 1 : 0);
    ohos_rt_append_report(out, sizeof out, &off);
    appendf(out, sizeof out, &off, "updated=%llu\n", (unsigned long long)(plat_now_ns() / 1000000000ull));

    mkdir("cache", 0755);
    FILE *f = fopen(XEG_CAPS_TMP, "wb");
    if (f) {
        bool ok = fwrite(out, 1, off, f) == off && fflush(f) == 0;
        if (fclose(f) != 0) ok = false;
        if (ok) {
            remove(XEG_CAPS_PATH);
            if (rename(XEG_CAPS_TMP, XEG_CAPS_PATH) != 0) remove(XEG_CAPS_TMP);
        } else {
            remove(XEG_CAPS_TMP);
        }
    }
    LOG("[xeg] probe: lib=%d sym=%d xeg_n=%u rt_reflection=%d rt_shadow_ao=%d rtgi=%d spatial=%d neural=%d vk_rq=%d vk_as=%d vk_rtp=%d fg_lib=%d fg_sym=%d(%d)\n",
        lib_ok ? 1 : 0, sym_ok ? 1 : 0, xeg_n,
        strstr(xeg_names, "XEG_rt_reflection") ? 1 : 0,
        strstr(xeg_names, "XEG_rt_shadow_ao") ? 1 : 0,
        strstr(xeg_names, "XEG_rtgi") ? 1 : 0,
        strstr(xeg_names, "XEG_spatial_upscale") ? 1 : 0,
        strstr(xeg_names, "XEG_neural_upscale") ? 1 : 0,
        vk_rq ? 1 : 0, vk_as ? 1 : 0, vk_rtp ? 1 : 0,
        fg_lib_ok ? 1 : 0, fg_sym_ok ? 1 : 0, fg_syms);
}
#else
void ohos_xeg_probe(void *vk_physical_device) { (void)vk_physical_device; }
bool ohos_xeg_has_spatial_upscale(void) { return false; }
bool ohos_xeg_has_adaptive_vrs(void) { return false; }
bool ohos_xeg_hw_rt_support(void) { return false; }
bool ohos_xeg_rt_extensions(void) { return false; }
bool ohos_xeg_has_rt_shadow_ao(void) { return false; }
bool ohos_xeg_has_rt_reflection(void) { return false; }
bool ohos_xeg_has_rtgi(void) { return false; }
bool ohos_xeg_fg_support(void) { return false; }
#endif