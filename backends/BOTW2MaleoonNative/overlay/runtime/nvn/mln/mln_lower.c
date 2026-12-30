// MLN lowering, stage 1 (state resolution + pipeline keys + render scopes).  See mln_lower.h.
#include "mln_lower.h"
#include "mln_obj.h"  // b66: MlnDescPool / MlnTexSlot for texture handle resolution at apply time

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int g_mln_low_prof;
uint32_t g_low_op_hist[MLN_OP_COUNT];
uint64_t g_low_walk_ns, g_low_emit_ns, g_low_pipekey_ns, g_low_pipeintern_ns;
static inline uint64_t low_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// ---------------------------------------------------------------- helpers

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

uint32_t mlnLowererVkTopology(uint32_t nvn_mode) {
    switch (nvn_mode) {
        case 0: return 0;  // POINT_LIST
        case 1: return 1;  // LINE_LIST
        case 2: return 1;  // LINE_LOOP (no Vulkan equivalent; keep geometry as a line list)
        case 3: return 2;  // LINE_STRIP
        case 4: return 3;  // TRIANGLE_LIST
        case 5: return 4;  // TRIANGLE_STRIP
        case 6: return 5;  // TRIANGLE_FAN
        case 0xA: return 6;
        case 0xB: return 7;
        case 0xC: return 8;
        case 0xD: return 9;
        default: return 3;
    }
}

static uint32_t stage_slot(uint32_t s) { return s & (MLN_LOWER_STAGES - 1); }

// b66: resolve an nvn texture handle (tic | tsc << 20) against the pools bound at this point of the command stream
// (legacy exec.c: CMD_BIND_TEXTURE/DEFERRED store the raw handle in st.tex[stage][slot]; the texture / sampler are
// looked up at execute time from st.tpool / st.spool).  Resolving at record time in the shim used the shim's own
// per-command-buffer m->tpool, which is NULL for the command buffers BotW records without SetTexturePool (the real
// state is the queue's, i.e. legacy's global st, which persists the last SetTexturePool of any command buffer).
static uint64_t mln_bind_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}
static uint32_t mln_bind_fbits(float f) { uint32_t u; memcpy(&u, &f, sizeof u); return u; }
static uint64_t mln_bind_hash_sampler(uint64_t h, const MlnSampler *s) {
    if (!s) return mln_bind_mix(h, 0x534d504eull);
    h = mln_bind_mix(h, 0x534d5053ull);
    h = mln_bind_mix(h, ((uint64_t)s->min_filter << 32) | s->mag_filter);
    h = mln_bind_mix(h, ((uint64_t)s->mipmap_filter << 32) | s->reduction_filter);
    h = mln_bind_mix(h, ((uint64_t)s->wrap_s << 42) | ((uint64_t)s->wrap_t << 21) | s->wrap_r);
    h = mln_bind_mix(h, ((uint64_t)mln_bind_fbits(s->lod_bias) << 32) | mln_bind_fbits(s->lod_min));
    h = mln_bind_mix(h, ((uint64_t)mln_bind_fbits(s->lod_max) << 32) | mln_bind_fbits(s->max_aniso));
    h = mln_bind_mix(h, ((uint64_t)s->border_color[0] << 32) | s->border_color[1]);
    h = mln_bind_mix(h, ((uint64_t)s->border_color[2] << 32) | s->border_color[3]);
    h = mln_bind_mix(h, s->compare);
    return h;
}
// Precompute the binding fingerprint once per bind; plan_struct_key() in mln_vk.c then only mixes this one word
// per referenced image slot instead of re-hashing the sampler/view/texture fields for every draw.
static uint64_t lower_texbind_sig(const MlnLowerTexBind *tb) {
    uint64_t h = 1469598103934665603ull;
    h = mln_bind_mix(h, tb->valid ? 0x54455831ull : 0x54455830ull);
    h = mln_bind_mix(h, tb->has_view);
    h = mln_bind_hash_sampler(h, tb->sampler);
    if (tb->has_view) {
        const MlnTextureView *v = &tb->view;
        h = mln_bind_mix(h, v->target); h = mln_bind_mix(h, v->format); h = mln_bind_mix(h, v->ds_mode);
        h = mln_bind_mix(h, (uint64_t)(uint32_t)v->layer_min); h = mln_bind_mix(h, (uint64_t)(uint32_t)v->layer_max);
        h = mln_bind_mix(h, (uint64_t)(uint32_t)v->level_min); h = mln_bind_mix(h, (uint64_t)(uint32_t)v->level_max);
        h = mln_bind_mix(h, v->setmask);
        for (int k = 0; k < 4; k++) h = mln_bind_mix(h, v->swizzle[k]);
    }
    h = mln_bind_mix(h, tb->has_tex_swz);
    if (tb->has_tex_swz) for (int k = 0; k < 4; k++) h = mln_bind_mix(h, tb->tex_swz[k]);
    const MlnTexture *mt = tb->texture;
    if (tb->valid && mt) {
        h = mln_bind_mix(h, 0x4d544558ull);
        h = mln_bind_mix(h, (uintptr_t)mt);
        h = mln_bind_mix(h, ((uint64_t)mt->target << 32) | mt->format);
        h = mln_bind_mix(h, ((uint64_t)(uint32_t)mt->width << 32) | (uint32_t)mt->height);
        h = mln_bind_mix(h, ((uint64_t)(uint32_t)mt->layers << 32) | (uint32_t)mt->levels);
        h = mln_bind_mix(h, ((uint64_t)(uint32_t)mt->depth << 32) | mt->samples);
        h = mln_bind_mix(h, mt->ds_mode); h = mln_bind_mix(h, mt->storage_addr); h = mln_bind_mix(h, mt->storage_size);
        for (int k = 0; k < 4; k++) h = mln_bind_mix(h, mt->swizzle[k]);
    }
    return h ? h : 1;
}
static void lower_bind_tex(MlnLowerer *L, uint32_t stage, uint32_t slot, uint64_t handle) {
    MlnLowerState *st = &L->st;
    uint32_t s = stage_slot(stage), sl = slot;
    if (sl >= MLN_LOWER_TEX_SLOTS) { L->stats.unsupported++; return; }
    uint32_t tic = (uint32_t)(handle & 0xFFFFFu), tsc = (uint32_t)((handle >> 20) & 0xFFFu);
    MlnDescPool *tp = (MlnDescPool *)st->tpool, *sp = (MlnDescPool *)st->spool;
    MlnLowerTexBind *b = &st->tex[s][sl];
    uint32_t old_sig = b->valid ? b->sig : 0;
    int was_valid = b->valid;
    memset(b, 0, sizeof *b);
    if (tp && tp->tex && tic < tp->count) {
        MlnTexSlot *e = &tp->tex[tic];
        b->texture = e->texture;
        if (e->has_view) { b->view = e->view; b->has_view = 1; }
        if (e->has_tex_swz) {  // b161: bound object's own swizzle
            for (int i = 0; i < 4; i++) b->tex_swz[i] = e->tex_swz[i];
            b->has_tex_swz = 1;
        }
    }
    if (sp && sp->smp && tsc < sp->count) b->sampler = &sp->smp[tsc];
    b->handle = (uint32_t)handle;
    b->valid = 1;
    b->sig = lower_texbind_sig(b);
    // b369: narrow plan-structure generation: only a valid/sig change alters plan_struct_key for textures.
    if (!was_valid || old_sig != b->sig) st->bind_gen++;
    st->tex_valid_mask[s] |= 1u << sl;
    L->stats.texbinds++;
}

