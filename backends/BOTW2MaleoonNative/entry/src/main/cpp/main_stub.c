// G1 深入探针：由 SDL 的 OpenHarmony 启动链加载本 libmain.so（libSDL3.so 在 XComponent
// surface created 后 dlopen libmain.so 并调用 SDL_App* 回调）。做三件事并打日志：
//   1) SDL_Init(VIDEO) + SDL_CreateWindow（验证 SDL OHOS 视频窗口）；
//   2) SDL_Vulkan_LoadLibrary + SDL_Vulkan_CreateSurface（验证 Vulkan OHOS surface）；
//   3) SDL_CreateRenderer 清屏上色 + 触摸事件日志（验证画面输出与触摸输入）。
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

typedef struct ProbeState {
    SDL_Window *window;
    SDL_Renderer *renderer;
    VkInstance instance;
    VkSurfaceKHR surface;
    int frames;
    int touches;
    int resize_w;
    int resize_h;
    bool surface_ok;
    Uint64 last_log;
} ProbeState;

static ProbeState g;

static bool has_dev_ext(VkPhysicalDevice pd, const char *name)
{
    uint32_t n = 0;
    if (vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) return false;
    VkExtensionProperties *e = SDL_malloc(sizeof(*e) * n);
    if (!e) return false;
    bool found = false;
    if (vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS) {
        for (uint32_t i = 0; i < n; i++) if (!SDL_strcmp(e[i].extensionName, name)) { found = true; break; }
    }
    SDL_free(e);
    return found;
}

