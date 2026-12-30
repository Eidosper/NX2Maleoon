// MLN lowering, stage 1: the MLN typed op stream -> resolved Vulkan-level draw state + pipeline keys.
//
// This is the core of M2-c and it is deliberately free of Vulkan headers: lowering walks a finalized MlnCmdBuffer
// (following MLN_OP_CALL snapshots in recording order, exactly the order the GPU would consume them), maintains the
// complete MLN state (program, per-stage bindings, vertex input, render targets, fixed-function blocks, dynamic
// state), derives render scopes from SetRenderTargets + draw/clear boundaries, and interns a graphics/compute
// pipeline key per draw.  The result is handed to a small hook table (MlnLowerHooks): the Vulkan side (mln_vk.c)
// implements the hooks with real vkCmd* calls; the host selftest implements them with a recorder.  Nothing here
// touches NVN: op codes, objects and state blocks are MLN's own.
#pragma once
#include "mln.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MLN_LOWER_STAGES 8
#define MLN_LOWER_TEX_SLOTS 32
#define MLN_LOWER_UNI_SLOTS 16
#define MLN_LOWER_SSBO_SLOTS 16

typedef struct MlnLowerTexBind {
    MlnTexture *texture;
    MlnTextureView view;
    uint32_t handle;
    uint8_t has_view, valid;
    const MlnSampler *sampler;
    // b161: the bound texture object's own swizzle (from the pool slot; see MlnTexSlot.tex_swz)
    uint32_t tex_swz[4];
    uint8_t has_tex_swz;
    uint64_t sig;  // cached structure fingerprint (see lower_bind_tex), hashed by the Vulkan plan cache
} MlnLowerTexBind;

typedef struct MlnLowerBufBind {
    uint64_t addr;
    uint32_t size;
    uint8_t valid, _pad;
} MlnLowerBufBind;

typedef struct MlnLowerVb {
    uint64_t addr;
    uint32_t size;
    uint32_t stride;
    uint8_t bound, _pad[3];
} MlnLowerVb;

// Resolved per-draw state (Vulkan semantics; arrays indexed by raw stage slot = NVN stage enum & 7 until the
// Vulkan hook maps it).  Valid only inside the draw hook.
typedef struct MlnLowerState {
    MlnProgram *program;
    uint64_t bind_gen;  // b367: bumped by every uniform/storage/texture bind (plan struct-key memo key)
    MlnLowerTexBind tex[MLN_LOWER_STAGES][MLN_LOWER_TEX_SLOTS];
    MlnLowerBufBind uni[MLN_LOWER_STAGES][MLN_LOWER_UNI_SLOTS];
    MlnLowerBufBind ssbo[MLN_LOWER_STAGES][MLN_LOWER_SSBO_SLOTS];
    MlnLowerVb vb[MLN_MAX_VERTEX_STREAMS];
    float vp_x, vp_y, vp_w, vp_h;
    float depth_near, depth_far;
    int32_t sc_x, sc_y, sc_w, sc_h;
    float blend_const[4];
    // b199: NVN polygon offset (SET_POLYGON_OFFSET / polygon state offset enables) -> vkCmdSetDepthBias.  Legacy
    // applies it (exec.c st.poly_offset / st.poly[3] & 4); MLN dropped it before: BOTW terrain decals/LOD layers
    // and shadow-map draws lost their constant/slope bias (z-fighting and acne).
    float offset_units, offset_scale, offset_clamp;
    uint8_t offset_enables;
    uint32_t stencil_ref, stencil_read_mask, stencil_write_mask;
    // b66: nvn texture / sampler pool state (MlnDescPool*), set by SET_TEXTURE_POOL / SET_SAMPLER_POOL and persistent
    // across submits like legacy exec.c's st.tpool / st.spool.  Texture handles are resolved here at apply time,
    // not at record time in the shim.
    void *tpool, *spool;
    uint32_t tex_valid_mask[MLN_LOWER_STAGES];  // b354: bit q set once st->tex[s][q] has ever been bound (reset with state)
} MlnLowerState;

// Graphics pipeline key: every field that reaches VkGraphicsPipelineCreateInfo (dynamic states: viewport, scissor,
// blend constants, line width, polygon offset, depth bounds are excluded).
typedef struct MlnPipeKey {
    uint64_t program;
    uint8_t color_count, has_depth, samples, topology;
    uint8_t logic_op, blend_enable_mask, prim_restart, _pad0;
    uint32_t color_format[MLN_MAX_COLOR_ATTACH];
    uint32_t depth_format;
    uint8_t write_mask[MLN_MAX_COLOR_ATTACH];
    struct { uint8_t src_c, dst_c, src_a, dst_a, op_c, op_a, _p[2]; } blend[MLN_MAX_COLOR_ATTACH];
    uint8_t depth_test, depth_write, depth_func, stencil_test;
    uint8_t front_func, back_func, front_fail, front_zfail, front_zpass, back_fail, back_zfail, back_zpass;
    uint8_t cull, front_face, poly_mode, depth_clamp;
    uint8_t raster_discard, alpha_to_coverage, _pad1[2];
    uint32_t stencil_ref, stencil_read_mask, stencil_write_mask;
    uint16_t attrib_count, stream_count;
    uint32_t attrib_format[MLN_MAX_VERTEX_ATTRIBS];
    uint8_t attrib_stream[MLN_MAX_VERTEX_ATTRIBS];
    int32_t attrib_offset[MLN_MAX_VERTEX_ATTRIBS];
    uint32_t stream_stride[MLN_MAX_VERTEX_STREAMS];
    uint32_t stream_divisor[MLN_MAX_VERTEX_STREAMS];
    uint32_t stream_used_mask;
    uint32_t stream_maxoff[MLN_MAX_VERTEX_STREAMS];
    uint64_t hash;
} MlnPipeKey;

