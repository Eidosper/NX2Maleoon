# One-shot maintenance patch: turn the curated overlay device.c into the OHOS-mobile build
# (mobile feature paths on, Android-only WSI/JNI/driver bits kept Android-only).
import pathlib, re, sys

p = pathlib.Path(sys.argv[1])
s = p.read_text(encoding="utf-8", errors="surrogateescape")

def rep(old, new, tag):
    global s
    if old not in s:
        raise SystemExit(f"marker not found: {tag}")
    s = s.replace(old, new, 1)

# includes: pull pthread/resource/dlfcn/system_properties in for OHOS too, keep native_window Android-only
rep("#ifdef __ANDROID__\n#include <pthread.h>\n#include <sys/resource.h>\n#include <android/native_window.h>\n#include <dlfcn.h>\n#include <sys/system_properties.h>\n#endif",
    "#if defined(__ANDROID__) || defined(__OHOS__)\n#include <pthread.h>\n#include <sys/resource.h>\n#ifdef __ANDROID__\n#include <android/native_window.h>\n#endif\n#include <dlfcn.h>\n#include <sys/system_properties.h>\n#endif",
    "includes")

# vk_android_load (adrenotools) stays under #ifdef __ANDROID__ (already curated that way); OHOS uses volkInitialize
# ANativeWindow header (and WSI code below) stays Android-only: #ifndef __OHOS__ survives the guard rewrite
rep("#include <android/native_window.h>", "#include <android/native_window.h>", "include keep")

# convert mobile guards to OHOS
s = re.sub(r'^(\s*)#ifdef __ANDROID__[ \t]*$', r'\1#if defined(__ANDROID__) || defined(__OHOS__)', s, flags=re.M)
s = re.sub(r'^(\s*)#if defined\(__ANDROID__\)[ \t]*$', r'\1#if defined(__ANDROID__) || defined(__OHOS__)', s, flags=re.M)
s = re.sub(r'^(\s*)#ifndef __ANDROID__[ \t]*$', r'\1#if !defined(__ANDROID__) && !defined(__OHOS__)', s, flags=re.M)

# Android-only: native_window.h include and SDL_CreateWindow retry loop (OHOS window is synchronous)
rep("#if defined(__ANDROID__) || defined(__OHOS__)\n#include <android/native_window.h>\n#endif",
    "#ifndef __OHOS__\n#include <android/native_window.h>\n#endif", "native_window include")
rep("#if defined(__ANDROID__) || defined(__OHOS__)\n    // opened with the screen locked / off",
    "#ifdef __ANDROID__\n    // opened with the screen locked / off", "create window retry")

# Android-only: ANativeWindow surface creation; OHOS uses SDL_Vulkan_CreateSurface below
rep("#if defined(__ANDROID__) || defined(__OHOS__)\n    {   // (through the driver volk loaded",
    "#ifdef __ANDROID__\n    {   // (through the driver volk loaded", "aw surface block")

# WSI block: split Android and OHOS implementations
start_marker = "// The app in the background loses its window surface"
i = s.find(start_marker)
if i < 0:
    raise SystemExit("WSI block not found")
guard_start = s.rfind("#if defined(__ANDROID__) || defined(__OHOS__)", 0, i)
end_marker = "// ================================================================== frames (start screen and game)"
j = s.find(end_marker, i)
if guard_start < 0 or j < 0:
    raise SystemExit("WSI bounds not found")
# the #endif just before frames marker
k = s.rfind("#endif", i, j)
android_body = s[guard_start + len("#if defined(__ANDROID__) || defined(__OHOS__)"):k].rstrip("\n")

ohos_body = r'''

#elif defined(__OHOS__)
// OHOS: the window surface is made once by SDL_Vulkan_CreateSurface (SDL3's OHOS backend); there is no ANativeWindow
// here. Surface loss / background-foreground reshape is left to SDL's OHOS video events for now (D3e).
static bool android_surface_ready(void) {  // false: no surface to draw into now
    if (!g_vk.surface) { surface_lost = true; return false; }
    surface_lost = false;
    if (g_vk.swapchain && want_fifo120() != g_sc_fifo120) {
        LOG("[vk] Frame rate 120 %s: the swapchain made again (%s)\n", want_fifo120() ? "on" : "off",
            want_fifo120() ? "FIFO" : "the usual present mode");
        recreate_swapchain();
    }
    return g_vk.swapchain != VK_NULL_HANDLE;
}

static int between_for(float hz) { return hz > 110 ? 40 : hz > 80 ? 45 : hz > 50 ? 30 : 45; }

int vk_between_fps(void) {
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    return between_for(m ? m->refresh_rate : 0);
}

static int vk_between_target(void) { return vk_between_fps(); }

double vk_display_hz(void) {
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    return m ? m->refresh_rate : 0;
}
#endif
'''
s = s[:guard_start] + "#ifdef __ANDROID__\n" + android_body + ohos_body + "\n" + s[k + len("#endif"):]

p.write_text(s, encoding="utf-8", errors="surrogateescape")
print("patched", p, "OHOS refs:", s.count("__OHOS__"))