// ---------------------------------------------------------------- init / reset

void mlnLowererResetState(MlnLowerer *L) {
    memset(&L->st, 0, sizeof L->st);
    L->attrib_count = 0;
    memset(L->attribs, 0, sizeof L->attribs);
    for (uint32_t i = 0; i < MLN_MAX_VERTEX_ATTRIBS; i++) mlnVertexAttribStateDefaults(&L->attribs[i]);
    L->stream_count = 0;
    memset(L->streams, 0, sizeof L->streams);
    for (uint32_t i = 0; i < MLN_MAX_VERTEX_STREAMS; i++) mlnVertexStreamStateDefaults(&L->streams[i]);
    for (uint32_t i = 0; i < MLN_MAX_COLOR_ATTACH; i++) mlnBlendStateDefaults(&L->blend_cfg[i]);
    mlnColorStateDefaults(&L->color_state);
    mlnChannelMaskStateDefaults(&L->chmask);
    mlnDepthStencilStateDefaults(&L->ds);
    mlnPolygonStateDefaults(&L->poly);
    mlnMultisampleStateDefaults(&L->ms);
    L->depth_clamp = 0;
    L->raster_discard = 0;
    L->prim_restart = 0;
    L->offset_units = L->offset_scale = L->offset_clamp = 0;
    L->line_width = 1.0f;
    L->point_size = 1.0f;
    memset(&L->cur_rt, 0, sizeof L->cur_rt);
    memset(&L->scope_rt, 0, sizeof L->scope_rt);
    L->rt_valid = 0;
    L->in_render = 0;
    L->scope_drop_depth = 0;
    L->feedback_depth_drops = 0;
    L->scope_id = 0;
    L->st.vp_w = 1.0f; L->st.vp_h = 1.0f;
    L->st.depth_near = 0.0f; L->st.depth_far = 1.0f;
    // b73: default scissor like legacy st.scissor (0,0,16384,16384), not 1x1 - a clear before the first SetScissor
    // must cover the whole target (vk_draw / vk_clear_* clamp it to the pass size)
    L->st.sc_w = 16384; L->st.sc_h = 16384;
}

void mlnLowererInit(MlnLowerer *L, const MlnLowerHooks *hooks) {
    memset(L, 0, sizeof *L);
    if (hooks) L->hooks = *hooks;
    mlnLowererResetState(L);
    L->pipe_cap = 64;
    L->pipes = (MlnPipeKey *)calloc(L->pipe_cap, sizeof(MlnPipeKey));
    L->ht_cap = 256;
    L->ht = (uint32_t *)calloc(L->ht_cap, sizeof(uint32_t));
}

void mlnLowererDestroy(MlnLowerer *L) {
    free(L->pipes);
    free(L->ht);
    L->pipes = NULL;
    L->ht = NULL;
    L->pipe_count = L->pipe_cap = 0;
    L->ht_cap = 0;
}

const MlnPipeKey *mlnLowererPipe(const MlnLowerer *L, uint32_t id) {
    if (!L || id >= L->pipe_count) return NULL;
    return &L->pipes[id];
}

// ---------------------------------------------------------------- pipeline interning

static int pipe_key_equal(const MlnPipeKey *a, const MlnPipeKey *b) {
    // hash field is at the very end; everything before it is compared byte-wise (struct is zero-initialised)
    return a->hash == b->hash && memcmp(a, b, offsetof(MlnPipeKey, hash)) == 0;
}

static uint32_t pipe_intern(MlnLowerer *L, MlnPipeKey *k) {
    // Word-at-a-time hash over the key (the byte-wise FNV here cost ~1.6us per draw on the device).
    const uint8_t *kb = (const uint8_t *)k;
    size_t kn = offsetof(MlnPipeKey, hash), ki = 0;
    uint64_t kh = 0x9e3779b97f4a7c15ull ^ (uint64_t)kn;
    for (; ki + 8 <= kn; ki += 8) {
        uint64_t v; memcpy(&v, kb + ki, 8);
        kh ^= v; kh *= 0xbf58476d1ce4e5b9ull; kh ^= kh >> 29;
    }
    if (ki < kn) { uint64_t t = 0; memcpy(&t, kb + ki, kn - ki); kh ^= t * 0x94d049bb133111ebull; }
    kh ^= kh >> 32; kh *= 0xd6e8feb86659fd93ull; kh ^= kh >> 32;
    k->hash = kh ? kh : 1;
    if (L->ht && L->ht_cap) {
        uint32_t mask = L->ht_cap - 1;
        uint32_t i = (uint32_t)k->hash & mask;
        for (uint32_t probe = 0; probe < L->ht_cap; probe++) {
            uint32_t e = L->ht[i];
            if (!e) break;
            if (pipe_key_equal(&L->pipes[e - 1], k)) return e - 1;
            i = (i + 1) & mask;
        }
    }
    if (L->pipe_count == L->pipe_cap) {
        uint32_t cap = L->pipe_cap ? L->pipe_cap * 2 : 64;
        MlnPipeKey *n = (MlnPipeKey *)realloc(L->pipes, (size_t)cap * sizeof(MlnPipeKey));
        if (!n) return 0xffffffffu;
        L->pipes = n;
        L->pipe_cap = cap;
    }
    uint32_t id = L->pipe_count++;
    L->pipes[id] = *k;
    L->stats.pipelines++;
    if (L->ht && L->ht_cap) {
        if ((L->pipe_count + 1) * 2 >= L->ht_cap) {  // grow and rehash
            uint32_t ncap = L->ht_cap * 2;
            uint32_t *nt = (uint32_t *)calloc(ncap, sizeof(uint32_t));
            if (nt) {
                free(L->ht);
                L->ht = nt;
                L->ht_cap = ncap;
                uint32_t mask = ncap - 1;
                for (uint32_t j = 0; j < L->pipe_count; j++) {
                    uint32_t i = (uint32_t)L->pipes[j].hash & mask;
                    while (L->ht[i]) i = (i + 1) & mask;
                    L->ht[i] = j + 1;
                }
            }
        } else {
            uint32_t mask = L->ht_cap - 1;
            uint32_t i = (uint32_t)L->pipes[id].hash & mask;
            while (L->ht[i]) i = (i + 1) & mask;
            L->ht[i] = id + 1;
        }
    }
    return id;
}

// ---------------------------------------------------------------- render scopes

static int rt_equal(const MlnRenderTargets *a, const MlnRenderTargets *b) {
    return memcmp(a, b, sizeof *a) == 0;
}

static int rt_nonempty(const MlnRenderTargets *rt) {
    if (rt->depth) return 1;
    for (uint32_t i = 0; i < rt->color_count && i < MLN_MAX_COLOR_ATTACH; i++)
        if (rt->color[i]) return 1;
    return 0;
}

