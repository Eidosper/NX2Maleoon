// BOTWRecomp OHOS: in-game load test (timed frame-time sampling) used by the settings > diagnostics page and the
// user-agent tuning guide. Starting it only arms a sampler; the next presented game frames on the render thread are
// timed, the first 3 seconds are discarded as warm-up, then N seconds are aggregated into cache/load-test.txt.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// seconds: 10..300; <= 0 cancels a running test. Returns 1 when accepted (or runtime loaded), 0 on bad argument.
int ohos_loadtest_start(int seconds);
// Called once per presented game frame (vulkan/device.c).
void ohos_loadtest_on_frame(uint64_t now_ns);
// 1 while sampling or in warm-up, 0 idle.
int ohos_loadtest_running(void);
// Requested/profile summary used by logs (not required by UI).
const char *ohos_loadtest_last_summary(void);

#ifdef __cplusplus
}
#endif