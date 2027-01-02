// MLN - native graphics layer between the game and Vulkan (game -> MLN API / pre-encoded command buffers ->
// Vulkan/Maleoon -> GPU).  Nothing here goes through NVIDIA's NVN or through the legacy NVN HLE/exec path.
//
// v1 (M2-b, 2026-12-24): the typed op stream of MlnCmdBuffer now covers the whole recorded call surface measured
// in M1 (196 nvn* symbols; 45% of steady-state calls are command-buffer recording): program/state binding, uniform/
// storage/texture/deferred-texture bindings, vertex buffers/attribs/streams, render targets, dynamic state, draw/
// dispatch/copy/clear/barrier, CallCommands (nested pre-encoded buffers), counters, tiled-cache hints, scratch.
//
// Finalize bakes the op stream into DrawItem / PassNode arrays (per-draw index, not state copies: lowering walks
// the typed ops in order with a pipeline cache; the bake exists for validation, counting and pass reordering).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../hle.h"  // HostFn, LOG (rt.h)
#include "mln_obj.h"    // MLN object model & state blocks (M2-a value types)

#ifdef __cplusplus
extern "C" {
#endif

#define MLN_MAX_BIND_SETS 8
#define MLN_MAX_COLOR_ATTACH 8
#define MLN_PUSH_CONST_MAX 64

// completed in later slices (M2-c lowering / ABI shims):
typedef struct MlnQueue MlnQueue;
typedef struct MlnWindow MlnWindow;
typedef struct MlnBindingSet MlnBindingSet;
typedef struct MlnPipeline MlnPipeline;
typedef struct MlnImageView MlnImageView;

// ---------------------------------------------------------------- render pass description (baked per pass)

enum { MLN_LOAD_OP_LOAD = 0, MLN_LOAD_OP_CLEAR = 1, MLN_LOAD_OP_DONT_CARE = 2 };  // mirror VkAttachmentLoadOp
enum { MLN_STORE_OP_STORE = 0, MLN_STORE_OP_DONT_CARE = 1 };                        // mirror VkAttachmentStoreOp

typedef struct MlnAttachment {
    MlnTexture *texture;
    MlnTextureView view;
    uint8_t has_view;
    uint8_t resolve;
    uint8_t _pad[2];
    uint32_t format;
    uint32_t load_op, store_op;
    float clear[4];
} MlnAttachment;

typedef struct MlnPassDesc {
    MlnAttachment color[MLN_MAX_COLOR_ATTACH];
    MlnAttachment depth;
    uint32_t color_count;
    uint8_t has_depth;
    uint8_t _pad[3];
    uint32_t width, height, layers, samples;
} MlnPassDesc;

typedef struct MlnRenderTargets {
    uint32_t color_count;
    uint8_t color_has_view[MLN_MAX_COLOR_ATTACH];
    uint8_t depth_has_view;
    uint8_t _pad[2];
    MlnTexture *color[MLN_MAX_COLOR_ATTACH];
    MlnTextureView color_view[MLN_MAX_COLOR_ATTACH];
    MlnTexture *depth;
    MlnTextureView depth_view;
} MlnRenderTargets;

// ---------------------------------------------------------------- typed ops

enum MlnOpCode {
    MLN_OP_NOP = 0,
    MLN_OP_BIND_PIPELINE,
    MLN_OP_BIND_SET,
    MLN_OP_PUSH_CONSTANTS,
    MLN_OP_BEGIN_PASS,
    MLN_OP_END_PASS,
    MLN_OP_SET_VIEWPORT,
    MLN_OP_SET_SCISSOR,
    MLN_OP_DRAW,
    MLN_OP_DRAW_INDEXED,
    MLN_OP_DISPATCH,
    MLN_OP_CLEAR,
    MLN_OP_COPY,
    MLN_OP_BARRIER,
    // ---- M2-b additions: the observed recording surface
    MLN_OP_CALL,  // nested pre-encoded command buffer (nvnCommandBufferCallCommands, ~48 calls/frame)
    MLN_OP_BIND_PROGRAM,
    MLN_OP_BIND_UNIFORM,
    MLN_OP_BIND_STORAGE,
    MLN_OP_BIND_TEXTURE,
    MLN_OP_BIND_TEXTURES_DEFERRED,  // handles read at draw time from guest memory
    MLN_OP_BIND_VERTEX_BUFFER,
    MLN_OP_SET_VERTEX_ATTRIBS,
    MLN_OP_SET_VERTEX_STREAMS,
    MLN_OP_SET_BLEND_STATE,
    MLN_OP_SET_COLOR_STATE,
    MLN_OP_SET_CHANNEL_MASK_STATE,
    MLN_OP_SET_DEPTH_STENCIL_STATE,
    MLN_OP_SET_POLYGON_STATE,
    MLN_OP_SET_MULTISAMPLE_STATE,
    MLN_OP_SET_RENDER_TARGETS,
    MLN_OP_SET_DEPTH_RANGE,
    MLN_OP_SET_BLEND_COLOR,
    MLN_OP_SET_STENCIL_REF,
    MLN_OP_SET_STENCIL_MASK,
    MLN_OP_SET_STENCIL_VALUE_MASK,
    MLN_OP_SET_DEPTH_BOUNDS,
    MLN_OP_SET_POLYGON_OFFSET,
    MLN_OP_SET_LINE_WIDTH,
    MLN_OP_SET_POINT_SIZE,
    MLN_OP_SET_DEPTH_CLAMP,
    MLN_OP_SET_RASTERIZER_DISCARD,
    MLN_OP_SET_TEXTURE_POOL,
    MLN_OP_SET_SAMPLER_POOL,
    MLN_OP_REPORT_COUNTER,
    MLN_OP_RESET_COUNTER,
    MLN_OP_SET_TILED_CACHE,
    MLN_OP_SET_SCRATCH_MEMORY,
    MLN_OP_UPDATE_UNIFORM,
    // ---- M2-b slice 4: in-pass clear + counter fidelity for the real recording surface
    MLN_OP_CLEAR_COLOR,          // nvnCommandBufferClearColor(index, color[4], mask)
    MLN_OP_CLEAR_DEPTH_STENCIL,  // nvnCommandBufferClearDepthStencil
    MLN_OP_CLEAR_TEXTURE,        // nvnCommandBufferClearTexture(tex, view, region, color, mask)
    MLN_OP_COPY_BUFFER_TO_TEXTURE,  // nvnCommandBufferCopyBufferToTexture(buffer, tex, view, region)
    MLN_OP_COUNT
};

// Every op payload starts with MlnOpHdr so that all union members share the same header layout at offset 0.
typedef struct MlnOpHdr { uint16_t code; uint16_t flags; uint32_t size; } MlnOpHdr;

typedef struct MlnOpBindPipeline { MlnOpHdr hdr; MlnPipeline *pipeline; } MlnOpBindPipeline;
typedef struct MlnOpBindSet { MlnOpHdr hdr; uint32_t index; uint32_t _pad; MlnBindingSet *set; } MlnOpBindSet;
typedef struct MlnOpPushConstants { MlnOpHdr hdr; uint32_t offset, size; uint8_t data[MLN_PUSH_CONST_MAX]; } MlnOpPushConstants;
typedef struct MlnOpBeginPass { MlnOpHdr hdr; uint32_t desc_index; } MlnOpBeginPass;
typedef struct MlnOpViewport { MlnOpHdr hdr; float vx, vy, vw, vh; float min_depth, max_depth; } MlnOpViewport;
typedef struct MlnOpScissor { MlnOpHdr hdr; int32_t sx, sy, sw, sh; } MlnOpScissor;
typedef struct MlnOpDraw { MlnOpHdr hdr; uint32_t mode; uint32_t first_vertex, vertex_count, first_instance, instance_count; } MlnOpDraw;
typedef struct MlnOpDrawIndexed { MlnOpHdr hdr; uint32_t mode, index_type; uint64_t index_addr; uint32_t index_count, instance_count; int32_t vertex_offset; uint32_t base_instance; } MlnOpDrawIndexed;
typedef struct MlnOpDispatch { MlnOpHdr hdr; uint32_t gx, gy, gz; } MlnOpDispatch;
typedef struct MlnOpClear { MlnOpHdr hdr; uint32_t aspect; float color[4]; float depth; uint32_t stencil; } MlnOpClear;
typedef struct MlnOpCopy { MlnOpHdr hdr; uint32_t kind; uint32_t _pad; void *src, *dst; uint64_t ox, oy, ow, oh, od; } MlnOpCopy;
typedef struct MlnOpBarrier { MlnOpHdr hdr; uint32_t src_stage, dst_stage, src_access, dst_access; } MlnOpBarrier;

struct MlnCmdBuffer;  // fwd

typedef struct MlnOpCallS { MlnOpHdr hdr; struct MlnCmdBuffer *sub; } MlnOpCallS;
typedef struct MlnOpBindProgram { MlnOpHdr hdr; MlnProgram *program; } MlnOpBindProgram;
typedef struct MlnOpBindUniform { MlnOpHdr hdr; uint32_t stage, slot; uint32_t size, _pad; uint64_t addr; } MlnOpBindUniform;
typedef struct MlnOpBindStorageS { MlnOpHdr hdr; uint32_t stage, slot; uint32_t size, _pad; uint64_t addr; } MlnOpBindStorageS;
typedef struct MlnOpBindTexture { MlnOpHdr hdr; uint32_t stage, slot, handle, _pad2; MlnTexture *texture; MlnTextureView view; uint8_t has_view; uint8_t _pad[7]; MlnSampler *sampler; } MlnOpBindTexture;
typedef struct MlnOpBindTexDeferred { MlnOpHdr hdr; uint32_t stage, first, count, _pad; uint64_t guest_handles; } MlnOpBindTexDeferred;
typedef struct MlnOpBindVertexBuffer { MlnOpHdr hdr; uint32_t stream, size, stride, _pad; uint64_t addr; } MlnOpBindVertexBuffer;
typedef struct MlnOpSetVertexAttribs { MlnOpHdr hdr; uint32_t first_index, count; } MlnOpSetVertexAttribs;  // into cb->attrib_snap
typedef struct MlnOpSetVertexStreams { MlnOpHdr hdr; uint32_t first_index, count; } MlnOpSetVertexStreams;  // into cb->stream_snap
typedef struct MlnOpSetBlendState { MlnOpHdr hdr; MlnBlendState state; } MlnOpSetBlendState;
typedef struct MlnOpSetColorState { MlnOpHdr hdr; MlnColorState state; } MlnOpSetColorState;
typedef struct MlnOpSetChannelMask { MlnOpHdr hdr; MlnChannelMaskState state; } MlnOpSetChannelMask;
typedef struct MlnOpSetDepthStencil { MlnOpHdr hdr; MlnDepthStencilState state; } MlnOpSetDepthStencil;
typedef struct MlnOpSetPolygon { MlnOpHdr hdr; MlnPolygonState state; } MlnOpSetPolygon;
typedef struct MlnOpSetMultisample { MlnOpHdr hdr; MlnMultisampleState state; } MlnOpSetMultisample;
typedef struct MlnOpSetRenderTargets { MlnOpHdr hdr; uint32_t rt_index; } MlnOpSetRenderTargets;  // into cb->rts
typedef struct MlnOpDepthRange { MlnOpHdr hdr; float near_z, far_z; } MlnOpDepthRange;
typedef struct MlnOpBlendColor { MlnOpHdr hdr; float color[4]; } MlnOpBlendColor;
typedef struct MlnOpU32 { MlnOpHdr hdr; uint32_t v; uint32_t _pad; } MlnOpU32;
typedef struct MlnOpDepthBounds { MlnOpHdr hdr; float min_d, max_d; } MlnOpDepthBounds;
typedef struct MlnOpPolygonOffset { MlnOpHdr hdr; float units, scale, clamp; } MlnOpPolygonOffset;
typedef struct MlnOpF32 { MlnOpHdr hdr; float v; uint32_t _pad; } MlnOpF32;
typedef struct MlnOpPtr { MlnOpHdr hdr; void *ptr; } MlnOpPtr;
typedef struct MlnOpCounter { MlnOpHdr hdr; uint32_t slot, mode; uint64_t addr; } MlnOpCounter;
typedef struct MlnOpTiledCache { MlnOpHdr hdr; uint32_t action, tile_w, tile_h, _pad; } MlnOpTiledCache;
typedef struct MlnOpScratch { MlnOpHdr hdr; uint32_t _pad, size; uint64_t addr; } MlnOpScratch;
// b77: owned = record-time copy of the payload (legacy record_copy(CMD_UPDATE_UNIFORM_BUFFER)); src is only the
// original guest pointer and must not be read at lowering time (the frame's later updates have overwritten it).
typedef struct MlnOpUpdateUniform { MlnOpHdr hdr; uint64_t dst_addr; uint32_t size, _pad; const void *src; void *owned; } MlnOpUpdateUniform;
typedef struct MlnOpClearColor { MlnOpHdr hdr; uint32_t index, mask; float color[4]; } MlnOpClearColor;
typedef struct MlnOpClearDepthStencil { MlnOpHdr hdr; uint32_t depth_enable, stencil_value, stencil_mask, kind; float depth; uint32_t _pad; } MlnOpClearDepthStencil;
typedef struct MlnOpClearTexture { MlnOpHdr hdr; MlnTexture *texture; MlnTextureView view; uint8_t has_view; uint8_t _pad[7]; uint32_t mask; int32_t region[6]; float color[4]; } MlnOpClearTexture;
typedef struct MlnOpCopyBufferToTexture { MlnOpHdr hdr; uint64_t src; MlnTexture *texture; MlnTextureView view; uint8_t has_view; uint8_t _pad[7]; int32_t region[6]; uint64_t row_stride, image_stride; } MlnOpCopyBufferToTexture;

typedef union MlnOp {
    MlnOpHdr hdr;
    MlnOpBindPipeline bind_pipeline;
    MlnOpBindSet bind_set;
    MlnOpPushConstants push_constants;
    MlnOpBeginPass begin_pass;
    MlnOpViewport viewport;
    MlnOpScissor scissor;
    MlnOpDraw draw;
    MlnOpDrawIndexed draw_indexed;
    MlnOpDispatch dispatch;
    MlnOpClear clear;
    MlnOpCopy copy;
    MlnOpBarrier barrier;
    MlnOpCallS call;
    MlnOpBindProgram bind_program;
    MlnOpBindUniform bind_uniform;
    MlnOpBindStorageS bind_storage;
    MlnOpBindTexture bind_texture;
    MlnOpBindTexDeferred bind_tex_deferred;
    MlnOpBindVertexBuffer bind_vertex_buffer;
    MlnOpSetVertexAttribs set_vertex_attribs;
    MlnOpSetVertexStreams set_vertex_streams;
    MlnOpSetBlendState set_blend_state;
    MlnOpSetColorState set_color_state;
    MlnOpSetChannelMask set_channel_mask;
    MlnOpSetDepthStencil set_depth_stencil;
    MlnOpSetPolygon set_polygon;
    MlnOpSetMultisample set_multisample;
    MlnOpSetRenderTargets set_render_targets;
    MlnOpDepthRange depth_range;
    MlnOpBlendColor blend_color;
    MlnOpU32 u32;
    MlnOpDepthBounds depth_bounds;
    MlnOpPolygonOffset polygon_offset;
    MlnOpF32 f32;
    MlnOpPtr ptr;
    MlnOpCounter counter;
    MlnOpTiledCache tiled_cache;
    MlnOpScratch scratch;
    MlnOpUpdateUniform update_uniform;
    MlnOpClearColor clear_color;
    MlnOpClearDepthStencil clear_depth_stencil;
    MlnOpClearTexture clear_texture;
    MlnOpCopyBufferToTexture copy_buffer_to_texture;
} MlnOp;

// ---------------------------------------------------------------- baked results

#define MLN_DRAW_FLAG_INDEXED 1u
#define MLN_PASS_FLAG_IMPLICIT_END 1u

typedef struct MlnDrawItem {
    MlnPipeline *pipeline;
    MlnBindingSet *sets[MLN_MAX_BIND_SETS];
    const uint8_t *push;
    uint32_t push_size;
    uint32_t flags;
    uint32_t op_index;   // index of the DRAW / DRAW_INDEXED op in cb->ops
    uint32_t mode;       // NVN draw primitives type carried until lowering
    uint32_t index_type; // indexed only: 0 = u8, 1 = u16, 2 = u32 (NVN index type)
    uint64_t index_addr; // indexed only: GPU address of the index data
    uint32_t first_vertex, vertex_count, first_instance, instance_count;
    uint32_t index_count, first_index;
    int32_t vertex_offset;
    uint32_t base_instance;
    uint32_t pass_index;  // 0xffffffff if outside a pass
} MlnDrawItem;

typedef struct MlnPassNode {
    MlnPassDesc desc;
    uint32_t first_op, end_op;
    uint32_t first_draw, draw_count;
    uint32_t flags;
} MlnPassNode;

typedef struct MlnCmdShadowTex {
    const void *texture;
    const void *sampler;
    uint32_t handle;
    uint8_t has_view, valid;
    MlnTextureView view;
} MlnCmdShadowTex;
typedef struct MlnCmdShadow {
    const void *program;
    uint8_t program_v;
    struct { uint64_t addr; uint32_t size; uint8_t v; } uni[2][32], ssbo[2][32];
    struct { uint64_t addr; uint32_t size, stride; uint8_t v; } vb[16];
    MlnCmdShadowTex tex[2][32];
} MlnCmdShadow;
typedef struct MlnCmdBuffer {
    MlnCmdShadow sh;  // b357: recording-time shadow state for skipping redundant binds
    MlnOp *ops;
    uint32_t op_count, op_cap;
    MlnDrawItem *draws;
    uint32_t draw_count, draw_cap;
    MlnPassNode *passes;
    uint32_t pass_count, pass_cap;
    MlnPassDesc *pass_descs;  // side table referenced by MLN_OP_BEGIN_PASS.desc_index
    uint32_t pass_desc_count, pass_desc_cap;
    MlnRenderTargets *rts;  // side table referenced by MLN_OP_SET_RENDER_TARGETS.rt_index
    uint32_t rt_count, rt_cap;
    MlnVertexAttribState *attrib_snap;  // side table referenced by MLN_OP_SET_VERTEX_ATTRIBS
    uint32_t attrib_snap_count, attrib_snap_cap;
    MlnVertexStreamState *stream_snap;  // side table referenced by MLN_OP_SET_VERTEX_STREAMS
    uint32_t stream_snap_count, stream_snap_cap;
    struct MlnCmdBuffer *sub_clones;  // snapshots taken by CallCommands (freed with this buffer)
    struct MlnCmdBuffer *link;        // owner's clone list link
    uint32_t dropped_ops;
    uint64_t content_gen;
    uint64_t copy_row_stride, copy_image_stride;  // nvnCommandBufferSetCopyRowStride/SetCopyImageStride (0 = packed)
    bool recording, finalized;
    uint32_t refs;  // b336: refcount for immutable snapshots (CALL children are shared instead of deep-copied)
    uint32_t sealed_op_count;  // b338: op count of the last frozen recording (GetCommandMemoryUsed after EndRecording)
} MlnCmdBuffer;

// ---------------------------------------------------------------- backend switch (mln_backend.c)

enum { MLN_BACKEND_NVN = 0, MLN_BACKEND_MLN = 1 };
void mln_backend_init(void);
int mln_backend_active(void);
const char *mln_backend_name(void);
const char *mln_lowering_name(void);  // perf overlay tag: NVN (legacy) / Vulkan (MLN->Vulkan) / Mln (direct Maleoon)

// b680: the three graphics modes one HAP carries, kept independent of each other:
//   MLN_MODE_NVN    LARECOMP_BACKEND=nvn (default)       legacy NVN HLE -> exec.c -> Vulkan
//   MLN_MODE_VULKAN LARECOMP_BACKEND=mln                 MLN front end -> mln_vk.c Vulkan lowering ONLY.
//                                                        No Maleoon / direct code runs: mln_gfx_mode_direct()==0,
//                                                        mlnDirectShadowEnabled()==0, mlnDirectPresentEnabled()==0,
//                                                        LARECOMP_MLN_DIRECT_* knobs are not consulted, libmaleoon is not loaded.
//   MLN_MODE_MLN    + LARECOMP_MLN_IMPL=direct            MLN front end -> mln_maleoon.cpp direct Maleoon lowering;
//                                                        that is the presented image (mlnDirectPresentEnabled()).
//                                                        The Vulkan lowering MAY run alongside as a debug shadow frame,
//                                                        selected by mln_vk_shadow_level() (LARECOMP_MLN_VK_SHADOW).
enum { MLN_MODE_NVN = 0, MLN_MODE_VULKAN = 1, MLN_MODE_MLN = 2 };
int mln_gfx_mode(void);
int mln_gfx_mode_direct(void);  // 1 only in MLN_MODE_MLN
// mln mode only - how much of the Vulkan lowering (mln_vk.c) runs as the debug shadow frame next to the direct renderer:
//   1 = full Vulkan lowering (graphics + compute), the default; LARECOMP_MLN_VK_SHADOW=1/on
//   0 = off, direct only (the Vulkan device/swapchain/present bridge stays); LARECOMP_MLN_VK_SHADOW=0/off
//   2 = Vulkan compute only (graphics lowering hooks are no-ops); LARECOMP_MLN_VK_SHADOW=compute/2
// Legacy alias: LARECOMP_MLN_DIRECT_ONLY=1 -> 0 (off), =2 -> 2 (compute).  vulkan/nvn modes always return 1
// (their Vulkan lowering is the main renderer, not a shadow).
int mln_vk_shadow_level(void);

// ---------------------------------------------------------------- ABI hook (mln_abi.c)

int mln_abi_available(void);
void mln_abi_env_changed(void);
HostFn mln_hle_lookup(const char *name);

// ---------------------------------------------------------------- command buffer (mln_cmd.c)

MlnCmdBuffer *mlnCmdBufferCreate(void);
void mlnCmdBufferDestroy(MlnCmdBuffer *cb);
void mlnCmdBufferBegin(MlnCmdBuffer *cb);
void mlnCmdBufferEnd(MlnCmdBuffer *cb);
void mlnCmdBufferReset(MlnCmdBuffer *cb);
uint64_t mlnCmdBufferGen(const MlnCmdBuffer *cb);
const char *mlnOpName(uint32_t code);
int mlnCmdSelftest(void);

// v0 ops
void mlnCmdBindPipeline(MlnCmdBuffer *cb, MlnPipeline *pipeline);
void mlnCmdBindSet(MlnCmdBuffer *cb, uint32_t index, MlnBindingSet *set);
void mlnCmdPushConstants(MlnCmdBuffer *cb, uint32_t offset, const void *data, uint32_t size);
void mlnCmdBeginPass(MlnCmdBuffer *cb, const MlnPassDesc *desc);
void mlnCmdEndPass(MlnCmdBuffer *cb);
void mlnCmdSetViewport(MlnCmdBuffer *cb, float x, float y, float w, float h, float min_depth, float max_depth);
void mlnCmdSetScissor(MlnCmdBuffer *cb, int32_t x, int32_t y, int32_t w, int32_t h);
void mlnCmdDraw(MlnCmdBuffer *cb, uint32_t mode, uint32_t first_vertex, uint32_t vertex_count, uint32_t first_instance, uint32_t instance_count);
void mlnCmdDrawIndexed(MlnCmdBuffer *cb, uint32_t mode, uint32_t index_type, uint64_t index_addr, uint32_t index_count, uint32_t instance_count, int32_t vertex_offset, uint32_t base_instance);
void mlnCmdDispatch(MlnCmdBuffer *cb, uint32_t gx, uint32_t gy, uint32_t gz);
void mlnCmdClear(MlnCmdBuffer *cb, uint32_t aspect, const float color[4], float depth, uint32_t stencil);
void mlnCmdCopy(MlnCmdBuffer *cb, uint32_t kind, void *src, void *dst, uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint64_t d);
void mlnCmdBarrier(MlnCmdBuffer *cb, uint32_t src_stage, uint32_t dst_stage, uint32_t src_access, uint32_t dst_access);

// M2-b ops (the observed recording surface)
void mlnCmdCall(MlnCmdBuffer *cb, MlnCmdBuffer *sub);
void mlnCmdBindProgram(MlnCmdBuffer *cb, MlnProgram *program);
void mlnCmdBindUniform(MlnCmdBuffer *cb, uint32_t stage, uint32_t slot, uint64_t addr, uint32_t size);
void mlnCmdBindStorage(MlnCmdBuffer *cb, uint32_t stage, uint32_t slot, uint64_t addr, uint32_t size);
void mlnCmdBindTexture(MlnCmdBuffer *cb, uint32_t stage, uint32_t slot, MlnTexture *texture, const MlnTextureView *view, bool has_view, uint32_t handle, const MlnSampler *sampler);
void mlnCmdBindTexturesDeferred(MlnCmdBuffer *cb, uint32_t stage, uint32_t first, uint32_t count, uint64_t guest_handle_array);
void mlnCmdBindVertexBuffer(MlnCmdBuffer *cb, uint32_t stream, uint64_t addr, uint32_t size, uint32_t stride);
void mlnCmdSetVertexAttribs(MlnCmdBuffer *cb, uint32_t count, const MlnVertexAttribState *a);
void mlnCmdSetVertexStreams(MlnCmdBuffer *cb, uint32_t count, const MlnVertexStreamState *s);
void mlnCmdSetBlendState(MlnCmdBuffer *cb, const MlnBlendState *s);
void mlnCmdSetColorState(MlnCmdBuffer *cb, const MlnColorState *s);
void mlnCmdSetChannelMaskState(MlnCmdBuffer *cb, const MlnChannelMaskState *s);
void mlnCmdSetDepthStencilState(MlnCmdBuffer *cb, const MlnDepthStencilState *s);
void mlnCmdSetPolygonState(MlnCmdBuffer *cb, const MlnPolygonState *s);
void mlnCmdSetMultisampleState(MlnCmdBuffer *cb, const MlnMultisampleState *s);
void mlnCmdSetRenderTargets(MlnCmdBuffer *cb, const MlnRenderTargets *rt);
void mlnCmdSetDepthRange(MlnCmdBuffer *cb, float near_z, float far_z);
void mlnCmdSetBlendColor(MlnCmdBuffer *cb, const float color[4]);
void mlnCmdSetStencilRef(MlnCmdBuffer *cb, uint32_t ref);
void mlnCmdSetStencilMask(MlnCmdBuffer *cb, uint32_t mask);
void mlnCmdSetStencilValueMask(MlnCmdBuffer *cb, uint32_t mask);
void mlnCmdSetDepthBounds(MlnCmdBuffer *cb, float min_depth, float max_depth);
void mlnCmdSetPolygonOffset(MlnCmdBuffer *cb, float units, float scale, float clamp);
void mlnCmdSetLineWidth(MlnCmdBuffer *cb, float width);
void mlnCmdSetPointSize(MlnCmdBuffer *cb, float size);
void mlnCmdSetDepthClamp(MlnCmdBuffer *cb, bool enable);
void mlnCmdSetRasterizerDiscard(MlnCmdBuffer *cb, bool enable);
void mlnCmdSetTexturePool(MlnCmdBuffer *cb, void *pool);
void mlnCmdSetSamplerPool(MlnCmdBuffer *cb, void *pool);
void mlnCmdReportCounter(MlnCmdBuffer *cb, uint32_t slot, uint32_t mode);
void mlnCmdReportCounterAt(MlnCmdBuffer *cb, uint32_t type, uint64_t out_addr);
void mlnCmdResetCounter(MlnCmdBuffer *cb, uint32_t slot);
void mlnCmdSetTiledCache(MlnCmdBuffer *cb, uint32_t action, uint32_t tile_w, uint32_t tile_h);
void mlnCmdSetScratchMemory(MlnCmdBuffer *cb, uint64_t addr, uint32_t size);
void mlnCmdUpdateUniform(MlnCmdBuffer *cb, uint64_t dst_addr, const void *src, uint32_t size);
void mlnCmdClearColor(MlnCmdBuffer *cb, uint32_t index, const float color[4], uint32_t mask);
void mlnCmdClearDepthStencil(MlnCmdBuffer *cb, uint32_t depth_enable, float depth, uint32_t stencil_value, uint32_t stencil_mask);
void mlnCmdClearTexture(MlnCmdBuffer *cb, MlnTexture *texture, const MlnTextureView *view, bool has_view, const int32_t region[6], const float color[4], uint32_t mask);
void mlnCmdCopyBufferToTexture(MlnCmdBuffer *cb, uint64_t src, MlnTexture *texture, const MlnTextureView *view, bool has_view, const int32_t region[6]);
void mlnCmdSetCopyRowStride(MlnCmdBuffer *cb, uint64_t stride);
void mlnCmdSetCopyImageStride(MlnCmdBuffer *cb, uint64_t stride);

// Snapshot a nested pre-encoded list for CallCommands (legacy copies the sub-list's contents at call time: BOTW
// re-records sub-lists before the parent is submitted).  The clone is owned by `owner` and freed on reset/destroy.
MlnCmdBuffer *mlnCmdBufferTakeSnapshot(MlnCmdBuffer *owner, const MlnCmdBuffer *src);
// b117: immutable copy of a recorded list (EndRecording handle).  Returns a holder whose sub_clones is the clone tree;
// destroy the holder with mlnCmdBufferDestroy.
MlnCmdBuffer *mlnCmdBufferFreeze(MlnCmdBuffer *src);

void mln_trace_note(const char *name, Cpu *c);
void mln_trace_dump_tail(int n);  // (mln_abi.c: crash-time dump of the MLN call ring)
void mln_trace_zero_ret(const char *name, Cpu *c);  // (mln_abi.c: log pointer-returning shims that answer 0)  // (mln_abi.c: MLN-mode call ledger + argument ring, LARECOMP_MLN_TRACE=1)

#ifdef __cplusplus
}
#endif