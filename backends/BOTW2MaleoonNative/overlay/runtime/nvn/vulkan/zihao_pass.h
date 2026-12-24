// zihao_pass.h - Zihao (the purple-hair brush), the second backend for BOTW: the multi-subpass render-pass plan.
//
// zihao_graph says which consecutive passes of a frame can be subpasses of one render pass (ZihaoGroup). This
// module turns one group into the tables a VkRenderPass + VkFramebuffer and the subpass shaders need, still without
// Vulkan:
//   - attachments: the distinct images of the group (colour in order of appearance, depth when first seen), their
//     format, bytes per pixel and the storeOp after the merge: DONT_CARE when zihao_group_discardable() says nothing
//     after the group loads, reads or touches the image. One image bound to several colour slots of a pass is one
//     attachment (the later slots are left ZIHAO_PLAN_ATT_NONE and the plan gets ZIHAO_GAP_DUP_SLOT: not executable);
//     the same res with two formats / kinds is refused (why says which);
//   - subpasses: per subpass the attachment index of each colour slot, the depth attachment index, and the input
//     attachments: the colour images of EARLIER subpasses this subpass reads as subpassLoad (ZIHAO_READ_FETCH), in
//     the order the shader's input_attachment_index counts them. zihao_plan_input() maps a resource to that index,
//     which is what ZihaoFetch.att in zihao_glsl_input_att() wants. A read of the subpass's own colour attachment
//     (feedback) is not planned here: the plan gets ZIHAO_GAP_FEEDBACK and is analysis-only;
//   - executable or not: a plan built for a MAYBE group (sRGB input attachment pending the Maleoon probe, feedback
//     reads, an attachment rewritten by two subpasses, two depth images, MSAA, duplicate colour slots, viewport or
//     scissor differences) is for reports and ranking only. ZihaoPlan.missing names the semantics the plan does not
//     express and ZihaoPlan.executable is 1 only for a SURE group with nothing missing. zihao_plan_build_executable()
//     is the gate an executor must use: it fails with a reason for every MAYBE group;
//   - a text dump for the log.
// Plain C, no Vulkan and no runtime headers. The executor's Vulkan half (later) maps ZihaoPlanAtt.res to an image
// view and fills VkRenderPassCreateInfo from the attachment indices.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "zihao_graph.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZIHAO_PLAN_MAX_ATT 12     // distinct attachments of one merged render pass (8 colour + depth)
#define ZIHAO_PLAN_ATT_NONE 0xFF  // an empty colour slot / no depth
#define ZIHAO_PLAN_MAX_DEP 32     // subpass dependency entries (earlier subpass, attachment)

// what a plan does not express (ZihaoPlan.missing): analysis-only until the bit is cleared by an implementation
enum {
    ZIHAO_GAP_SRGB = 1u << 0,        // sRGB colour attachment read as an input attachment (Maleoon probe pending)
    ZIHAO_GAP_FEEDBACK = 1u << 1,    // a subpass reads its own colour attachment (same-subpass feedback: not planned)
    ZIHAO_GAP_REWRITE = 1u << 2,     // an attachment is written by two subpasses: the plan lists them as subpass
                                     // dependencies (ZihaoPlanSub.dep_kind & ZIHAO_DEP_REWRITE), still not executable
    ZIHAO_GAP_DEPTH_DIFF = 1u << 3,  // the group uses more than one depth image (depth test semantics per subpass)
    ZIHAO_GAP_MSAA = 1u << 4,        // multisampled attachments
    ZIHAO_GAP_DUP_SLOT = 1u << 5,    // one image in several colour slots of a pass: which slot stays bound is unknown
    ZIHAO_GAP_FMT = 1u << 6,         // the same res with two formats / kinds across the group
    ZIHAO_GAP_VIEW = 1u << 7,        // viewport / scissor differ or are MIXED (the plan assumes one rectangle)
    ZIHAO_GAP_OTHER = 1u << 8,       // a ZIHAO_WHY_* bit this table does not map: treat as not executable
};

// how a subpass writes an attachment (ZihaoPlanSub.write[] / write_depth): clears and draws apart, the executor
// needs to know whether a subpass rewrites with draws, only clears, or both
enum { ZIHAO_WRITE_DRAW = 1u << 0, ZIHAO_WRITE_CLEAR = 1u << 1 };

// a dependency of a subpass on an earlier subpass of the same group (ZihaoPlanSub.dep_*), by attachment
enum {
    ZIHAO_DEP_READ_AFTER_WRITE = 1u << 0,  // the subpass reads (input attachment) an attachment an earlier subpass wrote
    ZIHAO_DEP_REWRITE = 1u << 1,           // the subpass writes an attachment an earlier subpass wrote (WAW)
};