static void close_scope(MlnLowerer *L) {
    if (!L->in_render) return;
    L->in_render = 0;
    L->scope_drop_depth = 0;
    if (L->hooks.end_render) L->hooks.end_render(L->hooks.user, L->scope_id);
}

// b246: is `tex` currently bound as a sampled texture in any stage slot?  (Bound slots only; a stale slot never read
// by the program can cause a conservative drop of a depth attachment that is not needed anyway - depth test/write off.)
static int bound_as_texture(const MlnLowerer *L, const MlnTexture *tex) {
    if (!tex) return 0;
    for (uint32_t s = 0; s < MLN_LOWER_STAGES; s++)
        for (uint32_t i = 0; i < MLN_LOWER_TEX_SLOTS; i++)
            if (L->st.tex[s][i].valid && L->st.tex[s][i].texture == tex) return 1;
    return 0;
}

// force_depth: a depth/stencil clear must keep the depth attachment even when the current draw state has depth off.
static void open_scope_ex(MlnLowerer *L, int force_depth) {
    if (L->in_render || !L->rt_valid) return;
    L->in_render = 1;
    L->scope_id++;
    L->stats.scopes++;
    L->scope_rt = L->cur_rt;
    L->scope_drop_depth = 0;
    // b246: depth feedback loop avoidance.  A pass that samples the same image it exposes as depth attachment is
    // undefined in Vulkan (Maleoon samples garbage/zero).  NVN draws such a pass with depth test and depth write both
    // disabled (e.g. the 1600x900 R16F linear-depth encode: ds 000004, fs 12830618 samples the D32F target).  With no
    // depth test/write/stencil the attachment has no function in this Scope, so omit it and build the pipeline without
    // depth.  If a later draw in the same scope needs depth, emit_draw closes this scope and reopens with depth.
    if (L->scope_rt.depth && !force_depth && !L->ds.depth_test && !L->ds.depth_write && !L->ds.stencil_test &&
        bound_as_texture(L, L->scope_rt.depth)) {
        L->scope_rt.depth = NULL;
        L->scope_rt.depth_has_view = 0;
        L->scope_drop_depth = 1;
        L->feedback_depth_drops++;
    }
    if (L->hooks.begin_render) L->hooks.begin_render(L->hooks.user, &L->scope_rt, L->scope_id);
}

static void open_scope(MlnLowerer *L) { open_scope_ex(L, 0); }

// ---------------------------------------------------------------- pipeline key from the resolved state

static void build_pipe_key(MlnLowerer *L, MlnPipeKey *k, uint32_t mode) {
    memset(k, 0, sizeof *k);
    const MlnLowerState *st = &L->st;
    k->program = (uint64_t)(uintptr_t)st->program;
    k->topology = (uint8_t)mlnLowererVkTopology(mode);
    k->prim_restart = L->prim_restart;

    const MlnRenderTargets *rt = L->in_render ? &L->scope_rt : &L->cur_rt;
    uint32_t cc = rt->color_count < MLN_MAX_COLOR_ATTACH ? rt->color_count : MLN_MAX_COLOR_ATTACH;
    while (cc > 0 && !rt->color[cc - 1]) cc--;
    k->color_count = (uint8_t)cc;
    uint32_t samples = 1;
    for (uint32_t t = 0; t < cc; t++) {
        MlnTexture *tex = rt->color[t];
        uint32_t cf = tex ? tex->format : 0;
        // b108: a render-target view that overrides the format (setmask & 4) - NVN's sRGB twin view of the display
        // target (legacy view_format()). The pipeline must be made for that attachment format (vk_begin_render uses it).
        if (tex && rt->color_has_view[t] && (rt->color_view[t].setmask & 4) && rt->color_view[t].format)
            cf = rt->color_view[t].format;
        k->color_format[t] = cf;
        if (tex && tex->samples > samples) samples = (uint32_t)tex->samples;
    }
    if (rt->depth) {
        k->has_depth = 1;
        k->depth_format = rt->depth->format;
        if (rt->depth->samples > samples) samples = (uint32_t)rt->depth->samples;
    }
    if (L->ms.enable && L->ms.samples > samples) samples = L->ms.samples;
    k->samples = (uint8_t)(samples > 255 ? 255 : samples);

    k->logic_op = L->color_state.logic_op;
    k->blend_enable_mask = L->color_state.blend_enable_mask;
    for (uint32_t t = 0; t < MLN_MAX_COLOR_ATTACH; t++) {
        const MlnBlendState *b = &L->blend_cfg[t];
        k->blend[t].src_c = b->src_color;
        k->blend[t].dst_c = b->dst_color;
        k->blend[t].src_a = b->src_alpha;
        k->blend[t].dst_a = b->dst_alpha;
        k->blend[t].op_c = b->color_op;
        k->blend[t].op_a = b->alpha_op;
        k->write_mask[t] = (uint8_t)((L->chmask.mask >> (t * 4)) & 0xF);
    }

    k->depth_test = L->ds.depth_test;
    k->depth_write = L->ds.depth_write;
    k->depth_func = L->ds.depth_func;
    k->stencil_test = L->ds.stencil_test;
    k->front_func = L->ds.front_func;
    k->back_func = L->ds.back_func;
    k->front_fail = L->ds.front_fail;
    k->front_zfail = L->ds.front_zfail;
    k->front_zpass = L->ds.front_zpass;
    k->back_fail = L->ds.back_fail;
    k->back_zfail = L->ds.back_zfail;
    k->back_zpass = L->ds.back_zpass;
    k->stencil_ref = st->stencil_ref;
    k->stencil_read_mask = st->stencil_read_mask & 0xFF;
    k->stencil_write_mask = st->stencil_write_mask & 0xFF;

    k->cull = L->poly.cull;
    k->front_face = L->poly.front_face;
    k->poly_mode = L->poly.polygon_mode;
    k->depth_clamp = L->depth_clamp;
    k->raster_discard = L->raster_discard;
    k->alpha_to_coverage = L->ms.alpha_to_coverage ? 1 : 0;

    uint32_t ac = L->attrib_count < MLN_MAX_VERTEX_ATTRIBS ? L->attrib_count : MLN_MAX_VERTEX_ATTRIBS;
    k->attrib_count = (uint16_t)ac;
    for (uint32_t i = 0; i < ac; i++) {
        k->attrib_format[i] = L->attribs[i].format;
        k->attrib_stream[i] = L->attribs[i].stream;
        int64_t off = L->attribs[i].offset;
        if (off < -2147483648ll || off > 2147483647ll) off = 0;
        k->attrib_offset[i] = (int32_t)off;
    }
    uint32_t sc = L->stream_count < MLN_MAX_VERTEX_STREAMS ? L->stream_count : MLN_MAX_VERTEX_STREAMS;
    k->stream_count = (uint16_t)sc;
    for (uint32_t i = 0; i < sc; i++) {
        k->stream_stride[i] = L->streams[i].stride;
        k->stream_divisor[i] = L->streams[i].divisor;
    }
    // b360: precompute which streams the attributes actually read and the highest attribute byte end per stream,
    // so the Vulkan draw path does not rescan all attributes for every stream of every draw.
    uint32_t used = 0;
    for (uint32_t i = 0; i < ac; i++) {
        uint32_t s = k->attrib_stream[i];
        if (s >= MLN_MAX_VERTEX_STREAMS) continue;
        used |= 1u << s;
        int64_t ao = (int64_t)k->attrib_offset[i];
        if (ao > 0) {
            uint64_t e = (uint64_t)ao + 16;
            if (e > k->stream_maxoff[s]) k->stream_maxoff[s] = (uint32_t)e;
        }
    }
    k->stream_used_mask = used;
}

