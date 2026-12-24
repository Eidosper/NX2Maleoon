// MLN object model & state blocks: pure value code (no Vulkan, no GPU) -- see mln_obj.h.
#include "mln_obj.h"

#include <string.h>

#include "../../hle.h"  // LOG

// Vulkan enum values the defaults below refer to (kept as literals so this file stays header-free of volk).
enum {
    MLN_VK_BLEND_FACTOR_ZERO = 0,
    MLN_VK_BLEND_FACTOR_ONE = 1,
    MLN_VK_BLEND_OP_ADD = 0,
    MLN_VK_COMPARE_OP_ALWAYS = 7,
    MLN_VK_STENCIL_OP_KEEP = 0,
    MLN_VK_LOGIC_OP_COPY = 3,
};

uint64_t mlnHashBytes(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

// ---------------------------------------------------------------- state blocks

void mlnBlendStateDefaults(MlnBlendState *s) {
    memset(s, 0, sizeof *s);
    s->target = 0;
    s->src_color = MLN_VK_BLEND_FACTOR_ONE;
    s->dst_color = MLN_VK_BLEND_FACTOR_ZERO;
    s->src_alpha = MLN_VK_BLEND_FACTOR_ONE;
    s->dst_alpha = MLN_VK_BLEND_FACTOR_ZERO;
    s->color_op = MLN_VK_BLEND_OP_ADD;
    s->alpha_op = MLN_VK_BLEND_OP_ADD;
}

void mlnBlendStateSetTarget(MlnBlendState *s, uint32_t target) { s->target = (uint8_t)(target & 7u); }

void mlnBlendStateSetBlendFunc(MlnBlendState *s, uint32_t src_c, uint32_t dst_c, uint32_t src_a, uint32_t dst_a) {
    s->src_color = (uint8_t)src_c;
    s->dst_color = (uint8_t)dst_c;
    s->src_alpha = (uint8_t)src_a;
    s->dst_alpha = (uint8_t)dst_a;
}

void mlnBlendStateSetBlendEquation(MlnBlendState *s, uint32_t color_op, uint32_t alpha_op) {
    s->color_op = (uint8_t)color_op;
    s->alpha_op = (uint8_t)alpha_op;
}

void mlnColorStateDefaults(MlnColorState *s) {
    memset(s, 0, sizeof *s);
    s->blend_enable_mask = 0;
    s->logic_op = MLN_VK_LOGIC_OP_COPY;
    s->alpha_test = 0;
}

void mlnColorStateSetBlendEnable(MlnColorState *s, uint32_t target, bool enable) {
    uint8_t bit = (uint8_t)(1u << (target & 7u));
    s->blend_enable_mask = enable ? (uint8_t)(s->blend_enable_mask | bit) : (uint8_t)(s->blend_enable_mask & ~bit);
}

void mlnColorStateSetLogicOp(MlnColorState *s, uint32_t op) { s->logic_op = (uint8_t)op; }

void mlnChannelMaskStateDefaults(MlnChannelMaskState *s) { s->mask = 0xFFFFFFFFu; }

void mlnChannelMaskStateSetChannelMask(MlnChannelMaskState *s, uint32_t target, bool r, bool g, bool b, bool a) {
    uint32_t m = (r ? 1u : 0u) | (g ? 2u : 0u) | (b ? 4u : 0u) | (a ? 8u : 0u);
    uint32_t sh = (target & 7u) * 4u;
    s->mask = (s->mask & ~(0xFu << sh)) | (m << sh);
}

void mlnDepthStencilStateDefaults(MlnDepthStencilState *s) {
    memset(s, 0, sizeof *s);
    s->depth_test = 0;
    s->depth_write = 1;
    s->depth_func = MLN_VK_COMPARE_OP_ALWAYS;
    s->stencil_test = 0;
    s->front_func = MLN_VK_COMPARE_OP_ALWAYS;
    s->back_func = MLN_VK_COMPARE_OP_ALWAYS;
    s->front_fail = s->front_zfail = s->front_zpass = MLN_VK_STENCIL_OP_KEEP;
    s->back_fail = s->back_zfail = s->back_zpass = MLN_VK_STENCIL_OP_KEEP;
}

void mlnDepthStencilStateSetDepthTestEnable(MlnDepthStencilState *s, bool on) { s->depth_test = (uint8_t)(on ? 1 : 0); }
void mlnDepthStencilStateSetDepthWriteEnable(MlnDepthStencilState *s, bool on) { s->depth_write = (uint8_t)(on ? 1 : 0); }
void mlnDepthStencilStateSetDepthFunc(MlnDepthStencilState *s, uint32_t fn) { s->depth_func = (uint8_t)fn; }
void mlnDepthStencilStateSetStencilTestEnable(MlnDepthStencilState *s, bool on) { s->stencil_test = (uint8_t)(on ? 1 : 0); }

void mlnDepthStencilStateSetStencilFunc(MlnDepthStencilState *s, uint32_t face, uint32_t fn) {
    if (face & 1u) s->front_func = (uint8_t)fn;
    if (face & 2u) s->back_func = (uint8_t)fn;
}

void mlnDepthStencilStateSetStencilOp(MlnDepthStencilState *s, uint32_t face, uint32_t fail, uint32_t zfail, uint32_t zpass) {
    if (face & 1u) {
        s->front_fail = (uint8_t)fail;
        s->front_zfail = (uint8_t)zfail;
        s->front_zpass = (uint8_t)zpass;
    }
    if (face & 2u) {
        s->back_fail = (uint8_t)fail;
        s->back_zfail = (uint8_t)zfail;
        s->back_zpass = (uint8_t)zpass;
    }
}

void mlnPolygonStateDefaults(MlnPolygonState *s) {
    memset(s, 0, sizeof *s);
    s->cull = 0;
    s->front_face = 1;
    s->polygon_mode = 2;
    s->offset_enables = 0;
}

void mlnPolygonStateSetCullFace(MlnPolygonState *s, uint32_t cull) { s->cull = (uint8_t)cull; }
void mlnPolygonStateSetFrontFace(MlnPolygonState *s, uint32_t front_face) { s->front_face = (uint8_t)front_face; }
void mlnPolygonStateSetPolygonMode(MlnPolygonState *s, uint32_t mode) { s->polygon_mode = (uint8_t)mode; }
void mlnPolygonStateSetPolygonOffsetEnables(MlnPolygonState *s, uint32_t enables) { s->offset_enables = (uint8_t)enables; }

void mlnMultisampleStateDefaults(MlnMultisampleState *s) {
    memset(s, 0, sizeof *s);
    s->enable = 1;
    s->samples = 1;
    s->raster_samples = 1;
    s->alpha_to_coverage = 0;
    s->alpha_to_coverage_dither = 1;
}

void mlnMultisampleStateSetEnable(MlnMultisampleState *s, bool on) { s->enable = (uint8_t)(on ? 1 : 0); }
void mlnMultisampleStateSetSamples(MlnMultisampleState *s, uint32_t samples) {
    s->samples = samples;
    s->raster_samples = samples;
}
void mlnMultisampleStateSetAlphaToCoverageEnable(MlnMultisampleState *s, bool on) {
    s->alpha_to_coverage = (uint8_t)(on ? 1 : 0);
}

void mlnVertexAttribStateDefaults(MlnVertexAttribState *s) { memset(s, 0, sizeof *s); }

void mlnVertexAttribStateSetFormat(MlnVertexAttribState *s, uint32_t format, uint64_t offset) {
    s->format = format;
    s->offset = (int64_t)offset;
}

void mlnVertexAttribStateSetStreamIndex(MlnVertexAttribState *s, uint32_t stream) { s->stream = (uint8_t)(stream & 0x1Fu); }

void mlnVertexStreamStateDefaults(MlnVertexStreamState *s) {
    s->stride = 0;
    s->divisor = 0;
}

void mlnVertexStreamStateSetStride(MlnVertexStreamState *s, uint32_t stride) { s->stride = stride; }
void mlnVertexStreamStateSetDivisor(MlnVertexStreamState *s, uint32_t divisor) { s->divisor = divisor; }

// ---------------------------------------------------------------- resource objects

void mlnTextureDefaults(MlnTexture *t) {
    memset(t, 0, sizeof *t);
    t->levels = 1;
    t->samples = 1;
    t->depth = 1;
}

void mlnSamplerDefaults(MlnSampler *s) {
    memset(s, 0, sizeof *s);
    s->min_filter = 0;  // NEAREST
    s->mag_filter = 0;
    s->mipmap_filter = 0;  // NEAREST
    s->reduction_filter = 0;
    s->wrap_s = s->wrap_t = s->wrap_r = 0;  // REPEAT
    s->lod_bias = 0.0f;
    s->lod_min = 0.0f;
    s->lod_max = 1000.0f;
    s->max_aniso = 1.0f;
    s->compare = 0;
}

void mlnSamplerSetWrapMode(MlnSampler *s, uint32_t s_mode, uint32_t t_mode, uint32_t r_mode) {
    s->wrap_s = s_mode;
    s->wrap_t = t_mode;
    s->wrap_r = r_mode;
}

void mlnSamplerSetMinMagFilter(MlnSampler *s, uint32_t min_f, uint32_t mag_f, uint32_t mip_f) {
    s->min_filter = min_f;
    s->mag_filter = mag_f;
    s->mipmap_filter = mip_f;
}

void mlnSamplerSetLodClamp(MlnSampler *s, float min_lod, float max_lod, float bias) {
    s->lod_min = min_lod;
    s->lod_max = max_lod;
    s->lod_bias = bias;
}

void mlnTextureViewDefaults(MlnTextureView *v) {
    memset(v, 0, sizeof *v);
    v->swizzle[0] = 0; v->swizzle[1] = 1; v->swizzle[2] = 2; v->swizzle[3] = 3;
    v->layer_min = v->layer_max = -1;
    v->level_min = v->level_max = -1;
}

void mlnTextureViewSetLayers(MlnTextureView *v, int32_t first, int32_t count) {
    v->layer_min = first;
    v->layer_max = count > 0 ? first + count - 1 : -1;
}

void mlnTextureViewSetLevels(MlnTextureView *v, int32_t first, int32_t count) {
    v->level_min = first;
    v->level_max = count > 0 ? first + count - 1 : -1;
}

void mlnTextureViewFromGuest(MlnTextureView *v, const uint8_t g[16]) {
    uint32_t min_layer = (uint32_t)g[0] | (uint32_t)g[1] << 8;
    uint32_t num_layers = (uint32_t)g[2] | (uint32_t)g[3] << 8;
    uint32_t format = (uint32_t)g[4] | (uint32_t)g[5] << 8;
    uint32_t setmask = g[6];
    mlnTextureViewDefaults(v);
    v->setmask = setmask;
    if (setmask & 32) v->target = g[7];
    if (setmask & 16) v->ds_mode = g[8];
    if (setmask & 1) mlnTextureViewSetLevels(v, g[9], g[10] ? g[10] : 1);
    if (setmask & 2) mlnTextureViewSetLayers(v, (int32_t)min_layer, num_layers ? (int32_t)num_layers : 1);
    if (setmask & 4) v->format = format;
    if (setmask & 8) { v->swizzle[0] = g[11]; v->swizzle[1] = g[12]; v->swizzle[2] = g[13]; v->swizzle[3] = g[14]; }
}

// ---------------------------------------------------------------- device handle table

void mlnDeviceInit(MlnDevice *d, uint32_t flags) {
    memset(d, 0, sizeof *d);
    d->flags = flags;
    d->initialized = true;
}

uint32_t mlnDeviceCreateTextureHandle(MlnDevice *d, MlnTexture *t, const MlnTextureView *v) {
    if (!d || !t) return MLN_TEXTURE_HANDLE_NONE;
    // Prefer the low-water region (handles are long lived; the game rebuilds a few per frame), then reuse holes.
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t n = MLN_TEXTURE_HANDLE_MAX;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t idx = pass == 0 ? (d->tex_handle_high_water + i) % n : i;
            if (!d->tex_handles[idx].used) {
                d->tex_handles[idx].used = true;
                d->tex_handles[idx].texture = t;
                if (v) d->tex_handles[idx].view = *v;
                else mlnTextureViewDefaults(&d->tex_handles[idx].view);
                d->tex_handle_live++;
                if (idx + 1 > d->tex_handle_high_water && d->tex_handle_high_water <= 0x7fffffffu) d->tex_handle_high_water = idx + 1;
                t->refs++;
                return idx;
            }
        }
        if (pass == 0 && d->tex_handle_live < MLN_TEXTURE_HANDLE_MAX) continue;
    }
    return MLN_TEXTURE_HANDLE_NONE;
}

