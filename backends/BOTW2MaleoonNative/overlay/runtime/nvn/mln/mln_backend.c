// MLN backend switch: one HAP carries both graphics backends; LARECOMP_BACKEND=nvn|mln selects at runtime.
// The env is injected from settings.json (driver_env) in device.c ui_window_init, which can run after some early
// HLE lookups, so the switch is re-evaluated lazily instead of being latched once at program start.
#include "mln.h"
#include "mln_shim.h"
#include "mln_lower.h"
#include "mln_vk.h"

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>

// b445 experiment: LARECOMP_MLN_DIRECT_PROBE=1 checks whether the app process can reach the native Maleoon API
// (bypassing Vulkan) and which submission / WSI / external-memory entry points the device driver exposes.
typedef void *MlnDeviceProbe;
typedef void *MlnQueueProbe;
typedef struct MlnQueueDescProbe {
    uint32_t extensionCount; const void *extensions; uint32_t flags; uint32_t priority;
} MlnQueueDescProbe;
typedef struct MlnDeviceDescProbe {
    uint32_t extensionCount; const void *extensions; uint32_t flags; const void *appDescriptor;
    uint32_t queueDescriptorCount; const void *queueDescriptors; uint32_t layerCount; const char *const *layerNames;
} MlnDeviceDescProbe;
typedef MlnDeviceProbe (*PFN_MlnCreateDeviceProbe)(const MlnDeviceDescProbe *);
typedef void *(*PFN_MlnGetDeviceProcAddrProbe)(MlnDeviceProbe, const char *);
typedef int (*PFN_MlnGetGpuPropertiesProbe)(MlnDeviceProbe, void *);
typedef void (*PFN_MlnDestroyDeviceProbe)(MlnDeviceProbe);
typedef int (*PFN_MlnDeviceWaitIdleProbe)(MlnDeviceProbe);
static void mln_direct_probe_once(void) {
    static int done;
    if (done) return;
    const char *e = getenv("LARECOMP_MLN_DIRECT_PROBE");
    if (!e || !*e || atoi(e) == 0) return;
    done = 1;
    void *lib = NULL;
    const char *cands[] = {"libmaleoon.so", "libmaleoon_v300.so", "/system/lib64/libmaleoon.so",
                           "/system/lib64/libmaleoon_v300.so", "/vendor/lib64/libmaleoon.so", NULL};
    for (int i = 0; cands[i]; i++) {
        lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib) { LOG("[mln] direct-probe dlopen ok: %s\n", cands[i]); break; }
        const char *de = dlerror();
        LOG("[mln] direct-probe dlopen miss %s: %s\n", cands[i], de ? de : "?");
    }
    void *gpa = lib ? dlsym(lib, "MlnGetDeviceProcAddr") : dlsym(RTLD_DEFAULT, "MlnGetDeviceProcAddr");
    if (!gpa) { LOG("[mln] direct-probe: MlnGetDeviceProcAddr unavailable (%s)\n", dlerror() ? dlerror() : "null"); return; }
    LOG("[mln] direct-probe: MlnGetDeviceProcAddr=%p\n", gpa);
    PFN_MlnGetDeviceProcAddrProbe gpaf = (PFN_MlnGetDeviceProcAddrProbe)gpa;
    PFN_MlnCreateDeviceProbe create = (PFN_MlnCreateDeviceProbe)gpaf(NULL, "MlnCreateDevice");
    LOG("[mln] direct-probe: MlnCreateDevice=%p\n", (void *)create);
    if (!create) return;
    MlnQueueDescProbe qd; memset(&qd, 0, sizeof qd); qd.priority = 256;
    MlnDeviceDescProbe dd; memset(&dd, 0, sizeof dd);
    dd.queueDescriptorCount = 1; dd.queueDescriptors = &qd;
    MlnDeviceProbe dev = create(&dd);
    LOG("[mln] direct-probe: MlnCreateDevice -> %p\n", dev);
    if (!dev) return;
    static const char *syms[] = {
        "MlnGetGpuProperties", "MlnGetGpuFeatures", "MlnQueueSubmit", "MlnQueueWaitIdle",
        "MlnCreateGraphicsObjectGroup", "MlnUpdateGraphicsObjectGroup", "MlnCreateComputeObjectGroup",
        "MlnCreateGraphicsDataGraph", "MlnCreateSchedulingGraph", "MlnCreateBindingLayout", "MlnCreateBindingSet",
        "MlnUpdateBindingSets", "MlnCreateGraphicsProgram", "MlnCreateProgramInterface", "MlnCreateProgramCache",
        "MlnAllocateMemory", "MlnBindResourceMemory", "MlnCreateBufferResource", "MlnCreateImageResource",
        "MlnCreateRenderTarget", "MlnCreateTimeline", "MlnCreateDisplaySurface", "MlnCreateSwapchain",
        "MlnAcquireNextImage", "MlnQueuePresentSwapchain", "MlnGetNativeBufferProperties", "MlnGetMemoryNativeBuffer",
        NULL};
    int ok = 0, nul = 0;
    for (int i = 0; syms[i]; i++) {
        void *p = gpaf(dev, syms[i]);
        if (p) ok++; else nul++;
        LOG("[mln] direct-probe sym %s=%s\n", syms[i], p ? "ok" : "null");
    }
    LOG("[mln] direct-probe syms ok=%d null=%d\n", ok, nul);
    PFN_MlnGetGpuPropertiesProbe gp = (PFN_MlnGetGpuPropertiesProbe)gpaf(dev, "MlnGetGpuProperties");
    if (gp) {
        unsigned char props[4096]; memset(props, 0, sizeof props);
        int r = gp(dev, props);
        uint32_t dv = 0; memcpy(&dv, props, 4);
        LOG("[mln] direct-probe: GetGpuProperties status=%d driverVersion=%u (0x%08x)\n", r, dv, dv);
    }
    PFN_MlnDeviceWaitIdleProbe idle = (PFN_MlnDeviceWaitIdleProbe)gpaf(dev, "MlnDeviceWaitIdle");
    if (idle) idle(dev);
    PFN_MlnDestroyDeviceProbe destroy = (PFN_MlnDestroyDeviceProbe)gpaf(dev, "MlnDestroyDevice");
    if (destroy) destroy(dev);
    LOG("[mln] direct-probe: done\n");
    if (atoi(e) == 2) {
        extern int mln_direct_compute_probe(void);
        LOG("[mln] direct-probe: launching compute microbench\n");
        int rc = mln_direct_compute_probe();
        LOG("[mln] direct-probe: compute microbench rc=%d\n", rc);
    }
    if (atoi(e) >= 3 && atoi(e) != 4) {
        extern int mln_direct_graphics_probe(void);
        LOG("[mln] direct-probe: launching graphics microbench\n");
        int rc = mln_direct_graphics_probe();
        LOG("[mln] direct-probe: graphics microbench rc=%d\n", rc);
    }
    if (atoi(e) == 4) {
        extern int mlnDirectSmokeTest(void);
        LOG("[mln] direct-probe: launching UBO+texture smoke test\n");
        int rc = mlnDirectSmokeTest();
        LOG("[mln] direct-probe: UBO+texture smoke test rc=%d\n", rc);
    }
}

