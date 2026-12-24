// zihao_step1.h - Zihao Step 1: the read-only frame record inside the official backend's execution path.
//
// Everything here is inert unless LARECOMP_ZIHAO_ANALYZE=1 (LARECOMP_ZIHAO_PROBE=1: the device probe only).
// The official renderer keeps doing exactly what it did: these calls only copy what it is about to do into a
// ZihaoGraph (zihao_graph.h) and, at the end of every presented frame, print a summary, the full report of
// the first LARECOMP_ZIHAO_ANALYZE_FRAMES frames (default 3), the plan of every candidate group, and
// optionally the CSV rows (LARECOMP_ZIHAO_ANALYZE_CSV=1). All lines go to the log with the [zihao] /
// [zihao-csv] / [zihao-probe] prefixes.
//
// Threading: the graph is only touched from the thread that records the game's command lists (the render
// thread under vulkan/async.c; every hook below sits right next to the Vulkan call it records).
//
// Resource ids: zihao_step1_res_hash() hashes (image, view layer range, view mip range, view format, kind)
// into 64 bits - never a bare pointer. Two views of one image (layers, mips) are two resources; the same
// image seen as an attachment in one pass and sampled in another hashes the same.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "zihao_graph.h"
#include "zihao_pass.h"

#ifdef __cplusplus
extern "C" {
#endif

// 1 while recording is on: LARECOMP_ZIHAO_ANALYZE=1 (report frames); the hooks call this first and do nothing when 0
int zihao_step1_on(void);

// vk_exec_init: reads the environment once, logs the device probe when asked, creates the graph and begins
// frame 0. A no-op after the first call (and when neither variable is set).
void zihao_step1_init(void);

// [zihao-probe]: device name / versions / limits / every device extension and the candidate extensions of the
// second backend plan. Query only: enables nothing, changes no device creation path.
void zihao_step1_probe(void);

// present boundary (vk_present_now): the game's passes since the previous present are the frame that ends.
void zihao_step1_frame_begin(uint64_t frame_no);
void zihao_step1_frame_end(void);
int zihao_step1_frame_presented(void);  // frames ended so far

// a render pass (vk_exec_init's begin_pass, after vk_begin_rendering_ex accepted it) and its end
void zihao_step1_pass_begin(const ZihaoPassDesc *d);
void zihao_step1_pass_end(void);
int zihao_step1_pass_cur(void);  // the pass being recorded, -1: none
int zihao_step1_frame_passes(void);  // passes recorded in this frame so far: the index the next pass_begin gets

// one draw actually issued into the current pass: attachments written (bit k colour slot k, ZIHAO_DEPTH_BIT)
// and the program id (hash of the stage code addresses)
void zihao_step1_pass_draw(uint32_t written, uint64_t prog);

// in-pass clear of whole attachments: same mask as zihao_step1_pass_draw's written
void zihao_step1_pass_write(uint32_t mask);

// a texture the current draw reads: res id, ZihaoReadKind, shader texture index (deduplicated per pass)
void zihao_step1_pass_read(uint64_t res, uint8_t kind, uint8_t slot);

// out-of-pass accesses of the current frame
void zihao_step1_frame_copy(uint64_t src, uint64_t dst);
void zihao_step1_frame_access(uint64_t res, int write);

// resource id: (image identity, view setmask, min layer, layer count, base mip, mip count, format, kind) -> 64 bit
uint64_t zihao_step1_res_hash(uint64_t image, uint32_t setmask, uint32_t min_layer, uint32_t num_layers, uint32_t base_level,
                              uint32_t levels, uint32_t fmt, uint32_t kind);

// VkFormat -> ZihaoFmt (ZIHAO_FMT_UNKNOWN when the format is not one of the plan's)
uint8_t zihao_step1_fmt_vk(uint32_t vkfmt);
// same, and logs a format the table does not know once (VkFormat number, so "?" in a report can be identified)
uint8_t zihao_step1_fmt_vk_log(uint32_t vkfmt);

// exec.c split_long_pass: one time-driven submission split of a long pass happened this frame (frame summary: splits)
void zihao_step1_stat_split(void);

#ifdef __cplusplus
}
#endif