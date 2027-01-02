// b478: MLN lowering -> native Maleoon shadow bridge.  Kept in its own TU because mln_lower.h (project MLN object
// model) and <maleoon/maleoon.h> (driver SDK) both define MlnDevice/MlnProgram/MlnRenderTarget.
#include "mln_lower.h"
#include "mln_shader.h"
#include "mln_direct_shadow.h"

#include <stdlib.h>
#include <string.h>

extern uint32_t mlnShimWindowOrigin(void);
extern uint32_t mlnShimDepthMode(void);

static uint32_t bridge_attr_kind(uint32_t fmt) {
    switch (fmt) {
        case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20:
        case 0x23: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
        case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21:
        case 0x24: case 0x28: case 0x2D: case 0x30: return 1;
        default: return 0;
    }
}

static void fill_tex(DShadowTex *o, const MlnTexture *t, uint32_t handle, uint8_t valid) {
    memset(o, 0, sizeof *o);
    o->ptr = (void *)t;
    o->handle = handle;
    o->valid = valid;
    if (t) { o->format = t->format; o->width = t->width; o->height = t->height; }
}

static void fill_tex_full(DShadowTex *o, const MlnLowerTexBind *tb, uint8_t valid) {
    const MlnTexture *t = tb->texture;
    fill_tex(o, t, tb->handle, valid && t != NULL);
    if (!t) return;
    o->data_addr = t->storage_addr;
    o->data_size = t->storage_size;
    o->stride = t->stride;
    o->levels = (uint32_t)(t->levels > 0 ? t->levels : 1);
    o->layers = (uint32_t)(t->layers > 0 ? t->layers : 1);
    o->depth = (uint32_t)(t->depth > 1 ? t->depth : 1);
    o->target = t->target;
    o->tformat = t->format;
    o->flags = t->flags;
    o->block_height_log2 = t->block_height_log2;
    o->block_depth_log2 = t->block_depth_log2;
    // effective sampled component swizzle, same precedence as mln_bind_swz_map() in mln_vk.c:
    // bound-view override (view.setmask & 8) > bound texture object swizzle (tex_swz) > texture swizzle
    for (int i = 0; i < 4; i++) o->swz[i] = t->swizzle[i];
    if (tb->has_tex_swz) for (int i = 0; i < 4; i++) o->swz[i] = tb->tex_swz[i];
    for (int i = 0; i < 4; i++) o->tex_swz[i] = tb->tex_swz[i];
    if (tb->has_view) {
        o->view_mask = tb->view.setmask;
        o->view_format = tb->view.format;
        if (tb->view.setmask & 8)
            for (int i = 0; i < 4; i++) o->swz[i] = tb->view.swizzle[i];
        o->view_layer_min = tb->view.layer_min; o->view_layer_max = tb->view.layer_max;
        o->view_level_min = tb->view.level_min; o->view_level_max = tb->view.level_max;
    }
    if (tb->sampler) {
        const MlnSampler *s = tb->sampler;
        o->smp_min_filter = s->min_filter; o->smp_mag_filter = s->mag_filter; o->smp_mip_filter = s->mipmap_filter;
        o->smp_wrap_s = s->wrap_s; o->smp_wrap_t = s->wrap_t; o->smp_wrap_r = s->wrap_r;
        o->smp_compare = s->compare;
        o->smp_lod_bias = s->lod_bias; o->smp_lod_min = s->lod_min; o->smp_lod_max = s->lod_max;
        for (int i = 0; i < 4; i++) o->smp_border[i] = s->border_color[i];  // b662
    }
}

static void fill_tex_obj(DShadowTex *o, const MlnTexture *t, uint8_t valid) {
    fill_tex(o, t, 0, valid && t != NULL);
    if (!t) return;
    o->data_addr = t->storage_addr;
    o->data_size = t->storage_size;
    o->stride = t->stride;
    o->levels = (uint32_t)(t->levels > 0 ? t->levels : 1);
    o->layers = (uint32_t)(t->layers > 0 ? t->layers : 1);
    o->depth = (uint32_t)(t->depth > 1 ? t->depth : 1);
    o->target = t->target;
    o->tformat = t->format;
    o->flags = t->flags;
    o->block_height_log2 = t->block_height_log2;
    o->block_depth_log2 = t->block_depth_log2;
    for (int i = 0; i < 4; i++) o->swz[i] = t->swizzle[i];
}

