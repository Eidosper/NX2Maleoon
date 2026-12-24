// BOTWRecomp OHOS: read-only CPU topology probe + opt-in host thread affinity / QoS experiments.
//
// The probe reads sysfs/procfs only (no root, no external commands), writes cache/soc-topology.txt and logs a
// one-line cluster summary. It never changes scheduling unless the player picks a non-"off" cpu_affinity profile
// in the launcher ini (botwrecomp_launcher.ini). Masks are always derived from this device's live topology; no
// CPU number or SoC model is hard-coded.
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Idempotent; safe to call from any thread. Writes cache/soc-topology.txt on first call.
void ohos_soc_ensure_init(void);

// One-line human-readable summary of the detected topology and requested affinity profile.
const char *ohos_soc_summary(void);
const char *ohos_affinity_profile(void);
bool ohos_affinity_effective(void);

// Called at the start of host threads: reset inherited affinity, then apply profile-wide rules (e.g. all_big).
void ohos_affinity_reset_current(void);
// Called from vulkan/async.c's render thread (through plat_render_thread_pin()).
void ohos_affinity_on_render_thread(void);
// Called from kernel.c thread_main() for guest threads; is_main is 1 for the guest main (core 0) host thread.
void ohos_affinity_on_guest_thread(int is_main);

#ifdef __cplusplus
}
#endif