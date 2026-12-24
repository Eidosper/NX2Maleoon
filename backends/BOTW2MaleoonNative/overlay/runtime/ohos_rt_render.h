// RT-P1/RT-P2a runtime: Maxwell capture -> BLAS/TLAS -> XEG VisibleMask RTAO -> scene composite.
// Only compiled into the OHOS runtime.  Every entry point is inert unless ohos_rt_effective() is true
// (requested by user, full hardware probe passed, init succeeded); with RT off no Vulkan RT objects exist.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 80-byte std140 UBO for the capture vertex shader:
//   mat4 clip_to_rt (column-major); meta = { vec4 slot base, vertex index base, capacity, valid }
typedef struct OhosRtCapParam {
    float clip_to_rt[16];
    uint32_t meta[4];
} OhosRtCapParam;

// --- scene G-buffer pass lifecycle (exec.c begin_pass / vk_end_pass_at) ---
bool ohos_rt_render_scene_begin(void);
void ohos_rt_render_scene_end(void *cmd, void *depthImage, int depthFmt, uint32_t dw, uint32_t dh, uint32_t dsamples,
                              void *normalImage, int normalFmt, uint32_t nw, uint32_t nh,
                              void *materialImage, int materialFmt, uint32_t mw, uint32_t mh);
bool ohos_rt_render_capture_active(void);

// Capture the camera VP rows (u+32..47 of the scene UBO, same source as ohos_fg_capture_vp) and the clip-space
// epilogue flags of the draw, so the capture variant can map clip -> camera-relative world.
void ohos_rt_render_capture_vp(const float *u, uint32_t size, int flip_y, int flip_x, int depth_minus_one);

// Capture the sun shadow pass' light VP (same scene UBO layout while drawing the square shadow cascade depth target)
// and derive the directional light's travel direction for RT Shadow from its view-space row.
void ohos_rt_render_capture_shadow_vp(const float *u, uint32_t size, int width, int height);

// True when the capture variant should be attempted for this draw (scene pass active, RT effective, VP known).
bool ohos_rt_render_capture_wanted(void);

// Allocate/reuse the persistent mesh + BLAS slot for this draw and fill the UBO parameters.
//   mesh_key: stable identity of (shader pair, draw ranges, guest index buffer)
//   indexed=false: vertex_base = first vertex, vertices = count (non-indexed triangle list)
//   indexed=true:  indices = CPU pointer to uint16/uint32 indices, vertex_base = base_vertex; vertices is the
//                  maximum index + 1, computed here (<= max_capture_vertices)
bool ohos_rt_render_draw_begin(uint64_t mesh_key, bool indexed, int index_type, const void *indices, uint32_t index_count,
                               uint32_t vertex_base, uint32_t vertex_count_or_zero, OhosRtCapParam *param);
void ohos_rt_render_draw_abort(void);

// Descriptor binding 30 (capture vertex SSBO) for stage_set; valid while a capture draw is bound.
bool ohos_rt_render_cap_buffer_info(void *outBuf, uint64_t *outOff, uint64_t *outRange);

// --- scene composite hook (exec.c scene_upscale) ---
// Deferred single-RT-per-frame flow: scene G-buffer passes only accumulate captured meshes and the latest
// depth/normal images; the expensive copy + BLAS/TLAS + XEG VisibleMask runs once in ohos_rt_render_ao_mask_prepare()
// from the composite command buffer (BOTW splits the main G-buffer across many render passes per presented frame).
bool ohos_rt_render_ao_mask_available(void);             // a fresh mask is pending or already prepared this frame
void *ohos_rt_render_ao_mask_prepare(void *cmd);         // VkCommandBuffer -> VkImageView or NULL
void *ohos_rt_render_ao_mask_view(void);   // VkImageView or NULL when no fresh mask this frame
float ohos_rt_render_ao_strength(void);    // 0..1
float ohos_rt_render_shadow_strength(void);  // 0..1 (0: shadow term disabled)

// --- RT-P3 reflection (water / wet ground prototype; gated by rt_reflection_strength > 0) ---
// Must be called after ohos_rt_render_ao_mask_prepare() with the current lit scene view (the pre-upscale scene
// texture sampled by the game's final composite). Runs ray-gen -> XEG RTReflection -> screen-space resolve compute
// passes and returns a quarter-res RGBA16F reflection colour image view (alpha = reflective water coverage) or NULL.
bool ohos_rt_render_reflection_wanted(void);
void *ohos_rt_render_reflection_resolve(void *cmd, void *sceneView);
float ohos_rt_render_reflection_strength(void);  // 0..1

// --- diagnostics / overlay ---
void ohos_rt_render_stats(uint32_t *meshes, uint32_t *frame_meshes, uint32_t *frame_verts, uint64_t *bytes_blas,
                          char *status, uint32_t status_cap);
const char *ohos_rt_render_overlay_short(void);  // e.g. "RT-AO" or ""

#ifdef __cplusplus
}
#endif