static void fill_view(DShadowTex *o, const MlnTextureView *v) {
    o->view_mask = v->setmask;
    o->view_format = v->format;
    o->view_layer_min = v->layer_min; o->view_layer_max = v->layer_max;
    o->view_level_min = v->level_min; o->view_level_max = v->level_max;
}

static void fill_rt(DShadowRt *o, const MlnRenderTargets *rt) {
    memset(o, 0, sizeof *o);
    if (!rt) return;
    uint32_t n = rt->color_count < DS_SHADOW_COLORS ? rt->color_count : DS_SHADOW_COLORS;
    o->color_count = n;
    for (uint32_t i = 0; i < n; i++) {
        fill_tex_obj(&o->color[i], rt->color[i], rt->color[i] != NULL);
        // b548: a render target can be bound through a view (mip level / layer slice); the shadow must draw
        // through that slice, not the whole texture (mip-chain passes caused quarter-size recursion into mip 0).
        if (rt->color_has_view[i] && rt->color[i]) fill_view(&o->color[i], &rt->color_view[i]);
    }
    if (rt->depth) {
        o->has_depth = 1;
        fill_tex_obj(&o->depth, rt->depth, 1);
        if (rt->depth_has_view) fill_view(&o->depth, &rt->depth_view);
    }
}

// b724: per-stage texture-valid mask handed to the previous fill_state() call.  fill_state() no longer memsets the
// whole DShadowState (~54 KB) on every draw (51 MB per 1000 draws): every non-texture field is fully overwritten
// below, and texture slots that dropped out of a stage's tex_valid_mask are invalidated explicitly.
static uint32_t g_fill_state_tmask[DS_SHADOW_SETS];
static void fill_state(DShadowState *o, const MlnLowerState *st) {
    for (uint32_t s = 0; s < DS_SHADOW_SETS && s < MLN_LOWER_STAGES; s++) {
        for (uint32_t q = 0; q < DS_SHADOW_UNI_SLOTS && q < MLN_LOWER_UNI_SLOTS; q++) {
            o->uni[s][q].addr = st->uni[s][q].addr;
            o->uni[s][q].size = st->uni[s][q].size;
            o->uni[s][q].valid = st->uni[s][q].valid;
        }
        for (uint32_t q = 0; q < DS_SHADOW_SSBO_SLOTS && q < MLN_LOWER_SSBO_SLOTS; q++) {
            o->ssbo[s][q].addr = st->ssbo[s][q].addr;
            o->ssbo[s][q].size = st->ssbo[s][q].size;
            o->ssbo[s][q].valid = st->ssbo[s][q].valid;
        }
        // b714: only the slots ever bound in this stage carry data (tex_valid_mask); the rest stay as memset left
        // them (valid=0, ptr=NULL) exactly like a fill_tex_full of an unbound slot would produce.  This used to run
        // 8 stages x 32 slots = 256 fill_tex_full() copies (each a 200-byte memset + field copies) on EVERY draw.
        uint32_t tmask = st->tex_valid_mask[s];
        uint32_t drop = g_fill_state_tmask[s] & ~tmask;
        while (drop) {
            uint32_t q = (uint32_t)__builtin_ctz(drop);
            drop &= drop - 1u;
            if (q < DS_SHADOW_TEX_SLOTS && q < MLN_LOWER_TEX_SLOTS) { o->tex[s][q].valid = 0; o->tex[s][q].ptr = NULL; }
        }
        g_fill_state_tmask[s] = tmask;
        for (uint32_t q = 0; q < DS_SHADOW_TEX_SLOTS && q < MLN_LOWER_TEX_SLOTS; q++) {
            if (!(tmask & (1u << q))) continue;
            const MlnLowerTexBind *tb = &st->tex[s][q];
            fill_tex_full(&o->tex[s][q], tb, tb->valid);
        }
    }
    for (uint32_t i = 0; i < DS_SHADOW_VBS && i < MLN_MAX_VERTEX_STREAMS; i++) {
        o->vb[i].addr = st->vb[i].addr;
        o->vb[i].size = st->vb[i].size;
        o->vb[i].stride = st->vb[i].stride;
        o->vb[i].bound = st->vb[i].bound;
    }
    o->vp_x = st->vp_x; o->vp_y = st->vp_y; o->vp_w = st->vp_w; o->vp_h = st->vp_h;
    o->depth_near = st->depth_near; o->depth_far = st->depth_far;
    o->sc_x = st->sc_x; o->sc_y = st->sc_y; o->sc_w = st->sc_w; o->sc_h = st->sc_h;
    memcpy(o->blend_const, st->blend_const, sizeof o->blend_const);
    o->offset_units = st->offset_units; o->offset_scale = st->offset_scale; o->offset_clamp = st->offset_clamp;
    o->offset_enables = st->offset_enables;
    o->stencil_ref = st->stencil_ref; o->stencil_read_mask = st->stencil_read_mask;
    o->stencil_write_mask = st->stencil_write_mask;
}

