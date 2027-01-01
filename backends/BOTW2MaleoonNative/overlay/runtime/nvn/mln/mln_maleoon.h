// Direct Maleoon (Mln) lowering backend - foundation module.
//
// The game-facing MLN front end (typed ops + mln_lower.c) stays shared; this module is the seed of the
// second lowering target (MLN -> native Maleoon API), alongside the existing MLN -> Vulkan emitter.
// Current milestone: persistent device/queue + resource/memory helpers + an offscreen UBO+texture
// draw/readback smoke test that exercises Mln binding sets, sparse bindings (binding 0 + 32), sampler,
// render target, scheduling graph submit and transfer upload/readback.
#pragma once
#include <stdint.h>
#include "mln_shader.h"
#ifdef __cplusplus
extern "C" {
#endif

int mlnDirectAvailable(void);
// Returns 0 on PASS. Writes a 64x64 PPM dump when LARECOMP_MLN_DUMP_PATH is set (or the default files path).
int mlnDirectSmokeTest(void);
// b477: validate that the direct Maleoon driver accepts a translated MLN game shader pair + its reflected binding
// layouts / graphics pipeline state. Returns 0 on success.
int mlnDirectValidatePair(const MlnShaderPair *p, const uint32_t *vs_spv, uint32_t vs_n, const uint32_t *fs_spv,
                          uint32_t fs_n);
// b478: shadow the Vulkan lowering with a second MlnLowerer on one selected frame (LARECOMP_MLN_DIRECT_SHADOW=1 /
// LARECOMP_MLN_IMPL=direct, target frame LARECOMP_MLN_DIRECT_FRAME).  Entry point lives in mln_direct_shadow.h.
int mlnDirectShadowEnabled(void);
void mlnDirectShadowBeginFrame(uint32_t frame);
void mlnDirectShadowEndFrame(void);
void mlnDirectShadowFrameEnd(void);

#ifdef __cplusplus
}
#endif