static int g_effective = -1;    // -1 unknown, 0 NVN (legacy), 1 MLN
static int g_logged = -1;
static int g_warned_unavailable;
static int g_selftest_done;

static int eqi(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
    }
    return *a == *b;
}

static int env_backend(void) {
    const char *e = getenv("LARECOMP_BACKEND");
    if (e && *e && (eqi(e, "mln") || eqi(e, "1") || eqi(e, "true") || eqi(e, "on"))) return MLN_BACKEND_MLN;
    return MLN_BACKEND_NVN;
}

// b680: LARECOMP_MLN_IMPL=direct selects the direct Maleoon lowering (the "mln" mode); anything else is the plain
// Vulkan lowering ("vulkan" mode).  The old LARECOMP_MLN_DIRECT=1 spelling is folded in so the perf tag and the
// mode gate can never disagree.
static int impl_is_direct(void) {
    const char *impl = getenv("LARECOMP_MLN_IMPL");
    if (impl && *impl && (strcmp(impl, "direct") == 0 || strcmp(impl, "maleoon") == 0 || strcmp(impl, "mln") == 0 ||
                          strcmp(impl, "1") == 0)) return 1;
    const char *direct = getenv("LARECOMP_MLN_DIRECT");
    if (direct && *direct && atoi(direct) != 0) return 1;
    return 0;
}