static void fill_key(DShadowKey *o, const MlnPipeKey *k) {
    memset(o, 0, sizeof *o);
    o->program = k->program;
    o->color_count = k->color_count; o->has_depth = k->has_depth; o->samples = k->samples;
    o->topology = k->topology; o->logic_op = k->logic_op; o->blend_enable_mask = k->blend_enable_mask;
    o->prim_restart = k->prim_restart;
    for (uint32_t i = 0; i < DS_SHADOW_COLORS && i < MLN_MAX_COLOR_ATTACH; i++) {
        o->color_format[i] = k->color_format[i];
        o->write_mask[i] = k->write_mask[i];
        o->blend[i].src_c = k->blend[i].src_c; o->blend[i].dst_c = k->blend[i].dst_c;
        o->blend[i].src_a = k->blend[i].src_a; o->blend[i].dst_a = k->blend[i].dst_a;
        o->blend[i].op_c = k->blend[i].op_c; o->blend[i].op_a = k->blend[i].op_a;
    }
    o->depth_format = k->depth_format;
    o->depth_test = k->depth_test; o->depth_write = k->depth_write; o->depth_func = k->depth_func;
    o->stencil_test = k->stencil_test;
    o->front_func = k->front_func; o->back_func = k->back_func;
    o->front_fail = k->front_fail; o->front_zfail = k->front_zfail; o->front_zpass = k->front_zpass;
    o->back_fail = k->back_fail; o->back_zfail = k->back_zfail; o->back_zpass = k->back_zpass;
    o->cull = k->cull; o->front_face = k->front_face; o->poly_mode = k->poly_mode; o->depth_clamp = k->depth_clamp;
    o->raster_discard = k->raster_discard; o->alpha_to_coverage = k->alpha_to_coverage;
    o->stencil_ref = k->stencil_ref; o->stencil_read_mask = k->stencil_read_mask; o->stencil_write_mask = k->stencil_write_mask;
    o->attrib_count = k->attrib_count; o->stream_count = k->stream_count;
    for (uint32_t i = 0; i < DS_SHADOW_ATTRIBS && i < MLN_MAX_VERTEX_ATTRIBS; i++) {
        o->attrib_format[i] = k->attrib_format[i];
        o->attrib_stream[i] = k->attrib_stream[i];
        o->attrib_offset[i] = k->attrib_offset[i];
    }
    for (uint32_t i = 0; i < DS_SHADOW_VBS && i < MLN_MAX_VERTEX_STREAMS; i++) {
        o->stream_stride[i] = k->stream_stride[i];
        o->stream_divisor[i] = k->stream_divisor[i];
        o->stream_maxoff[i] = k->stream_maxoff[i];
    }
    o->stream_used_mask = k->stream_used_mask;
    o->hash = k->hash;
}

static void fill_draw(DShadowDraw *o, const MlnLowerDraw *d) {
    memset(o, 0, sizeof *o);
    o->indexed = d->indexed; o->index_type = d->index_type; o->index_addr = d->index_addr;
    o->first_vertex = d->first_vertex; o->vertex_count = d->vertex_count;
    o->first_instance = d->first_instance; o->instance_count = d->instance_count;
    o->index_count = d->index_count; o->first_index = d->first_index;
    o->vertex_offset = d->vertex_offset; o->base_instance = d->base_instance;
}

