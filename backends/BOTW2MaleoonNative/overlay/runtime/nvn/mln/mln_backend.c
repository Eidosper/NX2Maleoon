// MLN backend switch: one HAP carries both graphics backends; LARECOMP_BACKEND=nvn|mln selects at runtime.
// The env is injected from settings.json (driver_env) in device.c ui_window_init, which can run after some early
// HLE lookups, so the switch is re-evaluated lazily instead of being latched once at program start.
#include "mln.h"
#include "mln_shim.h"
#include "mln_lower.h"
#include "mln_vk.h"

#include <stdlib.h>
#include <string.h>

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