// G7+：量手机 Vulkan 能力（上游 runtime 需要 1.3；不够就要搬 Android compat 层）。
static void log_vulkan_caps(void)
{
    uint32_t iv = 0;
    if (vkEnumerateInstanceVersion && vkEnumerateInstanceVersion(&iv) == VK_SUCCESS) {
        SDL_Log("[BOTWPROBE] vk instance version %u.%u.%u", VK_VERSION_MAJOR(iv), VK_VERSION_MINOR(iv), VK_VERSION_PATCH(iv));
    } else {
        SDL_Log("[BOTWPROBE] vk instance version 1.0 (vkEnumerateInstanceVersion unavailable)");
    }
    uint32_t n = 0;
    VkResult r = vkEnumeratePhysicalDevices(g.instance, &n, NULL);
    SDL_Log("[BOTWPROBE] vk physical devices=%u (%d)", n, (int)r);
    if (r != VK_SUCCESS || n == 0) return;
    if (n > 8) n = 8;
    VkPhysicalDevice pds[8];
    if (vkEnumeratePhysicalDevices(g.instance, &n, pds) != VK_SUCCESS) return;
    static const char *want[] = {
        "VK_KHR_swapchain", "VK_KHR_dynamic_rendering", "VK_KHR_synchronization2", "VK_EXT_extended_dynamic_state",
        "VK_EXT_extended_dynamic_state2", "VK_KHR_maintenance5", "VK_KHR_presentation_2_ext", "VK_KHR_fragment_shading_rate",
        "VK_EXT_hdr_metadata", "VK_KHR_shared_presentable_image", "VK_KHR_imageless_framebuffer", "VK_KHR_create_renderpass2",
        "VK_EXT_shader_object", "VK_KHR_8bit_storage", "VK_KHR_16bit_storage", "VK_KHR_buffer_device_address",
    };
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pds[i], &p);
        SDL_Log("[BOTWPROBE] vk dev[%u] api=%u.%u.%u driver=%u.%u.%u vendor=%#x device=%#x type=%d name=%s",
                i, VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion),
                VK_VERSION_MAJOR(p.driverVersion), VK_VERSION_MINOR(p.driverVersion), VK_VERSION_PATCH(p.driverVersion),
                p.vendorID, p.deviceID, (int)p.deviceType, p.deviceName);
        char line[512];
        size_t used = 0;
        used += (size_t)SDL_snprintf(line + used, sizeof(line) - used, "[BOTWPROBE] vk dev[%u] has:", i);
        for (size_t k = 0; k < SDL_arraysize(want) && used < sizeof(line) - 48; k++) {
            if (has_dev_ext(pds[i], want[k])) used += (size_t)SDL_snprintf(line + used, sizeof(line) - used, " %s", want[k] + 5);
        }
        SDL_Log("%s", line);
    }
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    *appstate = &g;
    g.last_log = SDL_GetTicks();

    SDL_Log("[BOTWPROBE] AppInit: SDL version=%d platform=%s", SDL_GetVersion(), SDL_GetPlatform());

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Log("[BOTWPROBE] SDL_Init(VIDEO) FAILED: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("[BOTWPROBE] SDL_Init(VIDEO) OK driver=%s", SDL_GetCurrentVideoDriver());

    int display_count = 0;
    SDL_DisplayID *displays = SDL_GetDisplays(&display_count);
    SDL_Log("[BOTWPROBE] displays=%d", display_count);
    if (displays) {
        for (int i = 0; i < display_count; i++) {
            const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(displays[i]);
            if (m) {
                SDL_Log("[BOTWPROBE] display[%d] %dx%d @ %.1f Hz", i, m->w, m->h, (double)m->refresh_rate);
            }
        }
        SDL_free(displays);
    }

    g.window = SDL_CreateWindow("botwrecomp probe", 1280, 720,
                                SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_FULLSCREEN);
    if (!g.window) {
        SDL_Log("[BOTWPROBE] SDL_CreateWindow FAILED: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    int ww = 0, wh = 0;
    SDL_GetWindowSizeInPixels(g.window, &ww, &wh);
    SDL_Log("[BOTWPROBE] SDL_CreateWindow OK size=%dx%d", ww, wh);

    if (!SDL_Vulkan_LoadLibrary(NULL)) {
        SDL_Log("[BOTWPROBE] SDL_Vulkan_LoadLibrary FAILED: %s", SDL_GetError());
    } else {
        Uint32 ext_count = 0;
        const char *const *exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);
        SDL_Log("[BOTWPROBE] SDL_Vulkan_GetInstanceExtensions count=%u last=%s", ext_count,
                (exts && ext_count > 0) ? exts[ext_count - 1] : "(null)");
        VkApplicationInfo app_info;
        SDL_zero(app_info);
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = "botwprobe";
        app_info.applicationVersion = 1;
        app_info.pEngineName = "botwrecomp";
        app_info.engineVersion = 1;
        app_info.apiVersion = VK_API_VERSION_1_3;  // 上游 runtime 的 API 版本
        VkInstanceCreateInfo ci;
        SDL_zero(ci);
        ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ci.pApplicationInfo = &app_info;
        ci.enabledExtensionCount = ext_count;
        ci.ppEnabledExtensionNames = exts;
        VkResult vr = vkCreateInstance(&ci, NULL, &g.instance);
        SDL_Log("[BOTWPROBE] vkCreateInstance(1.3) -> %d", (int)vr);
        if (vr != VK_SUCCESS) {
            app_info.apiVersion = VK_API_VERSION_1_0;
            vr = vkCreateInstance(&ci, NULL, &g.instance);
            SDL_Log("[BOTWPROBE] vkCreateInstance(1.0 fallback) -> %d", (int)vr);
        }
        if (vr == VK_SUCCESS) {
            log_vulkan_caps();
            bool ok = SDL_Vulkan_CreateSurface(g.window, g.instance, NULL, &g.surface);
            g.surface_ok = ok;
            if (ok) {
                SDL_Log("[BOTWPROBE] SDL_Vulkan_CreateSurface OK");
            } else {
                SDL_Log("[BOTWPROBE] SDL_Vulkan_CreateSurface FAILED: %s", SDL_GetError());
            }
        }
    }

    g.renderer = SDL_CreateRenderer(g.window, NULL);
    if (!g.renderer) {
        SDL_Log("[BOTWPROBE] SDL_CreateRenderer FAILED: %s", SDL_GetError());
    } else {
        SDL_Log("[BOTWPROBE] SDL_CreateRenderer OK name=%s", SDL_GetRendererName(g.renderer));
    }
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    (void)appstate;
    switch (event->type) {
        case SDL_EVENT_FINGER_DOWN:
            g.touches++;
            SDL_Log("[BOTWPROBE] FINGER_DOWN x=%.3f y=%.3f touches=%d", event->tfinger.x, event->tfinger.y, g.touches);
            break;
        case SDL_EVENT_FINGER_UP:
            SDL_Log("[BOTWPROBE] FINGER_UP x=%.3f y=%.3f", event->tfinger.x, event->tfinger.y);
            break;
        case SDL_EVENT_FINGER_MOTION:
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            g.touches++;
            SDL_Log("[BOTWPROBE] MOUSE_BUTTON_DOWN x=%.1f y=%.1f touches=%d", event->button.x, event->button.y, g.touches);
            break;
        case SDL_EVENT_WINDOW_RESIZED:
            g.resize_w = event->window.data1;
            g.resize_h = event->window.data2;
            SDL_Log("[BOTWPROBE] WINDOW_RESIZED %dx%d", g.resize_w, g.resize_h);
            break;
        case SDL_EVENT_QUIT:
            SDL_Log("[BOTWPROBE] SDL_EVENT_QUIT");
            return SDL_APP_SUCCESS;
        default:
            break;
    }
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    (void)appstate;
    g.frames++;
    if (g.renderer) {
        // 触摸次数改变清屏颜色：0 次深蓝，之后按触摸次数在暖色/青色间切换，肉眼可见输入生效。
        int c = g.touches % 4;
        Uint8 r = (Uint8)(c == 1 ? 230 : c == 2 ? 40 : c == 3 ? 180 : 24);
        Uint8 gr = (Uint8)(c == 1 ? 140 : c == 2 ? 190 : c == 3 ? 90 : 70);
        Uint8 b = (Uint8)(c == 1 ? 40 : c == 2 ? 160 : c == 3 ? 210 : 180);
        SDL_SetRenderDrawColor(g.renderer, r, gr, b, 255);
        SDL_RenderClear(g.renderer);
        SDL_RenderPresent(g.renderer);
    }
    Uint64 now = SDL_GetTicks();
    if (now - g.last_log >= 2000) {
        g.last_log = now;
        SDL_Log("[BOTWPROBE] iterate frames=%d touches=%d surface=%d renderer=%d", g.frames, g.touches,
                g.surface_ok ? 1 : 0, g.renderer ? 1 : 0);
    }
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)appstate;
    (void)result;
    SDL_Log("[BOTWPROBE] AppQuit frames=%d touches=%d", g.frames, g.touches);
    if (g.renderer) {
        SDL_DestroyRenderer(g.renderer);
        g.renderer = NULL;
    }
    if (g.surface && g.instance) {
        SDL_Vulkan_DestroySurface(g.instance, g.surface, NULL);
        g.surface = VK_NULL_HANDLE;
    }
    if (g.instance) {
        vkDestroyInstance(g.instance, NULL);
        g.instance = VK_NULL_HANDLE;
    }
    if (g.window) {
        SDL_DestroyWindow(g.window);
        g.window = NULL;
    }
    SDL_Quit();
}