MlnTexture *mlnDeviceTextureFromHandle(MlnDevice *d, uint32_t handle, const MlnTextureView **view) {
    if (!d || handle >= MLN_TEXTURE_HANDLE_MAX || !d->tex_handles[handle].used) return NULL;
    if (view) *view = &d->tex_handles[handle].view;
    return d->tex_handles[handle].texture;
}

void mlnDeviceDestroyTextureHandle(MlnDevice *d, uint32_t handle) {
    if (!d || handle >= MLN_TEXTURE_HANDLE_MAX || !d->tex_handles[handle].used) return;
    MlnTexture *t = d->tex_handles[handle].texture;
    if (t && t->refs) t->refs--;
    memset(&d->tex_handles[handle], 0, sizeof d->tex_handles[handle]);
    d->tex_handle_live--;
}

bool mlnDeviceCompareTextureHandle(MlnDevice *d, uint32_t a, uint32_t b) {
    (void)d;
    return a == b;
}

// ---------------------------------------------------------------- self test

int mlnObjSelftest(void) {
    unsigned fail = 0;
    int checks = 0;
#define MLN_CHECK(cond) do { checks++; if (!(cond)) fail |= (1u << (checks & 31)); } while (0)

    MlnBlendState bs;
    mlnBlendStateDefaults(&bs);
    MLN_CHECK(bs.target == 0 && bs.src_color == MLN_VK_BLEND_FACTOR_ONE && bs.dst_color == MLN_VK_BLEND_FACTOR_ZERO);
    mlnBlendStateSetTarget(&bs, 3);
    mlnBlendStateSetBlendFunc(&bs, 6, 7, 1, 0);
    mlnBlendStateSetBlendEquation(&bs, 1, 2);
    MLN_CHECK(bs.target == 3 && bs.src_color == 6 && bs.dst_color == 7 && bs.src_alpha == 1 && bs.dst_alpha == 0);
    MLN_CHECK(bs.color_op == 1 && bs.alpha_op == 2);

    MlnColorState cs;
    mlnColorStateDefaults(&cs);
    mlnColorStateSetBlendEnable(&cs, 2, true);
    mlnColorStateSetBlendEnable(&cs, 0, true);
    mlnColorStateSetBlendEnable(&cs, 2, false);
    MLN_CHECK(cs.blend_enable_mask == 0x01 && cs.logic_op == MLN_VK_LOGIC_OP_COPY);

    MlnChannelMaskState cm;
    mlnChannelMaskStateDefaults(&cm);
    MLN_CHECK(cm.mask == 0xFFFFFFFFu);
    mlnChannelMaskStateSetChannelMask(&cm, 1, true, false, true, false);
    MLN_CHECK(cm.mask == 0xFFFFFF5Fu);

    MlnDepthStencilState ds;
    mlnDepthStencilStateDefaults(&ds);
    MLN_CHECK(ds.depth_test == 0 && ds.depth_write == 1 && ds.stencil_test == 0);
    mlnDepthStencilStateSetDepthTestEnable(&ds, true);
    mlnDepthStencilStateSetDepthFunc(&ds, 1);
    mlnDepthStencilStateSetStencilFunc(&ds, 1, 3);
    mlnDepthStencilStateSetStencilFunc(&ds, 2, 4);
    mlnDepthStencilStateSetStencilOp(&ds, 3, 1, 2, 3);
    MLN_CHECK(ds.depth_test == 1 && ds.depth_func == 1 && ds.front_func == 3 && ds.back_func == 4);
    MLN_CHECK(ds.front_zpass == 3 && ds.back_fail == 1 && ds.back_zfail == 2);

    MlnPolygonState ps;
    mlnPolygonStateDefaults(&ps);
    mlnPolygonStateSetCullFace(&ps, 2);
    mlnPolygonStateSetFrontFace(&ps, 0);
    mlnPolygonStateSetPolygonMode(&ps, 1);
    mlnPolygonStateSetPolygonOffsetEnables(&ps, 4);
    MLN_CHECK(ps.cull == 2 && ps.front_face == 0 && ps.polygon_mode == 1 && ps.offset_enables == 4);

    MlnMultisampleState ms;
    mlnMultisampleStateDefaults(&ms);
    MLN_CHECK(ms.enable == 1 && ms.samples == 1 && ms.raster_samples == 1);
    mlnMultisampleStateSetAlphaToCoverageEnable(&ms, true);
    MLN_CHECK(ms.alpha_to_coverage == 1);

    MlnVertexAttribState va;
    mlnVertexAttribStateDefaults(&va);
    mlnVertexAttribStateSetFormat(&va, 0x2A, 12);
    mlnVertexAttribStateSetStreamIndex(&va, 5);
    MLN_CHECK(va.format == 0x2A && va.stream == 5 && va.offset == 12);
    MlnVertexStreamState vs;
    mlnVertexStreamStateDefaults(&vs);
    mlnVertexStreamStateSetStride(&vs, 32);
    mlnVertexStreamStateSetDivisor(&vs, 1);
    MLN_CHECK(vs.stride == 32 && vs.divisor == 1);

    MlnTexture t;
    mlnTextureDefaults(&t);
    t.storage_addr = 0x10000000ull;
    t.storage_size = 4096;
    MLN_CHECK(t.levels == 1 && t.samples == 1 && t.depth == 1);
    MlnMemoryPool pool;
    memset(&pool, 0, sizeof pool);
    pool.storage = (void *)(uintptr_t)0x10000000ull;
    pool.size = 64 * 1024;
    MlnBuffer buf;
    memset(&buf, 0, sizeof buf);
    buf.addr = (uint64_t)(uintptr_t)pool.storage;
    buf.size = 4096;
    buf.pool = &pool;
    MLN_CHECK((uint64_t)(uintptr_t)pool.storage == buf.addr);  // identity rule

    MlnSampler sm;
    mlnSamplerDefaults(&sm);
    mlnSamplerSetWrapMode(&sm, 2, 1, 0);
    mlnSamplerSetMinMagFilter(&sm, 1, 1, 2);
    mlnSamplerSetLodClamp(&sm, -1.0f, 4.0f, 0.5f);
    MLN_CHECK(sm.wrap_s == 2 && sm.wrap_t == 1 && sm.min_filter == 1 && sm.lod_max == 4.0f && sm.lod_bias == 0.5f);

    MlnTextureView tv;
    mlnTextureViewDefaults(&tv);
    mlnTextureViewSetLayers(&tv, 2, 3);
    mlnTextureViewSetLevels(&tv, 0, 4);
    MLN_CHECK(tv.layer_min == 2 && tv.layer_max == 4 && tv.level_max == 3);

    MlnDevice d;
    mlnDeviceInit(&d, 0);
    uint32_t h0 = mlnDeviceCreateTextureHandle(&d, &t, &tv);
    uint32_t h1 = mlnDeviceCreateTextureHandle(&d, &t, NULL);
    const MlnTextureView *got = NULL;
    MLN_CHECK(h0 != MLN_TEXTURE_HANDLE_NONE && h1 != MLN_TEXTURE_HANDLE_NONE && h0 != h1);
    MLN_CHECK(mlnDeviceTextureFromHandle(&d, h0, &got) == &t && got && got->layer_min == 2);
    MLN_CHECK(mlnDeviceCompareTextureHandle(&d, h0, h0) && !mlnDeviceCompareTextureHandle(&d, h0, h1));
    MLN_CHECK(mlnDeviceTextureFromHandle(&d, h1, NULL) == &t && t.refs == 2);
    mlnDeviceDestroyTextureHandle(&d, h0);
    MLN_CHECK(mlnDeviceTextureFromHandle(&d, h0, NULL) == NULL && t.refs == 1 && d.tex_handle_live == 1);
    uint32_t h2 = mlnDeviceCreateTextureHandle(&d, &t, NULL);
    MLN_CHECK(h2 != MLN_TEXTURE_HANDLE_NONE && d.tex_handle_live == 2);  // hole reused or extended

    uint64_t hh0 = mlnHashBytes(0xcbf29ce484222325ull, &bs, sizeof bs);
    uint64_t hh1 = mlnHashBytes(0xcbf29ce484222325ull, &bs, sizeof bs);
    bs.target ^= 1u;
    uint64_t hh2 = mlnHashBytes(0xcbf29ce484222325ull, &bs, sizeof bs);
    MLN_CHECK(hh0 == hh1 && hh0 != hh2);

#undef MLN_CHECK
    LOG("[mln] obj selftest %s (checks=%d fail=0x%x handles live=%u high=%u)\n", fail ? "FAIL" : "PASS", checks, fail,
        d.tex_handle_live, d.tex_handle_high_water);
    return fail;
}