// zihao_glsl.h - Zihao, the second backend for BOTW: input-attachment shader variants for merged subpasses.
//
// When consecutive passes become subpasses of one render pass (zihao_graph), the later subpass reads the earlier
// subpass's colour attachments with subpassLoad() instead of sampling a texture at an arbitrary coordinate.
// The translator emits `layout(set = S, binding = B) uniform sampler2D tN;` and `texture(tN, uv)`; this rewrites
// the listed slots into `layout(input_attachment_index = K, ...) uniform subpassInput tN;` and `subpassLoad(tN)`.
//
// The caller promises that every texture(tN, uv) of a rewritten slot reads the fragment's own pixel of target K
// (the shader is the full-screen consumer of the earlier subpass) - the same promise the first renderer's
// LARECOMP_FEEDBACK_INPUT_ATT variant relies on. This file only proves the shader text can be rewritten:
//   - sampler2D / isampler2D / usampler2D declared as `layout(...) uniform T tN;`
//   - every use of tN is a plain texture(tN, <one coordinate expression>) call
//   - tsizeN() (if the translator made the helper) is the only other use and is a function definition; its body is
//     replaced by the attachment's size when att_w / att_h are given
// Anything else is refused with a reason and the caller keeps the plain shader.
//
// Standalone on purpose: the first renderer's glsl_input_att.h serves its same-pass feedback path and is left
// alone; this one is for Zihao's multi-subpass path. Plain C, no Vulkan or runtime headers. Nothing calls it yet.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ZihaoFetch {
    uint8_t slot;  // translator texture slot: the shader's t<slot>
    uint8_t att;   // input_attachment_index the rewritten sampler reads
} ZihaoFetch;

// Returns the rewritten GLSL (malloc'd) or NULL with why[] filled. att_w / att_h: the attachment size for the
// tsizeN() helper; pass 0, 0 to refuse shaders that use tsizeN().
char *zihao_glsl_input_att(const char *src, const ZihaoFetch *map, int n, uint32_t att_w, uint32_t att_h, char *why,
                        size_t whylen);

#ifdef __cplusplus
}
#endif