void mln_backend_init(void) {
    int want = env_backend();
    const char *st = getenv("LARECOMP_MLN_SELFTEST");
    if (!g_selftest_done && st && *st && strcmp(st, "0") != 0) {
        g_selftest_done = 1;
        mlnCmdSelftest();
        mlnObjSelftest();
        mlnLowerSelftest();
        mlnVkLogSeams();
    }
    int eff = want;
    if (want == MLN_BACKEND_MLN && !mln_abi_available()) eff = MLN_BACKEND_NVN;
    // b680: the direct (libmaleoon) probe is part of the mln mode only - never dlopen libmaleoon in the vulkan backend
    if (eff == MLN_BACKEND_MLN && impl_is_direct()) mln_direct_probe_once();
    // (the very first lookups can happen before driver_env is applied, and stderr is not yet in the log file then:
    //  warn again once the request is visible after the env is in place, not only on the first call)
    if (want == MLN_BACKEND_MLN && eff == MLN_BACKEND_NVN && !g_warned_unavailable) {
        g_warned_unavailable = 1;
        LOG("[mln] LARECOMP_BACKEND=mln requested, but no MLN ABI shim is wired yet (mln_abi_available=0): staying on legacy nvn\n");
    }
    if (eff != g_logged) {
        LOG("[mln] backend=%s (%s) abi_available=%d shims=%d/196\n", eff == MLN_BACKEND_MLN ? "mln" : "nvn",
            eff == MLN_BACKEND_MLN ? "game -> MLN API -> Vulkan" : "legacy: NVN HLE -> exec.c -> Vulkan",
            mln_abi_available(), mln_shim_count());
        g_logged = eff;
    }
    g_effective = eff;
}

int mln_backend_active(void) {
    mln_backend_init();
    return g_effective == MLN_BACKEND_MLN;
}

const char *mln_backend_name(void) { return mln_backend_active() ? "mln" : "nvn"; }

// b680: the graphics mode of this run (see mln.h).  Requires the MLN front end to be active (LARECOMP_BACKEND=mln +
// LARECOMP_MLN_VK=1); within it LARECOMP_MLN_IMPL=direct picks the direct Maleoon lowering, everything else stays pure
// Vulkan lowering.
int mln_gfx_mode(void) {
    if (!mln_backend_active()) return MLN_MODE_NVN;
    return impl_is_direct() ? MLN_MODE_MLN : MLN_MODE_VULKAN;
}

int mln_gfx_mode_direct(void) { return mln_gfx_mode() == MLN_MODE_MLN; }

// b680: debug shadow frame switch of mln mode (see mln.h).  Read once.  Only mln mode has a shadow frame: the vulkan
// backend's Vulkan lowering is its main renderer (always 1 there), and nvn mode never reaches it.
int mln_vk_shadow_level(void) {
    static int v = -1;
    if (v < 0) {
        int lv = 0;  // b726: MLN mode runs direct-only by default (the Vulkan shadow frame doubles CPU + GPU work: title GPU 14.6 -> 4.1 ms); LARECOMP_MLN_VK_SHADOW=on|compute re-enables it for debugging
        if (mln_gfx_mode_direct()) {
            const char *e = getenv("LARECOMP_MLN_VK_SHADOW");
            if (e && *e) {
                if (strcmp(e, "0") == 0 || strcmp(e, "off") == 0 || strcmp(e, "false") == 0 || strcmp(e, "no") == 0) lv = 0;
                else if (strcmp(e, "2") == 0 || strcmp(e, "compute") == 0) lv = 2;
                else lv = 1;
            } else {
                const char *e2 = getenv("LARECOMP_MLN_DIRECT_ONLY");  // b640 legacy alias (unset == direct only now)
                int m = (e2 && *e2) ? atoi(e2) : 1;
                lv = (m == 1) ? 0 : (m == 2 ? 2 : 1);
            }
        }
        v = lv;
        if (mln_gfx_mode_direct()) LOG("[mln] gfx mode=%s vk-shadow=%s\n", mln_lowering_name(), lv == 0 ? "off" : (lv == 2 ? "compute-only" : "on"));
        else LOG("[mln] gfx mode=%s (no mln-mode code: direct renderer off, vk-shadow n/a)\n", mln_lowering_name());
    }
    return v;
}

const char *mln_lowering_name(void) {
    switch (mln_gfx_mode()) {
        case MLN_MODE_NVN: return "NVN";
        case MLN_MODE_MLN: return "Mln";
        default: return "Vulkan";
    }
}