typedef struct MlnLowerDraw {
    uint32_t pipe_id;     // interned pipeline index (0xffffffff: no key / unsupported)
    uint32_t _pad;
    uint64_t pipe_hash;
    const MlnPipeKey *key;  // NULL for compute dispatch
    uint8_t indexed, index_type;  // index_type: 0 u8, 1 u16, 2 u32
    uint8_t _pad2[2];
    uint64_t index_addr;
    uint32_t mode;
    uint32_t first_vertex, vertex_count, first_instance, instance_count;
    uint32_t index_count, first_index;
    int32_t vertex_offset;
    uint32_t base_instance;
    uint32_t rt_index;    // render scope id (incremented per opened scope)
} MlnLowerDraw;

typedef struct MlnLowerHooks {
    void *user;
    void (*begin_render)(void *user, const MlnRenderTargets *rt, uint32_t scope_id);
    void (*end_render)(void *user, uint32_t scope_id);
    // b73: clears honour the current scissor (legacy exec.c clear(): VkRect2D rect = scissor_rect()) - the guest
    // clears sub-rectangles of a target (UI panes / layers); the hook gets the scissor state in target pixels.
    void (*clear_color)(void *user, uint32_t index, const float color[4], uint32_t mask, int32_t sx, int32_t sy, int32_t sw, int32_t sh);
    void (*clear_depth_stencil)(void *user, uint32_t depth_enable, float depth, uint32_t stencil, uint32_t stencil_mask,
                                int32_t sx, int32_t sy, int32_t sw, int32_t sh);
    void (*clear_texture)(void *user, MlnTexture *t, const MlnTextureView *v, bool has_view, const int32_t region[6],
                          const float color[4], uint32_t mask);
    void (*copy_buffer_to_texture)(void *user, uint64_t src, MlnTexture *t, const MlnTextureView *v, bool has_view,
                                   const int32_t region[6], uint64_t row_stride, uint64_t image_stride);
    void (*draw)(void *user, const MlnLowerDraw *d, const MlnLowerState *st);
    void (*dispatch)(void *user, uint64_t program, uint32_t gx, uint32_t gy, uint32_t gz, const MlnLowerState *st);
    void (*update_uniform)(void *user, uint64_t dst_addr, uint32_t size, const void *src);
    void (*report_counter)(void *user, uint32_t type, uint64_t addr);
    void (*barrier)(void *user, const MlnOpBarrier *b);
} MlnLowerHooks;

typedef struct MlnLowerStats {
    uint32_t draws, indexed_draws, scopes, pipelines, clears, dispatches, calls, counter_ops, update_uniforms;
    uint32_t unsupported;
    uint32_t texbinds, texdeferred;  // (b63 diagnostics) MLN_OP_BIND_TEXTURE / MLN_OP_BIND_TEXTURES_DEFERRED applied
} MlnLowerStats;

typedef struct MlnLowerer {
    MlnLowerState st;
    MlnLowerHooks hooks;
    MlnLowerStats stats;
    // recording-order sub-state
    uint32_t attrib_count;
    MlnVertexAttribState attribs[MLN_MAX_VERTEX_ATTRIBS];
    uint32_t stream_count;
    MlnVertexStreamState streams[MLN_MAX_VERTEX_STREAMS];
    MlnBlendState blend_cfg[MLN_MAX_COLOR_ATTACH];
    MlnColorState color_state;
    MlnChannelMaskState chmask;
    MlnDepthStencilState ds;
    MlnPolygonState poly;
    MlnMultisampleState ms;
    uint8_t depth_clamp, raster_discard, prim_restart;
    float offset_units, offset_scale, offset_clamp;
    float line_width, point_size;
    // render scope
    MlnRenderTargets cur_rt;
    // b246: effective render targets for the open scope.  Usually a copy of cur_rt, except when a draw samples the
    // depth image with depth test/write disabled: Vulkan forbids an image being both an attachment and a sampled
    // texture in one pass (feedback loop; Maleoon returns undefined values).  The depth attachment is dropped for
    // such a scope; its pipeline key is built without depth to match dynamic rendering.
    MlnRenderTargets scope_rt;
    uint8_t rt_valid, in_render, scope_drop_depth;
    uint32_t scope_id;
    uint32_t feedback_depth_drops;  // diagnostic: scopes opened with a sampled depth attachment dropped
    // pipeline interning
    MlnPipeKey *pipes;
    uint32_t pipe_count, pipe_cap;
    uint32_t *ht;  // open addressing, stores id+1, 0 empty
    uint32_t ht_cap;
} MlnLowerer;

void mlnLowererInit(MlnLowerer *L, const MlnLowerHooks *hooks);
void mlnLowererDestroy(MlnLowerer *L);
void mlnLowererResetState(MlnLowerer *L);  // new command list / submit: drops everything but the pipeline cache
uint32_t mlnLowerSubmit(MlnLowerer *L, MlnCmdBuffer *cb);  // returns stats.draws of this submit
const MlnPipeKey *mlnLowererPipe(const MlnLowerer *L, uint32_t id);
uint32_t mlnLowererVkTopology(uint32_t nvn_mode);
// b220 (review2-B): extent of mip level `lv` of an image whose base extent is `v` - same rule as legacy
// exec.c level_extent(): floor(v >> lv), never 0 (1025 mip2 -> 256, 1x8 mip3 -> 1x1).  Pure arithmetic: no Vulkan,
// shared by the MLN vk side (render area / attachment dims / pass dump) and the host selftest.
static inline uint32_t mln_level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
int mlnLowerSelftest(void);

#ifdef __cplusplus
}
#endif