// ---------------------------------------------------------------- op walk

static void apply_op(MlnLowerer *L, const MlnCmdBuffer *cb, const MlnOp *op);

static void walk(MlnLowerer *L, const MlnCmdBuffer *cb) {
    if (!cb) return;
    for (uint32_t i = 0; i < cb->op_count; i++) apply_op(L, cb, &cb->ops[i]);
}

static void emit_draw(MlnLowerer *L, const MlnOp *op) {
    uint64_t et0 = g_mln_low_prof ? low_now() : 0;
    const MlnLowerState *st = &L->st;
    if (!L->rt_valid) { L->stats.unsupported++; return; }
    // b246: keep the open scope's effective attachment set in sync with this draw's depth usage (see open_scope_ex).
    if (L->in_render) {
        int need_depth = L->ds.depth_test || L->ds.depth_write || L->ds.stencil_test;
        if ((L->scope_drop_depth && need_depth) ||
            (!L->scope_drop_depth && L->scope_rt.depth && !need_depth && bound_as_texture(L, L->scope_rt.depth)))
            close_scope(L);
    }
    open_scope(L);
    MlnLowerDraw d;
    memset(&d, 0, sizeof d);
    d._pad = 0;
    MlnPipeKey k;
    if (op->hdr.code == MLN_OP_DRAW) {
        d.mode = op->draw.mode;
        d.first_vertex = op->draw.first_vertex;
        d.vertex_count = op->draw.vertex_count;
        d.first_instance = op->draw.first_instance;
        d.instance_count = op->draw.instance_count;
        L->stats.draws++;
    } else {
        d.indexed = 1;
        d.index_type = (uint8_t)(op->draw_indexed.index_type & 3);
        d.index_addr = op->draw_indexed.index_addr;
        d.mode = op->draw_indexed.mode;
        d.index_count = op->draw_indexed.index_count;
        d.instance_count = op->draw_indexed.instance_count;
        d.vertex_offset = op->draw_indexed.vertex_offset;
        d.base_instance = op->draw_indexed.base_instance;
        d.first_instance = op->draw_indexed.base_instance;
        L->stats.draws++;
        L->stats.indexed_draws++;
    }
    uint64_t etk = g_mln_low_prof ? low_now() : 0;
    build_pipe_key(L, &k, d.mode);
    if (g_mln_low_prof) { uint64_t n = low_now(); g_low_pipekey_ns += n - etk; etk = n; }
    uint32_t id = pipe_intern(L, &k);
    if (g_mln_low_prof) { uint64_t n = low_now(); g_low_pipeintern_ns += n - etk; etk = n; }
    d.pipe_id = id;
    d.pipe_hash = k.hash;
    d.key = (id != 0xffffffffu) ? &L->pipes[id] : NULL;
    d.rt_index = L->scope_id;
    if (L->hooks.draw) L->hooks.draw(L->hooks.user, &d, st);
    if (g_mln_low_prof) g_low_emit_ns += low_now() - et0;
}

