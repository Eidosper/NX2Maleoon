// MLN Vulkan emission layer (M2-c, part B) - seam header.  See mln_vk.c.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 0 until the Vulkan emission pieces exist: texture image cache, shader/program cache (maxwell -> SPIR-V), pipeline
// cache keyed by MlnPipeKey, descriptor binding, queue submit/present.
int mlnVkReady(void);
// One-line seam status into the runtime log (called from the device selftest; proves the vk.h link seam compiles).
void mlnVkLogSeams(void);
uint32_t mlnVkMissingCount(void);
struct MlnCmdBuffer;
uint32_t mlnVkLower(struct MlnCmdBuffer *cb);
void mlnVkSubmitFrame(void);                          // end the MLN frame (close dynamic rendering, count the frame)
void mlnVkSubmitFrameCBs(struct MlnCmdBuffer **cbs, uint32_t n);  // b465: lower or replay a whole submit list
void mlnVkPresent(uint64_t guest_tex_handle);         // present one MLN texture through the platform swapchain  // lower a finalized MLN command buffer through the Vulkan hooks

#ifdef __cplusplus
}
#endif