typedef struct ZihaoPlanAtt {
    uint64_t res;
    uint32_t vkfmt;    // the VkFormat the recorder saw (0: not recorded / unknown)
    uint8_t fmt;       // ZihaoFmt
    uint8_t depth;     // 1: depth / stencil attachment
    uint8_t store;     // ZihaoStoreOp after the merged render pass
    uint8_t bpp;       // bytes per pixel
    uint8_t load;      // ZihaoLoadOp with which the subpass that introduces the attachment binds it: the render pass's
                       // loadOp (clear value: the clear_* fields below, valid when load == ZIHAO_LOAD_CLEAR)
    uint8_t intro;     // the subpass that first uses the attachment (0: also the first subpass of the group)
    uint8_t use_mask;  // bit s: subpass s uses this attachment (as colour or depth)
    uint8_t pad_;
    float clear_color[4];
    float clear_depth;
    uint32_t clear_stencil;
} ZihaoPlanAtt;

typedef struct ZihaoPlanSub {
    uint8_t ncolor;                         // colour slots described (ZihaoPassDesc.ncolor)
    uint8_t color[ZIHAO_MAX_COLOR];         // slot -> attachment index, ZIHAO_PLAN_ATT_NONE: empty slot
    uint8_t depth;                          // attachment index, ZIHAO_PLAN_ATT_NONE: no depth / stencil
    uint8_t ninput;                         // input attachments (input_attachment_index = 0 .. ninput - 1)
    uint8_t input[ZIHAO_MAX_COLOR];         // input_attachment_index -> attachment index
    uint64_t input_res[ZIHAO_MAX_COLOR];    // ... and the resource at that index
    uint8_t write[ZIHAO_MAX_COLOR];         // slot k: ZIHAO_WRITE_* bits (what this subpass does to that attachment)
    uint8_t write_depth;                    // the depth / stencil attachment: ZIHAO_WRITE_* bits
    // the earlier subpasses this one depends on: an attachment both use (read after write via an input attachment,
    // or the attachment is rewritten). One entry per (earlier subpass, attachment), in subpass order.
    uint8_t ndep;
    uint8_t dep_sub[ZIHAO_PLAN_MAX_DEP];
    uint8_t dep_att[ZIHAO_PLAN_MAX_DEP];
    uint8_t dep_kind[ZIHAO_PLAN_MAX_DEP];   // ZIHAO_DEP_* bits
} ZihaoPlanSub;

typedef struct ZihaoPlan {
    int group;          // index in the graph's groups
    int first, count;   // the group's passes (pass first + s is subpass s)
    uint32_t width, height;
    int natt;
    ZihaoPlanAtt att[ZIHAO_PLAN_MAX_ATT];
    int nsub;
    ZihaoPlanSub sub[ZIHAO_MAX_SUBPASS];
    uint8_t view_kind, scissor_kind;  // ZihaoViewKind of subpass 0 (all subpasses agree: see zihao_can_join)
    ZihaoRect view, scissor;          // the rectangle (FULL: 0, 0, width, height)
    uint8_t rewrite;                  // 1: some attachment is written by more than one subpass (see sub[].dep_kind)
    uint8_t pad_[2];
    uint32_t missing;    // ZIHAO_GAP_*: semantics the plan does not express (0: none; analysis plans may have them)
    uint8_t executable;  // 1: SURE group and missing == 0 - what zihao_plan_build_executable() accepts
} ZihaoPlan;

// Build the plan of group `group` of a finished frame (after zihao_frame_end). Works for SURE and MAYBE groups (the
// latter for reports): check plan.executable / plan.missing before executing. false: why says what is wrong
// (no such group, more than 4 colour attachments after the first, the same res with two formats, ...)
bool zihao_plan_build(const ZihaoGraph *g, int group, ZihaoPlan *out, char *why, size_t whylen);

// The execution gate: builds the plan and accepts it only when the group is SURE and the plan expresses everything
// (executable == 1). Any MAYBE group is refused with the reason (group why / missing capabilities).
bool zihao_plan_build_executable(const ZihaoGraph *g, int group, ZihaoPlan *out, char *why, size_t whylen);

// the input_attachment_index of res in subpass `sub`, -1: res is not an input attachment of that subpass
int zihao_plan_input(const ZihaoPlan *pl, int sub, uint64_t res);

// "srgb|feedback|..." for a ZIHAO_GAP_* mask ("" for 0); returns the length written
size_t zihao_plan_gap_text(uint32_t bits, char *buf, size_t len);

// text dump for the log (ZihaoWriteFn: zihao_graph.h)
void zihao_plan_report(const ZihaoPlan *pl, ZihaoWriteFn fn, void *ctx);

#ifdef __cplusplus
}
#endif