static void apply_op(MlnLowerer *L, const MlnCmdBuffer *cb, const MlnOp *op) {
    MlnLowerState *st = &L->st;
    if (g_mln_low_prof && op->hdr.code < MLN_OP_COUNT) g_low_op_hist[op->hdr.code]++;
    switch (op->hdr.code) {
        case MLN_OP_BIND_PROGRAM: st->program = op->bind_program.program; break;
        case MLN_OP_BIND_UNIFORM: {
            uint32_t s = stage_slot(op->bind_uniform.stage), sl = op->bind_uniform.slot;
            if (sl < MLN_LOWER_UNI_SLOTS) {
                // b369: plan_struct_key only sees valid+size, not addr; bump the generation on those changes only.
                if (!st->uni[s][sl].valid || st->uni[s][sl].size != op->bind_uniform.size) st->bind_gen++;
                st->uni[s][sl].addr = op->bind_uniform.addr;
                st->uni[s][sl].size = op->bind_uniform.size;
                st->uni[s][sl].valid = 1;
            } else L->stats.unsupported++;
            break;
        }
        case MLN_OP_BIND_STORAGE: {
            uint32_t s = stage_slot(op->bind_storage.stage), sl = op->bind_storage.slot;
            if (sl < MLN_LOWER_SSBO_SLOTS) {
                if (!st->ssbo[s][sl].valid || st->ssbo[s][sl].size != op->bind_storage.size) st->bind_gen++;
                st->ssbo[s][sl].addr = op->bind_storage.addr;
                st->ssbo[s][sl].size = op->bind_storage.size;
                st->ssbo[s][sl].valid = 1;
            } else L->stats.unsupported++;
            break;
        }
        case MLN_OP_BIND_TEXTURE:
            lower_bind_tex(L, op->bind_texture.stage, op->bind_texture.slot, op->bind_texture.handle);
            break;
        case MLN_OP_BIND_TEXTURES_DEFERRED: {  // (stage, first, count, guest array of 64-bit handles) as they are now
            L->stats.texdeferred++;
            uint32_t stage = op->bind_tex_deferred.stage, first = op->bind_tex_deferred.first,
                     count = op->bind_tex_deferred.count;
            uint64_t gp = op->bind_tex_deferred.guest_handles;
            if (gp >= 0x1000 && gp < (1ull << 40) && count && first < MLN_LOWER_TEX_SLOTS) {
                const uint8_t *hp = (const uint8_t *)(uintptr_t)gp;
                for (uint32_t i = 0; i < count && first + i < MLN_LOWER_TEX_SLOTS; i++) {
                    uint64_t h;
                    memcpy(&h, hp + (size_t)i * 8, 8);
                    lower_bind_tex(L, stage, first + i, h);
                }
            } else L->stats.unsupported++;
            break;
        }
        case MLN_OP_BIND_VERTEX_BUFFER: {
            uint32_t s = op->bind_vertex_buffer.stream;
            if (s < MLN_MAX_VERTEX_STREAMS) {
                st->vb[s].addr = op->bind_vertex_buffer.addr;
                st->vb[s].size = op->bind_vertex_buffer.size;
                st->vb[s].stride = op->bind_vertex_buffer.stride;
                st->vb[s].bound = 1;
            } else L->stats.unsupported++;
            break;
        }
        case MLN_OP_SET_VERTEX_ATTRIBS: {  // b92: first_index is the side-table index (mln_cmd.c attrib_snap_push), not a partial-bind start
            uint32_t si = op->set_vertex_attribs.first_index, n = op->set_vertex_attribs.count;
            if (n > MLN_MAX_VERTEX_ATTRIBS) n = MLN_MAX_VERTEX_ATTRIBS;
            L->attrib_count = n;
            for (uint32_t i = 0; i < n; i++) {
                if (cb && si + i < cb->attrib_snap_count) L->attribs[i] = cb->attrib_snap[si + i];
                else mlnVertexAttribStateDefaults(&L->attribs[i]);
            }
            break;
        }
        case MLN_OP_SET_VERTEX_STREAMS: {
            uint32_t si = op->set_vertex_streams.first_index, n = op->set_vertex_streams.count;
            if (n > MLN_MAX_VERTEX_STREAMS) n = MLN_MAX_VERTEX_STREAMS;
            L->stream_count = n;
            for (uint32_t i = 0; i < n; i++) {
                if (cb && si + i < cb->stream_snap_count) L->streams[i] = cb->stream_snap[si + i];
                else mlnVertexStreamStateDefaults(&L->streams[i]);
            }
            break;
        }
        case MLN_OP_SET_BLEND_STATE: L->blend_cfg[op->set_blend_state.state.target & 7] = op->set_blend_state.state; break;
        case MLN_OP_SET_COLOR_STATE: L->color_state = op->set_color_state.state; break;
        case MLN_OP_SET_CHANNEL_MASK_STATE: L->chmask = op->set_channel_mask.state; break;
        case MLN_OP_SET_DEPTH_STENCIL_STATE: L->ds = op->set_depth_stencil.state; break;
        case MLN_OP_SET_POLYGON_STATE:
            L->poly = op->set_polygon.state;
            st->offset_enables = op->set_polygon.state.offset_enables;
            break;
        case MLN_OP_SET_MULTISAMPLE_STATE: L->ms = op->set_multisample.state; break;
        case MLN_OP_SET_RENDER_TARGETS: {
            uint32_t ri = op->set_render_targets.rt_index;
            if (cb && ri < cb->rt_count) {
                if (L->in_render && !rt_equal(&L->cur_rt, &cb->rts[ri])) close_scope(L);
                L->cur_rt = cb->rts[ri];
                L->rt_valid = (uint8_t)rt_nonempty(&L->cur_rt);
            }
            break;
        }
        case MLN_OP_SET_VIEWPORT:
            st->vp_x = op->viewport.vx; st->vp_y = op->viewport.vy;
            st->vp_w = op->viewport.vw; st->vp_h = op->viewport.vh;
            break;
        case MLN_OP_SET_SCISSOR:
            st->sc_x = op->scissor.sx; st->sc_y = op->scissor.sy;
            st->sc_w = op->scissor.sw; st->sc_h = op->scissor.sh;
            break;
        case MLN_OP_SET_DEPTH_RANGE: st->depth_near = op->depth_range.near_z; st->depth_far = op->depth_range.far_z; break;
        case MLN_OP_SET_BLEND_COLOR: memcpy(st->blend_const, op->blend_color.color, sizeof st->blend_const); break;
        case MLN_OP_SET_STENCIL_REF: st->stencil_ref = op->u32.v; break;
        case MLN_OP_SET_STENCIL_MASK: st->stencil_write_mask = op->u32.v; break;
        case MLN_OP_SET_STENCIL_VALUE_MASK: st->stencil_read_mask = op->u32.v; break;
        case MLN_OP_SET_DEPTH_BOUNDS: break;  // dynamic, not in the key
        case MLN_OP_SET_POLYGON_OFFSET:
            // NVN nvnCommandBufferSetPolygonOffsetClamp(cmd, offsetFactor, offsetUnits, clamp): the shim stored arg0
            // (factor = Vk slopeFactor) in .units and arg1 (units = Vk constantFactor) in .scale (legacy exec.c
            // applies st.poly_offset as vkCmdSetDepthBias(cb, f[1], f[2], f[0])).  Keep that mapping here.
            L->offset_units = op->polygon_offset.scale; L->offset_scale = op->polygon_offset.units;
            L->offset_clamp = op->polygon_offset.clamp;
            st->offset_scale = op->polygon_offset.units;
            st->offset_units = op->polygon_offset.scale;
            st->offset_clamp = op->polygon_offset.clamp;
            {   // b205: trace the op payload vs the resolved state (dfsk showed -10.5556 / -0.211111)
                static int po_n; static float pl[3];
                float u_ = op->polygon_offset.units, sc_ = op->polygon_offset.scale, cl_ = op->polygon_offset.clamp;
                if (po_n < 30 && (u_ != pl[0] || sc_ != pl[1] || cl_ != pl[2])) {
                    pl[0] = u_; pl[1] = sc_; pl[2] = cl_; po_n++;
                    LOG("[mln] polow#%d op=%g,%g,%g -> st.units=%g st.scale=%g off(u=%u s=%u e=%u)\n", po_n,
                        (double)u_, (double)sc_, (double)cl_, (double)st->offset_units, (double)st->offset_scale,
                        (unsigned)offsetof(MlnLowerState, offset_units), (unsigned)offsetof(MlnLowerState, offset_scale),
                        (unsigned)offsetof(MlnLowerState, offset_enables));
                }
            }
            break;
        case MLN_OP_SET_LINE_WIDTH: L->line_width = op->f32.v; break;
        case MLN_OP_SET_POINT_SIZE: L->point_size = op->f32.v; break;
        case MLN_OP_SET_DEPTH_CLAMP: L->depth_clamp = op->u32.v ? 1 : 0; break;
        case MLN_OP_SET_RASTERIZER_DISCARD: L->raster_discard = op->u32.v ? 1 : 0; break;
        case MLN_OP_SET_TEXTURE_POOL: st->tpool = op->ptr.ptr; break;
        case MLN_OP_SET_SAMPLER_POOL: st->spool = op->ptr.ptr; break;
        case MLN_OP_SET_TILED_CACHE: case MLN_OP_SET_SCRATCH_MEMORY: break;
        case MLN_OP_UPDATE_UNIFORM: {
            L->stats.update_uniforms++;
            // b77: replay the record-time payload (owned), not the live src bytes
            const void *usrc = op->update_uniform.owned ? op->update_uniform.owned : op->update_uniform.src;
            if (L->hooks.update_uniform) L->hooks.update_uniform(L->hooks.user, op->update_uniform.dst_addr, op->update_uniform.size, usrc);
            break;
        }
        case MLN_OP_REPORT_COUNTER:
            // b115: the counter TYPE lives in op->counter.slot (mlnCmdReportCounterAt: slot = nvnCounterType);
            // op->counter.mode is only set by the (unused) slot-based setter, so the type used to reach the hook as 0.
            L->stats.counter_ops++;
            if (L->hooks.report_counter) L->hooks.report_counter(L->hooks.user, op->counter.slot, op->counter.addr);
            break;
        case MLN_OP_RESET_COUNTER:
            L->stats.counter_ops++;
            break;
        case MLN_OP_BARRIER:
            if (L->hooks.barrier) L->hooks.barrier(L->hooks.user, &op->barrier);
            break;
        case MLN_OP_DRAW: case MLN_OP_DRAW_INDEXED: emit_draw(L, op); break;
        case MLN_OP_CLEAR_COLOR:
            // clears are in-pass commands (vkCmdClearAttachments): make sure a scope is open, never close it
            if (L->rt_valid) open_scope(L);
            L->stats.clears++;
            if (L->hooks.clear_color) L->hooks.clear_color(L->hooks.user, op->clear_color.index, op->clear_color.color, op->clear_color.mask,
                                                           st->sc_x, st->sc_y, st->sc_w, st->sc_h);
            break;
        case MLN_OP_CLEAR_DEPTH_STENCIL:
            // b246: a depth/stencil clear always needs the depth attachment in the scope.
            if (L->rt_valid) {
                if (L->in_render && L->scope_drop_depth) close_scope(L);
                open_scope_ex(L, 1);
            }
            L->stats.clears++;
            if (L->hooks.clear_depth_stencil) L->hooks.clear_depth_stencil(L->hooks.user, op->clear_depth_stencil.depth_enable, op->clear_depth_stencil.depth, op->clear_depth_stencil.stencil_value, op->clear_depth_stencil.stencil_mask,
                                                                         st->sc_x, st->sc_y, st->sc_w, st->sc_h);
            break;
        case MLN_OP_CLEAR_TEXTURE:
            // b77: a clear of the texture *itself* (its own throwaway render target), not an in-pass clear: close the
            // current scope first (legacy exec.c CMD_CLEAR_TEXTURE does vk_end_pass() and restores the targets after);
            // the next draw opens the scope again on the same render targets
            close_scope(L);
            L->stats.clears++;
            if (L->hooks.clear_texture) L->hooks.clear_texture(L->hooks.user, op->clear_texture.texture, &op->clear_texture.view, op->clear_texture.has_view != 0, op->clear_texture.region, op->clear_texture.color, op->clear_texture.mask);
            break;
        case MLN_OP_COPY_BUFFER_TO_TEXTURE:
            // b290: movie (Demo165_5) uploads its decoded frame with copy-buffer-to-texture; a copy runs outside any
            // render pass (legacy exec.c copy_buffer_to_texture ends the pass first), so close the current scope.
            close_scope(L);
            if (L->hooks.copy_buffer_to_texture)
                L->hooks.copy_buffer_to_texture(L->hooks.user, op->copy_buffer_to_texture.src, op->copy_buffer_to_texture.texture,
                                                &op->copy_buffer_to_texture.view, op->copy_buffer_to_texture.has_view != 0,
                                                op->copy_buffer_to_texture.region, op->copy_buffer_to_texture.row_stride,
                                                op->copy_buffer_to_texture.image_stride);
            break;
        case MLN_OP_DISPATCH:
            close_scope(L);
            L->stats.dispatches++;
            if (L->hooks.dispatch) L->hooks.dispatch(L->hooks.user, (uint64_t)(uintptr_t)st->program, op->dispatch.gx, op->dispatch.gy, op->dispatch.gz, st);
            break;
        case MLN_OP_CALL:
            L->stats.calls++;
            walk(L, op->call.sub);
            break;
        default: break;
    }
}

