// b478: shared ABI between the MLN lowering bridge (mln_direct_shadow.c, includes mln_lower.h) and the native
// Maleoon shadow renderer (mln_maleoon.cpp, includes the Maleoon SDK header).  The two headers conflict on
// MlnDevice/MlnProgram/MlnRenderTarget typedefs, so the bridge copies only the plain fields the renderer needs.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DS_SHADOW_SETS 8
#define DS_SHADOW_TEX_SLOTS 32
#define DS_SHADOW_UNI_SLOTS 16
#define DS_SHADOW_SSBO_SLOTS 16
#define DS_SHADOW_VBS 17
#define DS_SHADOW_ATTRIBS 32
#define DS_SHADOW_COLORS 8

typedef struct DShadowTex {
    void *ptr;
    uint32_t format, width, height;
    uint32_t handle;
    uint8_t valid;
    // full texture description for native upload (b478): guest-storage pointer + layout + view/sampler overrides
    uint64_t data_addr, data_size;
    uint32_t stride, levels, layers, depth, target, tformat, flags;
    uint32_t block_height_log2, block_depth_log2;
    uint32_t swz[4], tex_swz[4];
    uint32_t view_mask, view_format;
    int32_t view_layer_min, view_layer_max, view_level_min, view_level_max;
    uint32_t smp_min_filter, smp_mag_filter, smp_mip_filter, smp_wrap_s, smp_wrap_t, smp_wrap_r, smp_compare;
    float smp_lod_bias, smp_lod_min, smp_lod_max;
    // b662: NVN sampler border colour (float bit patterns); the shadow compare sampler is CLAMP_TO_BORDER
    uint32_t smp_border[4];
} DShadowTex;

typedef struct DShadowRt {
    uint32_t color_count;
    DShadowTex color[DS_SHADOW_COLORS];
    uint8_t has_depth;
    DShadowTex depth;
} DShadowRt;

typedef struct DShadowBuf {
    uint64_t addr;
    uint32_t size;
    uint8_t valid;
} DShadowBuf;

typedef struct DShadowState {
    DShadowBuf uni[DS_SHADOW_SETS][DS_SHADOW_UNI_SLOTS];
    DShadowBuf ssbo[DS_SHADOW_SETS][DS_SHADOW_SSBO_SLOTS];
    DShadowTex tex[DS_SHADOW_SETS][DS_SHADOW_TEX_SLOTS];
    struct { uint64_t addr; uint32_t size, stride; uint8_t bound; } vb[DS_SHADOW_VBS];
    float vp_x, vp_y, vp_w, vp_h, depth_near, depth_far;
    int32_t sc_x, sc_y, sc_w, sc_h;
    float blend_const[4];
    float offset_units, offset_scale, offset_clamp;
    uint8_t offset_enables;
    uint32_t stencil_ref, stencil_read_mask, stencil_write_mask;
} DShadowState;

typedef struct DShadowKey {
    uint64_t program;
    uint8_t color_count, has_depth, samples, topology;
    uint8_t logic_op, blend_enable_mask, prim_restart, _pad0;
    uint32_t color_format[DS_SHADOW_COLORS];
    uint32_t depth_format;
    uint8_t write_mask[DS_SHADOW_COLORS];
    struct { uint8_t src_c, dst_c, src_a, dst_a, op_c, op_a, _p[2]; } blend[DS_SHADOW_COLORS];
    uint8_t depth_test, depth_write, depth_func, stencil_test;
    uint8_t front_func, back_func, front_fail, front_zfail, front_zpass, back_fail, back_zfail, back_zpass;
    uint8_t cull, front_face, poly_mode, depth_clamp;
    uint8_t raster_discard, alpha_to_coverage, _pad1[2];
    uint32_t stencil_ref, stencil_read_mask, stencil_write_mask;
    uint16_t attrib_count, stream_count;
    uint32_t attrib_format[DS_SHADOW_ATTRIBS];
    uint8_t attrib_stream[DS_SHADOW_ATTRIBS];
    int32_t attrib_offset[DS_SHADOW_ATTRIBS];
    uint32_t stream_stride[DS_SHADOW_VBS];
    uint32_t stream_divisor[DS_SHADOW_VBS];
    uint32_t stream_used_mask;
    uint32_t stream_maxoff[DS_SHADOW_VBS];
    uint64_t hash;
} DShadowKey;

typedef struct DShadowDraw {
    uint8_t indexed, index_type;
    uint64_t index_addr;
    uint32_t first_vertex, vertex_count, first_instance, instance_count;
    uint32_t index_count, first_index;
    int32_t vertex_offset;
    uint32_t base_instance;
} DShadowDraw;

// bridge entry point (mln_direct_shadow.c): lower cb through a persistent shadow MlnLowerer
void mlnDirectShadowRun(uint32_t frame, void *cb);
// renderer entry points (mln_maleoon.cpp)
int mlnDirectShadowEnabled(void);
void mlnDirectShadowBeginFrame(uint32_t frame);
void mlnDirectShadowEndFrame(void);
void mlnDirectShadowFrameEnd(void);  // b509: one nvnQueueSubmitCommands frame done -> submit the pass batch
void mlnDSBeginRender(const DShadowRt *rt);
void mlnDSEndRender(void);
void mlnDSClearColor(uint32_t index, const float color[4], uint32_t mask, int32_t sx, int32_t sy, int32_t sw, int32_t sh);
void mlnDSClearDepth(uint32_t depth_enable, float depth, uint32_t stencil, uint32_t stencil_mask,
                     int32_t sx, int32_t sy, int32_t sw, int32_t sh);
void mlnDSDraw(const DShadowDraw *d, const DShadowState *st, const DShadowKey *k, const void *pair);
// b541: direct present (mln mode shows the MLN direct renderer). Enabled when LARECOMP_MLN_DIRECT_PRESENT is 1 (the
// default with LARECOMP_MLN_IMPL=direct). mlnDirectPresentTexture reads the direct-rendered image of the presented
// window texture (key = MlnTexture*) back to host RGBA8 pixels (valid until the next call); returns 0 when the
// texture has no direct render target yet.
int mlnDirectPresentEnabled(void);
int mlnDirectPresentTexture(void *mln_texture, const unsigned char **rgba, uint32_t *w, uint32_t *h);

#ifdef __cplusplus
}
#endif