static void b_begin_render(void *u, const MlnRenderTargets *rt, uint32_t id) {
    (void)u; (void)id;
    DShadowRt o;
    fill_rt(&o, rt);
    mlnDSBeginRender(&o);
}
static void b_end_render(void *u, uint32_t id) { (void)u; (void)id; mlnDSEndRender(); }
static void b_clear_color(void *u, uint32_t idx, const float c[4], uint32_t mask, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    (void)u;
    mlnDSClearColor(idx, c, mask, sx, sy, sw, sh);
}
static void b_clear_depth(void *u, uint32_t de, float dep, uint32_t stc, uint32_t sm, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    (void)u;
    mlnDSClearDepth(de, dep, stc, sm, sx, sy, sw, sh);
}

// b497: replay UPDATE_UNIFORM payloads while the shadow walks the op list, exactly like vk_update_uniform does for
// the Vulkan lowering.  The guest's 64 KB driver-constant window (bound as a 65536-byte uniform buffer by many
// draws, e.g. the 320x180 blur chain) is rewritten in place by UpdateUniformBuffer between draws; the shim already
// memcpy'd those payloads at record time, so by lowering time the window holds only the LAST write of the command
// buffer.  Without this replay every draw's ds_snap_buf(ub->addr) saw that final content (U0 = (90,17,1/90,1/17)
// from an unrelated UI draw -> uv clamped to the texture corner -> the whole blur chain sampled one texel).
static void b_update_uniform(void *u, uint64_t dst_addr, uint32_t size, const void *src) {
    (void)u;
    if (!dst_addr || !src || !size || size > (1u << 20)) return;
    memcpy((void *)(uintptr_t)dst_addr, src, size);
}

static void b_draw(void *u, const MlnLowerDraw *d, const MlnLowerState *st) {
    (void)u;
    if (!d || !d->key || !st || !st->program) return;
    const MlnProgram *pr = st->program;
    const MlnShaderStage *vs = NULL, *fs = NULL;
    for (int i = 0; i < MLN_MAX_SHADER_STAGES; i++) {
        if (!(pr->stage_mask & (1u << i))) continue;
        if (pr->stages[i].stage == 0) vs = &pr->stages[i];
        else if (pr->stages[i].stage == 1) fs = &pr->stages[i];
    }
    if (!vs || !fs || !vs->code_addr || !fs->code_addr) return;
    const MlnPipeKey *k = d->key;
    uint64_t flags = 0;
    if (mlnShimWindowOrigin() == 0) flags |= 1;
    if (mlnShimDepthMode() == 0) flags |= 2;
    uint32_t na = k->attrib_count < 16 ? k->attrib_count : 16;
    for (uint32_t i = 0; i < na; i++) flags |= (uint64_t)bridge_attr_kind(k->attrib_format[i]) << (8 + 2 * i);
    const MlnShaderPair *sp = mlnShaderPair(vs->code_addr, vs->code_size ? (uint32_t)vs->code_size : 0x10000u,
                                            vs->const_size, vs->const_addr, vs->const_size, fs->code_addr,
                                            fs->code_size ? (uint32_t)fs->code_size : 0x10000u, fs->const_size,
                                            fs->const_addr, fs->const_size, flags);
    if (!sp) return;
    static DShadowState ds;  // b724: persistent (single-threaded bridge) — no per-draw 54 KB stack object / memset
    DShadowKey dk;
    DShadowDraw dd;
    fill_state(&ds, st);
    fill_key(&dk, k);
    fill_draw(&dd, d);
    mlnDSDraw(&dd, &ds, &dk, sp);
}

static MlnLowerer g_bridge_low;
static int g_bridge_init;
static MlnLowerHooks g_bridge_hooks = {
    .begin_render = b_begin_render,
    .end_render = b_end_render,
    .clear_color = b_clear_color,
    .clear_depth_stencil = b_clear_depth,
    .draw = b_draw,
    .update_uniform = b_update_uniform,
};

void mlnDirectShadowRun(uint32_t frame, void *cb) {
    if (!mlnDirectShadowEnabled()) return;
    if (!g_bridge_init) {
        mlnLowererInit(&g_bridge_low, &g_bridge_hooks);
        g_bridge_init = 1;
    }
    mlnDirectShadowBeginFrame(frame);
    mlnLowerSubmit(&g_bridge_low, (MlnCmdBuffer *)cb);
    mlnDirectShadowEndFrame();
}