// The side tables (rts/attrib_snap/stream_snap) live on the MlnCmdBuffer the op was recorded in, so apply_op takes the
// buffer it is walking (sub-buffers reached through CALL included: b51 fix, they used to lose their attribute/stream
// snapshots and render targets).
uint32_t mlnLowerSubmit(MlnLowerer *L, MlnCmdBuffer *cb) {
    if (!L || !cb) return 0;
    uint32_t before = L->stats.draws;
    L->feedback_depth_drops = 0;  // b246 diagnostic: count feedback-loop scopes dropped by THIS submission
    uint64_t wt0 = g_mln_low_prof ? low_now() : 0;
    walk(L, cb);
    if (g_mln_low_prof) g_low_walk_ns += low_now() - wt0;
    close_scope(L);  // the submit ends any open render scope
    return L->stats.draws - before;
}
// ---------------------------------------------------------------- selftest (mock Vulkan hooks; no GPU)

typedef struct MockVk {
    uint32_t begin, end, draws, clears, dispatch;
    uint32_t begin_ids[8], end_ids[8];
    const MlnTexture *begin_depth[8];
    uint32_t draw_pipe[16], draw_scope[16];
    uint32_t draw_indexed[16];
    uint32_t draw_pipe_count;
} MockVk;

static void mock_begin(void *u, const MlnRenderTargets *rt, uint32_t id) { MockVk *m = (MockVk *)u; if (m->begin < 8) { m->begin_ids[m->begin] = id; m->begin_depth[m->begin] = rt ? rt->depth : NULL; } m->begin++; }
static void mock_end(void *u, uint32_t id) { MockVk *m = (MockVk *)u; if (m->end < 8) m->end_ids[m->end] = id; m->end++; }
static void mock_clear(void *u, uint32_t i, const float c[4], uint32_t mask, int32_t sx, int32_t sy, int32_t sw, int32_t sh) { MockVk *m = (MockVk *)u; m->clears++; (void)i; (void)c; (void)mask; (void)sx; (void)sy; (void)sw; (void)sh; }
static void mock_draw(void *u, const MlnLowerDraw *d, const MlnLowerState *st) {
    MockVk *m = (MockVk *)u;
    (void)st;
    if (m->draws < 16) { m->draw_pipe[m->draws] = d->pipe_id; m->draw_scope[m->draws] = d->rt_index; m->draw_indexed[m->draws] = d->indexed; }
    m->draws++;
}
static void mock_dispatch(void *u, uint64_t prog, uint32_t gx, uint32_t gy, uint32_t gz, const MlnLowerState *st) { MockVk *m = (MockVk *)u; m->dispatch++; (void)prog; (void)gx; (void)gy; (void)gz; (void)st; }

