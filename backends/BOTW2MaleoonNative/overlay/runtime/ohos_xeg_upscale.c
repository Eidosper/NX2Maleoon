// BOTWRecomp OHOS: XEngine Kit GPU spatial upscaling (HMS_XEG_CreateSpatialUpscale / CmdRenderSpatialUpscale).
// Dynamically loaded from libxengine.so; only used when the probe found XEG_spatial_upscale. Any failure returns
// false so exec.c can fall back to SGSR1 without touching the existing path.
#include "ohos_xeg_upscale.h"
#include "ohos_xeg.h"

#include <string.h>

#if defined(__OHOS__)
#include <dlfcn.h>
#include <stddef.h>
#include <volk.h>
#include "rt.h"

typedef void *OhosXegSpatialUpscale;
typedef struct {
    VkExtent2D inputSize;
    VkRect2D inputRegion;
    VkExtent2D outputSize;
    VkRect2D outputRegion;
    VkFormat format;
    float sharpness;
} OhosXegSpatialUpscaleCreateInfo;
typedef struct {
    VkImageView inputImage;
    VkImageView outputImage;
} OhosXegSpatialUpscaleDescription;
typedef VkResult (VKAPI_PTR *PFN_OhosXegCreateSpatial)(VkDevice, const OhosXegSpatialUpscaleCreateInfo *, OhosXegSpatialUpscale *);
typedef void (VKAPI_PTR *PFN_OhosXegCmdSpatial)(VkCommandBuffer, OhosXegSpatialUpscale, OhosXegSpatialUpscaleDescription *);
typedef void (VKAPI_PTR *PFN_OhosXegDestroySpatial)(OhosXegSpatialUpscale);

static void *g_up_lib;
static void *g_up_create;
static void *g_up_cmd;
static void *g_up_destroy;
static bool g_up_loaded;
static OhosXegSpatialUpscale g_up_handle;
static VkDevice g_up_dev;
static uint32_t g_up_iw, g_up_ih, g_up_ow, g_up_oh;
static VkFormat g_up_fmt;
static float g_up_sharp;
static bool g_up_failed_permanently;  // symbol/lib missing: don't retry every frame
static int g_up_fail_count;

static void up_destroy(void) {
    if (g_up_handle && g_up_destroy)
        ((PFN_OhosXegDestroySpatial)g_up_destroy)(g_up_handle);
    g_up_handle = NULL;
    g_up_dev = NULL;
    g_up_iw = g_up_ih = g_up_ow = g_up_oh = 0;
    g_up_fmt = VK_FORMAT_UNDEFINED;
    g_up_sharp = 0.0f;
}

static bool up_load(void) {
    if (g_up_loaded) return g_up_create && g_up_cmd && g_up_destroy;
    g_up_loaded = true;
    g_up_lib = dlopen("libxengine.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_up_lib) {
        g_up_failed_permanently = true;
        LOG("[xeg] spatial: dlopen(libxengine.so) failed: %s\n", dlerror() ? dlerror() : "?");
        return false;
    }
    g_up_create = dlsym(g_up_lib, "HMS_XEG_CreateSpatialUpscale");
    g_up_cmd = dlsym(g_up_lib, "HMS_XEG_CmdRenderSpatialUpscale");
    g_up_destroy = dlsym(g_up_lib, "HMS_XEG_DestroySpatialUpscale");
    if (!g_up_create || !g_up_cmd || !g_up_destroy) {
        g_up_failed_permanently = true;
        LOG("[xeg] spatial: symbols missing create=%d cmd=%d destroy=%d\n",
            g_up_create ? 1 : 0, g_up_cmd ? 1 : 0, g_up_destroy ? 1 : 0);
        return false;
    }
    LOG("[xeg] spatial: libxengine symbols ready\n");
    return true;
}

bool ohos_xeg_spatial_upscale(void *vk_dev, void *cb, void *src_view, void *dst_view,
                              uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh,
                              int vk_format, float sharpness) {
    if (!vk_dev || !cb || !src_view || !dst_view || iw < 2 || ih < 2 || ow < 2 || oh < 2) return false;
    if (!ohos_xeg_has_spatial_upscale()) return false;
    if (g_up_failed_permanently) return false;
    if (!up_load()) return false;
    VkDevice dev = (VkDevice)vk_dev;
    VkFormat fmt = (VkFormat)vk_format;
    if (sharpness < 0.0f) sharpness = 0.0f;
    if (sharpness > 1.0f) sharpness = 1.0f;

    if (g_up_handle && (g_up_dev != dev || g_up_iw != iw || g_up_ih != ih || g_up_ow != ow || g_up_oh != oh ||
                        g_up_fmt != fmt || g_up_sharp != sharpness)) {
        up_destroy();
    }
    if (!g_up_handle) {
        OhosXegSpatialUpscaleCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.inputSize = (VkExtent2D){iw, ih};
        ci.inputRegion = (VkRect2D){{0, 0}, {iw, ih}};
        ci.outputSize = (VkExtent2D){ow, oh};
        ci.outputRegion = (VkRect2D){{0, 0}, {ow, oh}};
        ci.format = fmt;
        ci.sharpness = sharpness;
        VkResult r = ((PFN_OhosXegCreateSpatial)g_up_create)(dev, &ci, &g_up_handle);
        if (r != VK_SUCCESS || !g_up_handle) {
            g_up_handle = NULL;
            g_up_fail_count++;
            LOG("[xeg] spatial: CreateSpatialUpscale failed r=%d (%ux%u -> %ux%u fmt=%d sharp=%.2f) fail#%d\n",
                (int)r, iw, ih, ow, oh, (int)fmt, sharpness, g_up_fail_count);
            if (g_up_fail_count >= 3) g_up_failed_permanently = true;  // stop trying if the driver rejects every config
            return false;
        }
        g_up_dev = dev;
        g_up_iw = iw; g_up_ih = ih; g_up_ow = ow; g_up_oh = oh;
        g_up_fmt = fmt; g_up_sharp = sharpness;
        LOG("[xeg] spatial: created %ux%u -> %ux%u fmt=%d sharp=%.2f\n", iw, ih, ow, oh, (int)fmt, sharpness);
    }
    OhosXegSpatialUpscaleDescription desc;
    desc.inputImage = (VkImageView)src_view;
    desc.outputImage = (VkImageView)dst_view;
    ((PFN_OhosXegCmdSpatial)g_up_cmd)((VkCommandBuffer)cb, g_up_handle, &desc);
    return true;
}

#else
bool ohos_xeg_spatial_upscale(void *vk_dev, void *cb, void *src_view, void *dst_view,
                              uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh,
                              int vk_format, float sharpness) {
    (void)vk_dev; (void)cb; (void)src_view; (void)dst_view;
    (void)iw; (void)ih; (void)ow; (void)oh; (void)vk_format; (void)sharpness;
    return false;
}
#endif