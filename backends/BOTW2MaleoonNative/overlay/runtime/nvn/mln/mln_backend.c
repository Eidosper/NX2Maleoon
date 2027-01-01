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

void mln_backend_init(void) {
    mln_direct_probe_once();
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

const char *mln_lowering_name(void) {
    if (!mln_backend_active()) return "NVN";
    const char *impl = getenv("LARECOMP_MLN_IMPL");
    if (impl && *impl && (strcmp(impl, "direct") == 0 || strcmp(impl, "maleoon") == 0 || strcmp(impl, "mln") == 0))
        return "Mln";
    const char *direct = getenv("LARECOMP_MLN_DIRECT");
    if (direct && *direct && atoi(direct) != 0) return "Mln";
    return "Vulkan";
}