int mlnLowerSelftest(void) {
#if !defined(__OHOS__) && !defined(__linux__) && !defined(__ANDROID__) && !defined(__APPLE__)
    // Windows' C runtime raises on memory misuse instead of red-zoning silently in the harness.  Use a heap object.
#endif
    MlnLowerer *L = (MlnLowerer *)calloc(1, sizeof(MlnLowerer));
    if (!L) return 1;
    MockVk m;
    memset(&m, 0, sizeof m);
    MlnLowerHooks h;
    memset(&h, 0, sizeof h);
    h.user = &m;
    h.begin_render = mock_begin;
    h.end_render = mock_end;
    h.clear_color = mock_clear;
    h.draw = mock_draw;
    h.dispatch = mock_dispatch;
    mlnLowererInit(L, &h);

    uint32_t fail = 0;
#define CHK(c) do { if (!(c)) { fail++; LOG("[mln] lower selftest FAIL %d: %s\n", __LINE__, #c); } } while (0)

    MlnCmdBuffer *cb = mlnCmdBufferCreate();
    MlnCmdBuffer *sub = mlnCmdBufferCreate();
    MlnProgram *prog = (MlnProgram *)calloc(1, sizeof(MlnProgram));
    MlnTexture *c0 = (MlnTexture *)calloc(1, sizeof(MlnTexture));
    MlnTexture *d0 = (MlnTexture *)calloc(1, sizeof(MlnTexture));
    c0->format = 0x1A; c0->samples = 1;
    d0->format = 0x2C; d0->samples = 1;

    mlnCmdBufferBegin(cb);
    MlnVertexAttribState at[32];
    for (int i = 0; i < 32; i++) mlnVertexAttribStateDefaults(&at[i]);
    mlnVertexAttribStateSetFormat(&at[0], 0x23, 0);  // float3
    mlnVertexAttribStateSetStreamIndex(&at[0], 0);
    mlnVertexAttribStateSetFormat(&at[1], 0x28, 12); // float2
    mlnVertexAttribStateSetStreamIndex(&at[1], 0);
    mlnCmdSetVertexAttribs(cb, 2, at);
    MlnVertexStreamState ss[17];
    for (int i = 0; i < 17; i++) mlnVertexStreamStateDefaults(&ss[i]);
    mlnVertexStreamStateSetStride(&ss[0], 20);
    mlnCmdSetVertexStreams(cb, 1, ss);
    mlnCmdBindVertexBuffer(cb, 0, 0x100000ull, 4096, 0);
    mlnCmdBindProgram(cb, prog);
    mlnCmdBindUniform(cb, 1, 0, 0x200000ull, 256);
    mlnCmdBindStorage(cb, 1, 0, 0x300000ull, 512);
    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    rt.color_count = 2;
    rt.color[0] = c0; rt.color[1] = c0;
    rt.depth = d0;
    mlnCmdSetRenderTargets(cb, &rt);
    mlnCmdSetViewport(cb, 0, 0, 1920, 1080, 0, 1);
    mlnCmdSetScissor(cb, 0, 0, 1920, 1080);
    mlnCmdSetDepthRange(cb, 0.0f, 1.0f);
    MlnBlendState bl; mlnBlendStateDefaults(&bl);
    bl.target = 0; bl.src_color = 4; bl.dst_color = 5; bl.src_alpha = 1; bl.dst_alpha = 1; bl.color_op = 0; bl.alpha_op = 0;
    mlnCmdSetBlendState(cb, &bl);
    MlnColorState cs; mlnColorStateDefaults(&cs);
    cs.blend_enable_mask = 1; cs.logic_op = 3;
    mlnCmdSetColorState(cb, &cs);
    MlnDepthStencilState ds; mlnDepthStencilStateDefaults(&ds);
    ds.depth_test = 1; ds.depth_write = 1; ds.depth_func = 1;
    mlnCmdSetDepthStencilState(cb, &ds);
    MlnPolygonState ps; mlnPolygonStateDefaults(&ps);
    mlnPolygonStateSetCullFace(&ps, 2); mlnPolygonStateSetFrontFace(&ps, 1); mlnPolygonStateSetPolygonMode(&ps, 2);
    mlnCmdSetPolygonState(cb, &ps);
    mlnCmdDraw(cb, 4, 0, 3, 0, 1);   // draw 0: state A
    mlnCmdDraw(cb, 4, 3, 6, 0, 2);   // draw 1: state A (same pipeline)
    ds.depth_write = 0;
    mlnCmdSetDepthStencilState(cb, &ds);
    mlnCmdDraw(cb, 4, 0, 3, 0, 1);   // draw 2: state B (new pipeline, same scope)
    float clr[4] = {0, 0, 0, 1};
    mlnCmdClearColor(cb, 0, clr, 0xF);  // in-pass clear: opens the scope if needed, never closes it (MLN_OP_CLEAR_COLOR)
    mlnCmdDrawIndexed(cb, 4, 1, 0x400000ull, 6, 1, 0, 0);  // draw 3: same scope 1, state B (pipeline reuse)
    mlnCmdBufferEnd(sub);
    mlnCmdBufferBegin(sub);
    mlnCmdSetViewport(sub, 0, 0, 960, 540, 0, 1);
    mlnCmdDraw(sub, 4, 0, 3, 0, 1);  // sub draw: inherits state B, same scope 1
    mlnCmdBufferEnd(sub);
    MlnCmdBuffer *snap = mlnCmdBufferTakeSnapshot(cb, sub);  // what CallCommands snapshots: the 1-draw version
    mlnCmdBufferBegin(sub);  // BOTW re-records sub lists before the parent is submitted; the snapshot must not change
    mlnCmdDraw(sub, 4, 0, 3, 0, 1);
    mlnCmdDraw(sub, 4, 0, 3, 0, 1);
    mlnCmdBufferEnd(sub);
    CHK(sub->draw_count == 2);
    mlnCmdCall(cb, snap);
    mlnCmdBufferEnd(cb);

    uint32_t nd = mlnLowerSubmit(L, cb);
    CHK(nd == 5);
    CHK(L->stats.draws == 5);
    CHK(L->stats.indexed_draws == 1);
    // (b220 / review2 A-4: the first five draws share one begin/end - a clear is an in-pass op now, it does not close
    // the scope; ids are 1 for both the begin and the end)
    CHK(L->stats.scopes == 1);
    CHK(L->stats.pipelines == 2);
    CHK(L->stats.clears == 1);
    CHK(L->stats.calls == 1);
    CHK(m.begin == 1 && m.end == 1);
    CHK(m.begin_ids[0] == 1 && m.end_ids[0] == 1);
    CHK(m.draws == 5);
    CHK(m.draw_pipe[0] == m.draw_pipe[1]);                 // same state -> same pipeline
    CHK(m.draw_pipe[2] != m.draw_pipe[0]);                 // depth write changed -> new pipeline
    CHK(m.draw_pipe[3] == m.draw_pipe[2]);                 // indexed draw reuses state B pipeline
    CHK(m.draw_pipe[4] == m.draw_pipe[2]);                 // sub buffer inherits state B pipeline
    CHK(m.draw_indexed[3] == 1 && m.draw_indexed[0] == 0);
    CHK(m.draw_scope[0] == 1 && m.draw_scope[1] == 1 && m.draw_scope[2] == 1 && m.draw_scope[3] == 1 && m.draw_scope[4] == 1);
    const MlnPipeKey *k = mlnLowererPipe(L, m.draw_pipe[0]);
    CHK(k && k->color_count == 2 && k->has_depth == 1 && k->depth_format == 0x2C && k->attrib_count == 2);
    CHK(k && k->stream_count == 1 && k->stream_stride[0] == 20 && k->attrib_offset[1] == 12);
    CHK(k && k->blend_enable_mask == 1 && k->blend[0].src_c == 4 && k->cull == 2 && k->topology == 3);
    CHK(k && k->depth_test == 1 && k->depth_write == 1 && k->depth_func == 1);
    const MlnPipeKey *kb = mlnLowererPipe(L, m.draw_pipe[2]);
    CHK(kb && kb->depth_write == 0);
    // compute dispatch path
    mlnLowererResetState(L);
    mlnCmdBufferBegin(cb);
    mlnCmdBindProgram(cb, prog);
    mlnCmdDispatch(cb, 8, 4, 1);
    mlnCmdBufferEnd(cb);
    mlnLowerSubmit(L, cb);
    CHK(m.dispatch == 1);

    // b92: a *second* vertex-state bind inside one recording must take effect. The op's first_index is the index into
    // the cb's attrib_snap/stream_snap side tables; before b92 apply_op only honoured the op whose index was 0, so
    // every draw after the first bind of a recording kept the very first attrib/stream state (title text drew with
    // the 0x16/stride-8 layout of the first UI bind instead of its own 0x22/stride-28 one).
    mlnLowererResetState(L);
    mlnCmdBufferBegin(cb);
    MlnVertexAttribState at_a[2];
    for (int i = 0; i < 2; i++) mlnVertexAttribStateDefaults(&at_a[i]);
    mlnVertexAttribStateSetFormat(&at_a[0], 0x23, 0); mlnVertexAttribStateSetStreamIndex(&at_a[0], 0);
    mlnVertexAttribStateSetFormat(&at_a[1], 0x28, 12); mlnVertexAttribStateSetStreamIndex(&at_a[1], 0);
    mlnCmdSetVertexAttribs(cb, 2, at_a);  // snap[0..1]
    MlnVertexAttribState at_b[1];
    mlnVertexAttribStateDefaults(&at_b[0]);
    mlnVertexAttribStateSetFormat(&at_b[0], 0x22, 0); mlnVertexAttribStateSetStreamIndex(&at_b[0], 0);
    mlnCmdSetVertexAttribs(cb, 1, at_b);  // snap[2] — the state the draw must see
    MlnVertexStreamState st_a[1];
    mlnVertexStreamStateDefaults(&st_a[0]);
    mlnVertexStreamStateSetStride(&st_a[0], 20);
    mlnCmdSetVertexStreams(cb, 1, st_a);  // snap[0]
    MlnVertexStreamState st_b[1];
    mlnVertexStreamStateDefaults(&st_b[0]);
    mlnVertexStreamStateSetStride(&st_b[0], 28);
    mlnCmdSetVertexStreams(cb, 1, st_b);  // snap[1] — the state the draw must see
    mlnCmdBindVertexBuffer(cb, 0, 0x100000ull, 4096, 0);
    mlnCmdBindProgram(cb, prog);
    mlnCmdBindUniform(cb, 1, 0, 0x200000ull, 256);
    mlnCmdBindStorage(cb, 1, 0, 0x300000ull, 512);
    mlnCmdSetRenderTargets(cb, &rt);
    mlnCmdSetViewport(cb, 0, 0, 1920, 1080, 0, 1);
    mlnCmdSetScissor(cb, 0, 0, 1920, 1080);
    mlnCmdSetDepthRange(cb, 0.0f, 1.0f);
    mlnCmdSetBlendState(cb, &bl);
    mlnCmdSetColorState(cb, &cs);
    mlnCmdSetDepthStencilState(cb, &ds);
    mlnCmdSetPolygonState(cb, &ps);
    mlnCmdDraw(cb, 4, 0, 3, 0, 1);
    mlnCmdBufferEnd(cb);
    mlnLowerSubmit(L, cb);
    CHK(m.draws == 6);
    const MlnPipeKey *kd = m.draws == 6 ? mlnLowererPipe(L, m.draw_pipe[5]) : NULL;
    CHK(kd && kd->attrib_count == 1 && kd->attrib_format[0] == 0x22 && kd->stream_count == 1 && kd->stream_stride[0] == 28);

    // b246: sampling the depth image while it is bound as depth attachment with depth test/write off must open a
    // scope WITHOUT the depth attachment (Vulkan feedback loop); a following depth-tested draw reopens with depth.
    mlnLowererResetState(L);
    L->st.tex[1][0].texture = d0; L->st.tex[1][0].valid = 1;  // texture bound as sampled (FS slot 0)
    mlnCmdBufferBegin(cb);
    mlnCmdBindProgram(cb, prog);
    mlnCmdSetRenderTargets(cb, &rt);
    mlnDepthStencilStateDefaults(&ds);
    ds.depth_test = 0; ds.depth_write = 0;
    mlnCmdSetDepthStencilState(cb, &ds);
    mlnCmdDraw(cb, 4, 0, 3, 0, 1);  // draw 7: samples d0, depth off -> scope without depth
    ds.depth_test = 1; ds.depth_write = 0;
    mlnCmdSetDepthStencilState(cb, &ds);
    mlnCmdDraw(cb, 4, 0, 3, 0, 1);  // draw 8: depth test on -> closes scope, reopens with depth
    mlnCmdBufferEnd(cb);
    mlnLowerSubmit(L, cb);
    CHK(m.draws == 8 && m.begin == 4 && m.end == 4);
    CHK(m.begin_depth[2] == NULL && m.begin_depth[3] == d0);
    CHK(L->feedback_depth_drops == 1);
    {
        const MlnPipeKey *kf = mlnLowererPipe(L, m.draw_pipe[6]);
        const MlnPipeKey *kd2 = mlnLowererPipe(L, m.draw_pipe[7]);
        CHK(kf && kf->has_depth == 0 && kf->depth_format == 0 && kf->depth_test == 0);
        CHK(kd2 && kd2->has_depth == 1 && kd2->depth_format == 0x2C && kd2->depth_test == 1);
    }
    // b246: a depth/stencil clear while the open scope dropped the depth attachment must close it and reopen WITH depth.
    mlnLowererResetState(L);
    L->st.tex[1][0].texture = d0; L->st.tex[1][0].valid = 1;
    mlnCmdBufferBegin(cb);
    mlnCmdBindProgram(cb, prog);
    mlnCmdSetRenderTargets(cb, &rt);
    mlnDepthStencilStateDefaults(&ds);
    ds.depth_test = 0; ds.depth_write = 0;
    mlnCmdSetDepthStencilState(cb, &ds);
    mlnCmdDraw(cb, 4, 0, 3, 0, 1);  // draw 9: drops depth
    mlnCmdClearDepthStencil(cb, 1, 1.0f, 0, 0);
    mlnCmdBufferEnd(cb);
    mlnLowerSubmit(L, cb);
    CHK(m.draws == 9 && m.begin == 6 && m.end == 6);
    CHK(m.begin_depth[4] == NULL && m.begin_depth[5] == d0);
    CHK(L->feedback_depth_drops == 1);
    {
        const MlnPipeKey *kf = mlnLowererPipe(L, m.draw_pipe[8]);
        CHK(kf && kf->has_depth == 0 && kf->depth_test == 0);
    }

    // b220 (review2-B): mip extent helper - the size of the view / render area a mip-level target is drawn through
    CHK(mln_level_extent(1024, 0) == 1024 && mln_level_extent(1024, 2) == 256);
    CHK(mln_level_extent(1025, 2) == 256 && mln_level_extent(513, 2) == 128);
    CHK(mln_level_extent(1, 3) == 1 && mln_level_extent(8, 3) == 1 && mln_level_extent(1024, 20) == 1);

    uint32_t f_draws = L->stats.draws, f_scopes = L->stats.scopes, f_pipes = L->stats.pipelines, f_clears = L->stats.clears;
    free(prog); free(c0); free(d0);
    mlnCmdBufferDestroy(sub);
    mlnCmdBufferDestroy(cb);
    mlnLowererDestroy(L);
    free(L);
    LOG("[mln] lower selftest %s (draws=%u scopes=%u pipes=%u clears=%u fail=0x%x)\n", fail ? "FAIL" : "PASS",
        f_draws, f_scopes, f_pipes, f_clears, fail);
#undef CHK
    return fail ? 1 : 0;
}