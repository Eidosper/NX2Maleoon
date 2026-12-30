// MLN pre-encoded command buffer: typed op recording; Finalize bakes DrawItem / PassNode indexes.
#include "mln.h"

#include <stdlib.h>
#include <string.h>
uint64_t g_freeze_ops, g_freeze_bytes, g_freeze_calls;

// b341: recordings hand their ops array to the frozen snapshot and start empty; recycle those arrays per thread
// instead of malloc/free-ing ~2.7 MB of op buffers every frame.
#if defined(_MSC_VER)
#define MLN_TPOOL
#else
#define MLN_TPOOL __thread
#endif
#define MLN_OPS_POOL_N 96
static MLN_TPOOL MlnOp *t_ops_pool[MLN_OPS_POOL_N];
static MLN_TPOOL uint32_t t_ops_pool_cap[MLN_OPS_POOL_N];
static MLN_TPOOL int t_ops_pool_n;
static MlnOp *ops_pool_get(uint32_t need, uint32_t *cap_out) {
    for (int i = t_ops_pool_n - 1; i >= 0; i--) {
        if (t_ops_pool_cap[i] >= need) {
            MlnOp *p = t_ops_pool[i]; uint32_t cap = t_ops_pool_cap[i];
            t_ops_pool[i] = t_ops_pool[--t_ops_pool_n]; t_ops_pool_cap[i] = t_ops_pool_cap[t_ops_pool_n];
            *cap_out = cap;
            return p;
        }
    }
    *cap_out = need;
    return (MlnOp *)malloc((size_t)need * sizeof(MlnOp));
}
static void ops_pool_put(MlnOp *p, uint32_t cap) {
    if (!p) return;
    if (cap && t_ops_pool_n < MLN_OPS_POOL_N) {
        t_ops_pool[t_ops_pool_n] = p; t_ops_pool_cap[t_ops_pool_n] = cap; t_ops_pool_n++;
        return;
    }
    free(p);
}
static const char *const kOpNames[MLN_OP_COUNT] = {
    "NOP", "BIND_PIPELINE", "BIND_SET", "PUSH_CONSTANTS", "BEGIN_PASS", "END_PASS",
    "SET_VIEWPORT", "SET_SCISSOR", "DRAW", "DRAW_INDEXED", "DISPATCH", "CLEAR", "COPY", "BARRIER",
    "CALL", "BIND_PROGRAM", "BIND_UNIFORM", "BIND_STORAGE", "BIND_TEXTURE", "BIND_TEXTURES_DEFERRED",
    "BIND_VERTEX_BUFFER", "SET_VERTEX_ATTRIBS", "SET_VERTEX_STREAMS", "SET_BLEND_STATE", "SET_COLOR_STATE",
    "SET_CHANNEL_MASK_STATE", "SET_DEPTH_STENCIL_STATE", "SET_POLYGON_STATE", "SET_MULTISAMPLE_STATE",
    "SET_RENDER_TARGETS", "SET_DEPTH_RANGE", "SET_BLEND_COLOR", "SET_STENCIL_REF", "SET_STENCIL_MASK",
    "SET_STENCIL_VALUE_MASK", "SET_DEPTH_BOUNDS", "SET_POLYGON_OFFSET", "SET_LINE_WIDTH", "SET_POINT_SIZE",
    "SET_DEPTH_CLAMP", "SET_RASTERIZER_DISCARD", "SET_TEXTURE_POOL", "SET_SAMPLER_POOL", "REPORT_COUNTER",
    "RESET_COUNTER", "SET_TILED_CACHE", "SET_SCRATCH_MEMORY", "UPDATE_UNIFORM",
    "CLEAR_COLOR", "CLEAR_DEPTH_STENCIL", "CLEAR_TEXTURE", "COPY_BUFFER_TO_TEXTURE",
};

const char *mlnOpName(uint32_t code) { return code < MLN_OP_COUNT ? kOpNames[code] : "?"; }

MlnCmdBuffer *mlnCmdBufferCreate(void) {
    MlnCmdBuffer *c = (MlnCmdBuffer *)calloc(1, sizeof(MlnCmdBuffer));
    return c;
}

// b77: UPDATE_UNIFORM ops carry a record-time copy of their payload (MlnOpUpdateUniform.owned)
static void free_owned_ops(MlnCmdBuffer *cb) {
    if (!cb || !cb->ops) return;
    for (uint32_t i = 0; i < cb->op_count; i++)
        if (cb->ops[i].hdr.code == MLN_OP_UPDATE_UNIFORM && cb->ops[i].update_uniform.owned)
            free(cb->ops[i].update_uniform.owned);
}
static void cmd_release(MlnCmdBuffer *c);
static void release_call_ops(MlnCmdBuffer *cb) {
    if (!cb || !cb->ops) return;
    for (uint32_t i = 0; i < cb->op_count; i++)
        if (cb->ops[i].hdr.code == MLN_OP_CALL && cb->ops[i].call.sub) {
            MlnCmdBuffer *sub = cb->ops[i].call.sub;
            cb->ops[i].call.sub = NULL;
            cmd_release(sub);
        }
}

static void free_clones(MlnCmdBuffer *cb) {
    MlnCmdBuffer *c = cb->sub_clones;
    cb->sub_clones = NULL;
    while (c) {
        MlnCmdBuffer *next = c->link;
        c->link = NULL;
        cmd_release(c);
        c = next;
    }
}
static void cmd_release(MlnCmdBuffer *c) {
    if (!c) return;
    if (c->refs > 1) { c->refs--; return; }
    free_owned_ops(c);
    for (uint32_t i = 0; i < c->op_count; i++)
        if (c->ops[i].hdr.code == MLN_OP_CALL && c->ops[i].call.sub) cmd_release(c->ops[i].call.sub);
    free_clones(c);
    ops_pool_put(c->ops, c->op_cap); free(c->draws); free(c->passes); free(c->pass_descs); free(c->rts);
    free(c->attrib_snap); free(c->stream_snap);
    free(c);
}

void mlnCmdBufferDestroy(MlnCmdBuffer *cb) {
    if (!cb) return;
    release_call_ops(cb);
    free_clones(cb);
    free_owned_ops(cb);
    ops_pool_put(cb->ops, cb->op_cap);
    free(cb->draws);
    free(cb->passes);
    free(cb->pass_descs);
    free(cb->rts);
    free(cb->attrib_snap);
    free(cb->stream_snap);
    free(cb);
}

static void side_reset(MlnCmdBuffer *cb) {
    release_call_ops(cb);
    free_owned_ops(cb);
    free_clones(cb);
    memset(&cb->sh, 0, sizeof cb->sh);
    cb->op_count = 0;
    cb->draw_count = 0;
    cb->pass_count = 0;
    cb->pass_desc_count = 0;
    cb->rt_count = 0;
    cb->attrib_snap_count = 0;
    cb->stream_snap_count = 0;
    cb->dropped_ops = 0;
    cb->sealed_op_count = 0;
}

void mlnCmdBufferBegin(MlnCmdBuffer *cb) {
    if (!cb) return;
    side_reset(cb);
    cb->recording = true;
    cb->finalized = false;
    cb->content_gen++;
}

void mlnCmdBufferReset(MlnCmdBuffer *cb) {
    if (!cb) return;
    side_reset(cb);
    cb->recording = false;
    cb->finalized = false;
    cb->content_gen++;
}

uint64_t mlnCmdBufferGen(const MlnCmdBuffer *cb) { return cb ? cb->content_gen : 0; }

static MlnOp *push_op(MlnCmdBuffer *cb, uint32_t code, uint64_t size) {
    if (!cb || !cb->recording) return NULL;
    if (cb->op_count == cb->op_cap) {
        uint32_t cap = cb->op_cap ? cb->op_cap * 2 : 1024;
        MlnOp *n = NULL;
        if (!cb->ops) n = ops_pool_get(cap, &cap);
        else n = (MlnOp *)realloc(cb->ops, (size_t)cap * sizeof(MlnOp));
        if (!n) return NULL;
        cb->ops = n;
        cb->op_cap = cap;
    }
    MlnOp *op = &cb->ops[cb->op_count++];
    memset(op, 0, sizeof *op);
    op->hdr.code = (uint16_t)code;
    op->hdr.size = (uint32_t)size;
    cb->content_gen++;
    return op;
}

// ---- side-table appenders (one snapshot per op, referenced by index) ----

static uint32_t pass_desc_push(MlnCmdBuffer *cb, const MlnPassDesc *d) {
    if (cb->pass_desc_count == cb->pass_desc_cap) {
        uint32_t cap = cb->pass_desc_cap ? cb->pass_desc_cap * 2 : 64;
        MlnPassDesc *n = (MlnPassDesc *)realloc(cb->pass_descs, (size_t)cap * sizeof(MlnPassDesc));
        if (!n) return 0xffffffffu;
        cb->pass_descs = n;
        cb->pass_desc_cap = cap;
    }
    uint32_t i = cb->pass_desc_count++;
    cb->pass_descs[i] = *d;
    return i;
}

static uint32_t rt_push(MlnCmdBuffer *cb, const MlnRenderTargets *rt) {
    if (cb->rt_count == cb->rt_cap) {
        uint32_t cap = cb->rt_cap ? cb->rt_cap * 2 : 64;
        MlnRenderTargets *n = (MlnRenderTargets *)realloc(cb->rts, (size_t)cap * sizeof(MlnRenderTargets));
        if (!n) return 0xffffffffu;
        cb->rts = n;
        cb->rt_cap = cap;
    }
    uint32_t i = cb->rt_count++;
    cb->rts[i] = *rt;
    return i;
}

static uint32_t attrib_snap_push(MlnCmdBuffer *cb, uint32_t count, const MlnVertexAttribState *a) {
    if (count > MLN_MAX_VERTEX_ATTRIBS) count = MLN_MAX_VERTEX_ATTRIBS;
    if (cb->attrib_snap_count + count > cb->attrib_snap_cap) {
        uint32_t cap = cb->attrib_snap_cap ? cb->attrib_snap_cap : 64;
        while (cap < cb->attrib_snap_count + count) cap *= 2;
        MlnVertexAttribState *n = (MlnVertexAttribState *)realloc(cb->attrib_snap, (size_t)cap * sizeof(MlnVertexAttribState));
        if (!n) return 0xffffffffu;
        cb->attrib_snap = n;
        cb->attrib_snap_cap = cap;
    }
    uint32_t i = cb->attrib_snap_count;
    memcpy(&cb->attrib_snap[i], a, (size_t)count * sizeof(MlnVertexAttribState));
    cb->attrib_snap_count += count;
    return i;
}

static uint32_t stream_snap_push(MlnCmdBuffer *cb, uint32_t count, const MlnVertexStreamState *s) {
    if (count > MLN_MAX_VERTEX_STREAMS) count = MLN_MAX_VERTEX_STREAMS;
    if (cb->stream_snap_count + count > cb->stream_snap_cap) {
        uint32_t cap = cb->stream_snap_cap ? cb->stream_snap_cap : 32;
        while (cap < cb->stream_snap_count + count) cap *= 2;
        MlnVertexStreamState *n = (MlnVertexStreamState *)realloc(cb->stream_snap, (size_t)cap * sizeof(MlnVertexStreamState));
        if (!n) return 0xffffffffu;
        cb->stream_snap = n;
        cb->stream_snap_cap = cap;
    }
    uint32_t i = cb->stream_snap_count;
    memcpy(&cb->stream_snap[i], s, (size_t)count * sizeof(MlnVertexStreamState));
    cb->stream_snap_count += count;
    return i;
}

// ---- bake ----

static MlnPassNode *pass_push(MlnCmdBuffer *cb) {
    if (cb->pass_count == cb->pass_cap) {
        uint32_t cap = cb->pass_cap ? cb->pass_cap * 2 : 256;
        MlnPassNode *n = (MlnPassNode *)realloc(cb->passes, (size_t)cap * sizeof(MlnPassNode));
        if (!n) return NULL;
        cb->passes = n;
        cb->pass_cap = cap;
    }
    MlnPassNode *pn = &cb->passes[cb->pass_count++];
    memset(pn, 0, sizeof *pn);
    return pn;
}

static MlnDrawItem *draw_push(MlnCmdBuffer *cb) {
    if (cb->draw_count == cb->draw_cap) {
        uint32_t cap = cb->draw_cap ? cb->draw_cap * 2 : 2048;
        MlnDrawItem *n = (MlnDrawItem *)realloc(cb->draws, (size_t)cap * sizeof(MlnDrawItem));
        if (!n) return NULL;
        cb->draws = n;
        cb->draw_cap = cap;
    }
    MlnDrawItem *d = &cb->draws[cb->draw_count++];
    memset(d, 0, sizeof *d);
    return d;
}

static void bake(MlnCmdBuffer *cb) {
    cb->draw_count = 0;
    cb->pass_count = 0;
    cb->dropped_ops = 0;
    MlnPipeline *pipeline = NULL;
    MlnBindingSet *sets[MLN_MAX_BIND_SETS] = {0};
    const uint8_t *push = NULL;
    uint32_t push_size = 0;
    uint32_t open_pass = 0xffffffffu;

    for (uint32_t i = 0; i < cb->op_count; i++) {
        const MlnOp *op = &cb->ops[i];
        switch (op->hdr.code) {
            case MLN_OP_BIND_PIPELINE:
                pipeline = op->bind_pipeline.pipeline;
                break;
            case MLN_OP_BIND_SET:
                if (op->bind_set.index < MLN_MAX_BIND_SETS) sets[op->bind_set.index] = op->bind_set.set;
                else cb->dropped_ops++;
                break;
            case MLN_OP_PUSH_CONSTANTS:
                push = op->push_constants.data;
                push_size = op->push_constants.size;
                break;
            case MLN_OP_BEGIN_PASS: {
                if (open_pass != 0xffffffffu) {  // previous pass never closed: close it here (flagged)
                    MlnPassNode *prev = &cb->passes[open_pass];
                    prev->end_op = i;
                    prev->draw_count = cb->draw_count - prev->first_draw;
                    prev->flags |= MLN_PASS_FLAG_IMPLICIT_END;
                }
                MlnPassNode *pn = pass_push(cb);
                if (!pn) { open_pass = 0xffffffffu; break; }
                if (op->begin_pass.desc_index < cb->pass_desc_count) pn->desc = cb->pass_descs[op->begin_pass.desc_index];
                pn->first_op = i;
                pn->end_op = cb->op_count;
                pn->first_draw = cb->draw_count;
                pn->draw_count = 0;
                pn->flags = 0;
                open_pass = cb->pass_count - 1;
                break;
            }
            case MLN_OP_END_PASS:
                if (open_pass == 0xffffffffu) {
                    cb->dropped_ops++;
                    break;
                }
                {
                    MlnPassNode *pn = &cb->passes[open_pass];
                    pn->end_op = i + 1;
                    pn->draw_count = cb->draw_count - pn->first_draw;
                    open_pass = 0xffffffffu;
                }
                break;
            case MLN_OP_DRAW:
            case MLN_OP_DRAW_INDEXED: {
                MlnDrawItem *d = draw_push(cb);
                if (!d) break;
                d->pipeline = pipeline;
                memcpy(d->sets, sets, sizeof sets);
                d->push = push_size ? push : NULL;
                d->push_size = push_size;
                d->op_index = i;
                d->pass_index = open_pass;
                if (op->hdr.code == MLN_OP_DRAW) {
                    d->flags = 0;
                    d->mode = op->draw.mode;
                    d->first_vertex = op->draw.first_vertex;
                    d->vertex_count = op->draw.vertex_count;
                    d->first_instance = op->draw.first_instance;
                    d->instance_count = op->draw.instance_count;
                } else {
                    d->flags = MLN_DRAW_FLAG_INDEXED;
                    d->mode = op->draw_indexed.mode;
                    d->index_type = op->draw_indexed.index_type;
                    d->index_addr = op->draw_indexed.index_addr;
                    d->index_count = op->draw_indexed.index_count;
                    d->instance_count = op->draw_indexed.instance_count;
                    d->first_index = 0;
                    d->vertex_offset = op->draw_indexed.vertex_offset;
                    d->first_instance = op->draw_indexed.base_instance;
                    d->base_instance = op->draw_indexed.base_instance;
                }
                break;
            }
            default:
                break;
        }
    }
    if (open_pass != 0xffffffffu) {
        MlnPassNode *pn = &cb->passes[open_pass];
        pn->end_op = cb->op_count;
        pn->draw_count = cb->draw_count - pn->first_draw;
        pn->flags |= MLN_PASS_FLAG_IMPLICIT_END;
    }
}

void mlnCmdBufferEnd(MlnCmdBuffer *cb) {
    if (!cb || !cb->recording) return;
    cb->recording = false;
    cb->finalized = true;
    bake(cb);
}

// ---- emit: v0 ops ----

void mlnCmdBindPipeline(MlnCmdBuffer *cb, MlnPipeline *pipeline) {
    MlnOp *op = push_op(cb, MLN_OP_BIND_PIPELINE, sizeof(MlnOpBindPipeline));
    if (op) op->bind_pipeline.pipeline = pipeline;
}

void mlnCmdBindSet(MlnCmdBuffer *cb, uint32_t index, MlnBindingSet *set) {
    MlnOp *op = push_op(cb, MLN_OP_BIND_SET, sizeof(MlnOpBindSet));
    if (op) { op->bind_set.index = index; op->bind_set.set = set; }
}

void mlnCmdPushConstants(MlnCmdBuffer *cb, uint32_t offset, const void *data, uint32_t size) {
    if (size > MLN_PUSH_CONST_MAX) size = MLN_PUSH_CONST_MAX;
    MlnOp *op = push_op(cb, MLN_OP_PUSH_CONSTANTS, sizeof(MlnOpPushConstants));
    if (!op) return;
    op->push_constants.offset = offset;
    op->push_constants.size = size;
    if (data && size) memcpy(op->push_constants.data, data, size);
}

void mlnCmdBeginPass(MlnCmdBuffer *cb, const MlnPassDesc *desc) {
    MlnPassDesc d;
    memset(&d, 0, sizeof d);
    if (desc) d = *desc;
    if (d.color_count > MLN_MAX_COLOR_ATTACH) d.color_count = MLN_MAX_COLOR_ATTACH;
    uint32_t di = pass_desc_push(cb, &d);
    MlnOp *op = push_op(cb, MLN_OP_BEGIN_PASS, sizeof(MlnOpBeginPass));
    if (op) op->begin_pass.desc_index = di;
}

void mlnCmdEndPass(MlnCmdBuffer *cb) { push_op(cb, MLN_OP_END_PASS, sizeof(MlnOpHdr)); }

void mlnCmdSetViewport(MlnCmdBuffer *cb, float x, float y, float w, float h, float min_depth, float max_depth) {
    MlnOp *op = push_op(cb, MLN_OP_SET_VIEWPORT, sizeof(MlnOpViewport));
    if (!op) return;
    op->viewport.vx = x; op->viewport.vy = y; op->viewport.vw = w; op->viewport.vh = h;
    op->viewport.min_depth = min_depth; op->viewport.max_depth = max_depth;
}

void mlnCmdSetScissor(MlnCmdBuffer *cb, int32_t x, int32_t y, int32_t w, int32_t h) {
    MlnOp *op = push_op(cb, MLN_OP_SET_SCISSOR, sizeof(MlnOpScissor));
    if (!op) return;
    op->scissor.sx = x; op->scissor.sy = y; op->scissor.sw = w; op->scissor.sh = h;
}

void mlnCmdDraw(MlnCmdBuffer *cb, uint32_t mode, uint32_t first_vertex, uint32_t vertex_count, uint32_t first_instance, uint32_t instance_count) {
    MlnOp *op = push_op(cb, MLN_OP_DRAW, sizeof(MlnOpDraw));
    if (!op) return;
    op->draw.mode = mode;
    op->draw.first_vertex = first_vertex;
    op->draw.vertex_count = vertex_count;
    op->draw.first_instance = first_instance;
    op->draw.instance_count = instance_count;
}

void mlnCmdDrawIndexed(MlnCmdBuffer *cb, uint32_t mode, uint32_t index_type, uint64_t index_addr, uint32_t index_count, uint32_t instance_count, int32_t vertex_offset, uint32_t base_instance) {
    MlnOp *op = push_op(cb, MLN_OP_DRAW_INDEXED, sizeof(MlnOpDrawIndexed));
    if (!op) return;
    op->draw_indexed.mode = mode;
    op->draw_indexed.index_type = index_type;
    op->draw_indexed.index_addr = index_addr;
    op->draw_indexed.index_count = index_count;
    op->draw_indexed.instance_count = instance_count;
    op->draw_indexed.vertex_offset = vertex_offset;
    op->draw_indexed.base_instance = base_instance;
}

void mlnCmdDispatch(MlnCmdBuffer *cb, uint32_t gx, uint32_t gy, uint32_t gz) {
    MlnOp *op = push_op(cb, MLN_OP_DISPATCH, sizeof(MlnOpDispatch));
    if (!op) return;
    op->dispatch.gx = gx; op->dispatch.gy = gy; op->dispatch.gz = gz;
}

void mlnCmdClear(MlnCmdBuffer *cb, uint32_t aspect, const float color[4], float depth, uint32_t stencil) {
    MlnOp *op = push_op(cb, MLN_OP_CLEAR, sizeof(MlnOpClear));
    if (!op) return;
    op->clear.aspect = aspect;
    if (color) memcpy(op->clear.color, color, sizeof op->clear.color);
    op->clear.depth = depth;
    op->clear.stencil = stencil;
}

void mlnCmdCopy(MlnCmdBuffer *cb, uint32_t kind, void *src, void *dst, uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint64_t d) {
    MlnOp *op = push_op(cb, MLN_OP_COPY, sizeof(MlnOpCopy));
    if (!op) return;
    op->copy.kind = kind; op->copy.src = src; op->copy.dst = dst;
    op->copy.ox = x; op->copy.oy = y; op->copy.ow = w; op->copy.oh = h; op->copy.od = d;
}

void mlnCmdBarrier(MlnCmdBuffer *cb, uint32_t src_stage, uint32_t dst_stage, uint32_t src_access, uint32_t dst_access) {
    MlnOp *op = push_op(cb, MLN_OP_BARRIER, sizeof(MlnOpBarrier));
    if (!op) return;
    op->barrier.src_stage = src_stage; op->barrier.dst_stage = dst_stage;
    op->barrier.src_access = src_access; op->barrier.dst_access = dst_access;
}

// ---- emit: M2-b ops ----

void mlnCmdCall(MlnCmdBuffer *cb, MlnCmdBuffer *sub) {
    MlnOp *op = push_op(cb, MLN_OP_CALL, sizeof(MlnOpCallS));
    if (op) op->call.sub = sub;
    // called buffer can change arbitrary state; force following binds to be recorded
    if (cb) memset(&cb->sh, 0, sizeof cb->sh);
}

void mlnCmdBindProgram(MlnCmdBuffer *cb, MlnProgram *program) {
    if (cb && cb->recording && cb->sh.program_v && cb->sh.program == (const void *)program) return;
    MlnOp *op = push_op(cb, MLN_OP_BIND_PROGRAM, sizeof(MlnOpBindProgram));
    if (op) {
        op->bind_program.program = program;
        cb->sh.program = (const void *)program; cb->sh.program_v = 1;
    }
}

void mlnCmdBindUniform(MlnCmdBuffer *cb, uint32_t stage, uint32_t slot, uint64_t addr, uint32_t size) {
    if (cb && cb->recording && slot < 32) {
        uint32_t s = stage & 1;
        if (cb->sh.uni[s][slot].v && cb->sh.uni[s][slot].addr == addr && cb->sh.uni[s][slot].size == size) return;
        cb->sh.uni[s][slot].addr = addr; cb->sh.uni[s][slot].size = size; cb->sh.uni[s][slot].v = 1;
    }
    MlnOp *op = push_op(cb, MLN_OP_BIND_UNIFORM, sizeof(MlnOpBindUniform));
    if (!op) return;
    op->bind_uniform.stage = stage; op->bind_uniform.slot = slot; op->bind_uniform.addr = addr; op->bind_uniform.size = size;
}

void mlnCmdBindStorage(MlnCmdBuffer *cb, uint32_t stage, uint32_t slot, uint64_t addr, uint32_t size) {
    if (cb && cb->recording && slot < 32) {
        uint32_t s = stage & 1;
        if (cb->sh.ssbo[s][slot].v && cb->sh.ssbo[s][slot].addr == addr && cb->sh.ssbo[s][slot].size == size) return;
        cb->sh.ssbo[s][slot].addr = addr; cb->sh.ssbo[s][slot].size = size; cb->sh.ssbo[s][slot].v = 1;
    }
    MlnOp *op = push_op(cb, MLN_OP_BIND_STORAGE, sizeof(MlnOpBindStorageS));
    if (!op) return;
    op->bind_storage.stage = stage; op->bind_storage.slot = slot; op->bind_storage.addr = addr; op->bind_storage.size = size;
}

void mlnCmdBindTexture(MlnCmdBuffer *cb, uint32_t stage, uint32_t slot, MlnTexture *texture, const MlnTextureView *view, bool has_view, uint32_t handle, const MlnSampler *sampler) {
    if (cb && cb->recording && slot < 32) {
        uint32_t s = stage & 1;
        MlnCmdShadowTex *sh = &cb->sh.tex[s][slot];
        if (sh->valid && sh->texture == (const void *)texture && sh->sampler == (const void *)sampler &&
            sh->handle == handle && sh->has_view == (has_view ? 1 : 0) &&
            (!has_view || (view && memcmp(&sh->view, view, sizeof *view) == 0))) return;
        sh->texture = (const void *)texture; sh->sampler = (const void *)sampler; sh->handle = handle;
        sh->has_view = has_view ? 1 : 0; sh->valid = 1;
        if (view && has_view) sh->view = *view;
    }
    MlnOp *op = push_op(cb, MLN_OP_BIND_TEXTURE, sizeof(MlnOpBindTexture));
    if (!op) return;
    op->bind_texture.stage = stage;
    op->bind_texture.slot = slot;
    op->bind_texture.handle = handle;
    op->bind_texture.texture = texture;
    op->bind_texture.has_view = has_view ? 1 : 0;
    op->bind_texture.sampler = (MlnSampler *)sampler;
    if (view && has_view) op->bind_texture.view = *view;
}

void mlnCmdBindTexturesDeferred(MlnCmdBuffer *cb, uint32_t stage, uint32_t first, uint32_t count, uint64_t guest_handle_array) {
    if (cb) for (uint32_t s = 0; s < 2; s++) for (uint32_t q = 0; q < 32; q++) cb->sh.tex[s][q].valid = 0;
    MlnOp *op = push_op(cb, MLN_OP_BIND_TEXTURES_DEFERRED, sizeof(MlnOpBindTexDeferred));
    if (!op) return;
    op->bind_tex_deferred.stage = stage; op->bind_tex_deferred.first = first;
    op->bind_tex_deferred.count = count; op->bind_tex_deferred.guest_handles = guest_handle_array;
}

void mlnCmdBindVertexBuffer(MlnCmdBuffer *cb, uint32_t stream, uint64_t addr, uint32_t size, uint32_t stride) {
    if (cb && cb->recording && stream < 16) {
        if (cb->sh.vb[stream].v && cb->sh.vb[stream].addr == addr && cb->sh.vb[stream].size == size &&
            cb->sh.vb[stream].stride == stride) return;
        cb->sh.vb[stream].addr = addr; cb->sh.vb[stream].size = size; cb->sh.vb[stream].stride = stride; cb->sh.vb[stream].v = 1;
    }
    MlnOp *op = push_op(cb, MLN_OP_BIND_VERTEX_BUFFER, sizeof(MlnOpBindVertexBuffer));
    if (!op) return;
    op->bind_vertex_buffer.stream = stream;
    op->bind_vertex_buffer.addr = addr;
    op->bind_vertex_buffer.size = size;
    op->bind_vertex_buffer.stride = stride;
}

void mlnCmdSetVertexAttribs(MlnCmdBuffer *cb, uint32_t count, const MlnVertexAttribState *a) {
    if (count > MLN_MAX_VERTEX_ATTRIBS) count = MLN_MAX_VERTEX_ATTRIBS;
    uint32_t fi = attrib_snap_push(cb, count, a);
    MlnOp *op = push_op(cb, MLN_OP_SET_VERTEX_ATTRIBS, sizeof(MlnOpSetVertexAttribs));
    if (op) { op->set_vertex_attribs.first_index = fi; op->set_vertex_attribs.count = count; }
}

void mlnCmdSetVertexStreams(MlnCmdBuffer *cb, uint32_t count, const MlnVertexStreamState *s) {
    if (count > MLN_MAX_VERTEX_STREAMS) count = MLN_MAX_VERTEX_STREAMS;
    uint32_t fi = stream_snap_push(cb, count, s);
    MlnOp *op = push_op(cb, MLN_OP_SET_VERTEX_STREAMS, sizeof(MlnOpSetVertexStreams));
    if (op) { op->set_vertex_streams.first_index = fi; op->set_vertex_streams.count = count; }
}

void mlnCmdSetBlendState(MlnCmdBuffer *cb, const MlnBlendState *s) {
    MlnOp *op = push_op(cb, MLN_OP_SET_BLEND_STATE, sizeof(MlnOpSetBlendState));
    if (op && s) op->set_blend_state.state = *s;
}
void mlnCmdSetColorState(MlnCmdBuffer *cb, const MlnColorState *s) {
    MlnOp *op = push_op(cb, MLN_OP_SET_COLOR_STATE, sizeof(MlnOpSetColorState));
    if (op && s) op->set_color_state.state = *s;
}
void mlnCmdSetChannelMaskState(MlnCmdBuffer *cb, const MlnChannelMaskState *s) {
    MlnOp *op = push_op(cb, MLN_OP_SET_CHANNEL_MASK_STATE, sizeof(MlnOpSetChannelMask));
    if (op && s) op->set_channel_mask.state = *s;
}
void mlnCmdSetDepthStencilState(MlnCmdBuffer *cb, const MlnDepthStencilState *s) {
    MlnOp *op = push_op(cb, MLN_OP_SET_DEPTH_STENCIL_STATE, sizeof(MlnOpSetDepthStencil));
    if (op && s) op->set_depth_stencil.state = *s;
}
void mlnCmdSetPolygonState(MlnCmdBuffer *cb, const MlnPolygonState *s) {
    MlnOp *op = push_op(cb, MLN_OP_SET_POLYGON_STATE, sizeof(MlnOpSetPolygon));
    if (op && s) op->set_polygon.state = *s;
}
void mlnCmdSetMultisampleState(MlnCmdBuffer *cb, const MlnMultisampleState *s) {
    MlnOp *op = push_op(cb, MLN_OP_SET_MULTISAMPLE_STATE, sizeof(MlnOpSetMultisample));
    if (op && s) op->set_multisample.state = *s;
}

void mlnCmdSetRenderTargets(MlnCmdBuffer *cb, const MlnRenderTargets *rt) {
    MlnRenderTargets r;
    memset(&r, 0, sizeof r);
    if (rt) r = *rt;
    if (r.color_count > MLN_MAX_COLOR_ATTACH) r.color_count = MLN_MAX_COLOR_ATTACH;
    uint32_t ri = rt_push(cb, &r);
    MlnOp *op = push_op(cb, MLN_OP_SET_RENDER_TARGETS, sizeof(MlnOpSetRenderTargets));
    if (op) op->set_render_targets.rt_index = ri;
}

void mlnCmdSetDepthRange(MlnCmdBuffer *cb, float near_z, float far_z) {
    MlnOp *op = push_op(cb, MLN_OP_SET_DEPTH_RANGE, sizeof(MlnOpDepthRange));
    if (op) { op->depth_range.near_z = near_z; op->depth_range.far_z = far_z; }
}

void mlnCmdSetBlendColor(MlnCmdBuffer *cb, const float color[4]) {
    MlnOp *op = push_op(cb, MLN_OP_SET_BLEND_COLOR, sizeof(MlnOpBlendColor));
    if (op && color) memcpy(op->blend_color.color, color, 16);
}

void mlnCmdSetStencilRef(MlnCmdBuffer *cb, uint32_t ref) {
    MlnOp *op = push_op(cb, MLN_OP_SET_STENCIL_REF, sizeof(MlnOpU32));
    if (op) op->u32.v = ref;
}

void mlnCmdSetStencilMask(MlnCmdBuffer *cb, uint32_t mask) {
    MlnOp *op = push_op(cb, MLN_OP_SET_STENCIL_MASK, sizeof(MlnOpU32));
    if (op) op->u32.v = mask;
}

void mlnCmdSetStencilValueMask(MlnCmdBuffer *cb, uint32_t mask) {
    MlnOp *op = push_op(cb, MLN_OP_SET_STENCIL_VALUE_MASK, sizeof(MlnOpU32));
    if (op) op->u32.v = mask;
}

void mlnCmdSetDepthBounds(MlnCmdBuffer *cb, float min_depth, float max_depth) {
    MlnOp *op = push_op(cb, MLN_OP_SET_DEPTH_BOUNDS, sizeof(MlnOpDepthBounds));
    if (op) { op->depth_bounds.min_d = min_depth; op->depth_bounds.max_d = max_depth; }
}

void mlnCmdSetPolygonOffset(MlnCmdBuffer *cb, float units, float scale, float clamp) {
    MlnOp *op = push_op(cb, MLN_OP_SET_POLYGON_OFFSET, sizeof(MlnOpPolygonOffset));
    if (op) { op->polygon_offset.units = units; op->polygon_offset.scale = scale; op->polygon_offset.clamp = clamp; }
}

void mlnCmdSetLineWidth(MlnCmdBuffer *cb, float width) {
    MlnOp *op = push_op(cb, MLN_OP_SET_LINE_WIDTH, sizeof(MlnOpF32));
    if (op) op->f32.v = width;
}

void mlnCmdSetPointSize(MlnCmdBuffer *cb, float size) {
    MlnOp *op = push_op(cb, MLN_OP_SET_POINT_SIZE, sizeof(MlnOpF32));
    if (op) op->f32.v = size;
}

void mlnCmdSetDepthClamp(MlnCmdBuffer *cb, bool enable) {
    MlnOp *op = push_op(cb, MLN_OP_SET_DEPTH_CLAMP, sizeof(MlnOpU32));
    if (op) op->u32.v = enable ? 1u : 0u;
}

void mlnCmdSetRasterizerDiscard(MlnCmdBuffer *cb, bool enable) {
    MlnOp *op = push_op(cb, MLN_OP_SET_RASTERIZER_DISCARD, sizeof(MlnOpU32));
    if (op) op->u32.v = enable ? 1u : 0u;
}

void mlnCmdSetTexturePool(MlnCmdBuffer *cb, void *pool) {
    MlnOp *op = push_op(cb, MLN_OP_SET_TEXTURE_POOL, sizeof(MlnOpPtr));
    if (op) op->ptr.ptr = pool;
}

void mlnCmdSetSamplerPool(MlnCmdBuffer *cb, void *pool) {
    MlnOp *op = push_op(cb, MLN_OP_SET_SAMPLER_POOL, sizeof(MlnOpPtr));
    if (op) op->ptr.ptr = pool;
}

void mlnCmdReportCounter(MlnCmdBuffer *cb, uint32_t slot, uint32_t mode) {
    MlnOp *op = push_op(cb, MLN_OP_REPORT_COUNTER, sizeof(MlnOpCounter));
    if (op) { op->counter.slot = slot; op->counter.mode = mode; op->counter.addr = 0; }
}

void mlnCmdReportCounterAt(MlnCmdBuffer *cb, uint32_t type, uint64_t out_addr) {
    MlnOp *op = push_op(cb, MLN_OP_REPORT_COUNTER, sizeof(MlnOpCounter));
    if (op) { op->counter.slot = type; op->counter.mode = 0; op->counter.addr = out_addr; }
}

void mlnCmdResetCounter(MlnCmdBuffer *cb, uint32_t slot) {
    MlnOp *op = push_op(cb, MLN_OP_RESET_COUNTER, sizeof(MlnOpCounter));
    if (op) op->counter.slot = slot;
}

void mlnCmdSetTiledCache(MlnCmdBuffer *cb, uint32_t action, uint32_t tile_w, uint32_t tile_h) {
    MlnOp *op = push_op(cb, MLN_OP_SET_TILED_CACHE, sizeof(MlnOpTiledCache));
    if (!op) return;
    op->tiled_cache.action = action; op->tiled_cache.tile_w = tile_w; op->tiled_cache.tile_h = tile_h;
}

void mlnCmdSetScratchMemory(MlnCmdBuffer *cb, uint64_t addr, uint32_t size) {
    MlnOp *op = push_op(cb, MLN_OP_SET_SCRATCH_MEMORY, sizeof(MlnOpScratch));
    if (!op) return;
    op->scratch.addr = addr; op->scratch.size = size;
}

void mlnCmdUpdateUniform(MlnCmdBuffer *cb, uint64_t dst_addr, const void *src, uint32_t size) {
    if (dst_addr && src && size) memcpy((void *)(uintptr_t)dst_addr, src, size);
    MlnOp *op = push_op(cb, MLN_OP_UPDATE_UNIFORM, sizeof(MlnOpUpdateUniform));
    if (!op) return;
    op->update_uniform.dst_addr = dst_addr; op->update_uniform.src = src; op->update_uniform.size = size;
    op->update_uniform.owned = NULL;
    // b77: snapshot the payload at record time (legacy cmdbuf.c record_copy(CMD_UPDATE_UNIFORM_BUFFER) does the same):
    // lowering happens after the whole frame has been recorded, and by then the src staging bytes hold a later value
    if (src && size) {
        void *own = malloc(size);
        if (own) { memcpy(own, src, size); op->update_uniform.owned = own; }
    }
}

void mlnCmdClearColor(MlnCmdBuffer *cb, uint32_t index, const float color[4], uint32_t mask) {
    MlnOp *op = push_op(cb, MLN_OP_CLEAR_COLOR, sizeof(MlnOpClearColor));
    if (!op) return;
    op->clear_color.index = index;
    op->clear_color.mask = mask;
    if (color) memcpy(op->clear_color.color, color, sizeof op->clear_color.color);
}

void mlnCmdClearDepthStencil(MlnCmdBuffer *cb, uint32_t depth_enable, float depth, uint32_t stencil_value, uint32_t stencil_mask) {
    MlnOp *op = push_op(cb, MLN_OP_CLEAR_DEPTH_STENCIL, sizeof(MlnOpClearDepthStencil));
    if (!op) return;
    op->clear_depth_stencil.depth_enable = depth_enable;
    op->clear_depth_stencil.depth = depth;
    op->clear_depth_stencil.stencil_value = stencil_value;
    op->clear_depth_stencil.stencil_mask = stencil_mask;
}

void mlnCmdClearTexture(MlnCmdBuffer *cb, MlnTexture *texture, const MlnTextureView *view, bool has_view, const int32_t region[6], const float color[4], uint32_t mask) {
    MlnOp *op = push_op(cb, MLN_OP_CLEAR_TEXTURE, sizeof(MlnOpClearTexture));
    if (!op) return;
    op->clear_texture.texture = texture;
    if (view) op->clear_texture.view = *view;
    op->clear_texture.has_view = has_view ? 1 : 0;
    if (region) memcpy(op->clear_texture.region, region, sizeof op->clear_texture.region);
    if (color) memcpy(op->clear_texture.color, color, sizeof op->clear_texture.color);
    op->clear_texture.mask = mask;
}

void mlnCmdCopyBufferToTexture(MlnCmdBuffer *cb, uint64_t src, MlnTexture *texture, const MlnTextureView *view, bool has_view, const int32_t region[6]) {
    MlnOp *op = push_op(cb, MLN_OP_COPY_BUFFER_TO_TEXTURE, sizeof(MlnOpCopyBufferToTexture));
    if (!op) return;
    op->copy_buffer_to_texture.src = src;
    op->copy_buffer_to_texture.texture = texture;
    if (view) op->copy_buffer_to_texture.view = *view;
    op->copy_buffer_to_texture.has_view = has_view ? 1 : 0;
    if (region) memcpy(op->copy_buffer_to_texture.region, region, sizeof op->copy_buffer_to_texture.region);
    op->copy_buffer_to_texture.row_stride = cb->copy_row_stride;
    op->copy_buffer_to_texture.image_stride = cb->copy_image_stride;
}

void mlnCmdSetCopyRowStride(MlnCmdBuffer *cb, uint64_t stride) { cb->copy_row_stride = stride; }
void mlnCmdSetCopyImageStride(MlnCmdBuffer *cb, uint64_t stride) { cb->copy_image_stride = stride; }

static MlnCmdBuffer *snap_clone(MlnCmdBuffer *owner, const MlnCmdBuffer *src, int depth) {
    (void)owner;
    if (!src || depth > 8) return NULL;
    g_freeze_ops += src->op_count; g_freeze_bytes += (uint64_t)src->op_count * sizeof(MlnOp); g_freeze_calls++;
    // reject a bogus handle before touching its arrays (the device crashed here with a non-command-buffer handle)
    if (src->op_count > src->op_cap || src->op_cap > (1u << 20) || src->draw_count > src->draw_cap ||
        src->pass_count > src->pass_cap || src->rt_count > src->rt_cap || src->op_count > (1u << 20)) return NULL;
    MlnCmdBuffer *c = (MlnCmdBuffer *)calloc(1, sizeof(MlnCmdBuffer));
    if (!c) return NULL;
    c->refs = 1;
    if (src->op_count) {
        c->ops = (MlnOp *)malloc((size_t)src->op_count * sizeof(MlnOp));
        if (!c->ops) { free(c); return NULL; }
        memcpy(c->ops, src->ops, (size_t)src->op_count * sizeof(MlnOp));
        c->op_count = c->op_cap = src->op_count;
        // b336: CALL children are immutable snapshots: share them by refcount instead of deep-copying the whole subtree
        // on every freeze (measured 11.8 MB / 217 clone calls per frame before this).
        for (uint32_t i = 0; i < c->op_count; i++)
            if (c->ops[i].hdr.code == MLN_OP_CALL && c->ops[i].call.sub) {
                MlnCmdBuffer *sub = c->ops[i].call.sub;
                if (sub->refs) sub->refs++;
                else c->ops[i].call.sub = snap_clone(NULL, sub, depth + 1);
            }
        // b77: the snapshot owns its own copy of every UPDATE_UNIFORM payload (free_owned_ops frees it with the clone)
        for (uint32_t i = 0; i < c->op_count; i++)
            if (c->ops[i].hdr.code == MLN_OP_UPDATE_UNIFORM) {
                const MlnOpUpdateUniform *u = &c->ops[i].update_uniform;
                const void *own = u->owned;
                uint32_t sz = u->size;
                c->ops[i].update_uniform.owned = NULL;
                if (own && sz) {
                    void *dup = malloc(sz);
                    if (dup) { memcpy(dup, own, sz); c->ops[i].update_uniform.owned = dup; }
                }
            }
    }
    if (src->pass_desc_count) {
        c->pass_descs = (MlnPassDesc *)malloc((size_t)src->pass_desc_count * sizeof(MlnPassDesc));
        if (c->pass_descs) { memcpy(c->pass_descs, src->pass_descs, (size_t)src->pass_desc_count * sizeof(MlnPassDesc)); c->pass_desc_count = c->pass_desc_cap = src->pass_desc_count; }
    }
    if (src->rt_count) {
        c->rts = (MlnRenderTargets *)malloc((size_t)src->rt_count * sizeof(MlnRenderTargets));
        if (c->rts) { memcpy(c->rts, src->rts, (size_t)src->rt_count * sizeof(MlnRenderTargets)); c->rt_count = c->rt_cap = src->rt_count; }
    }
    if (src->attrib_snap_count) {
        c->attrib_snap = (MlnVertexAttribState *)malloc((size_t)src->attrib_snap_count * sizeof(MlnVertexAttribState));
        if (c->attrib_snap) { memcpy(c->attrib_snap, src->attrib_snap, (size_t)src->attrib_snap_count * sizeof(MlnVertexAttribState)); c->attrib_snap_count = c->attrib_snap_cap = src->attrib_snap_count; }
    }
    if (src->stream_snap_count) {
        c->stream_snap = (MlnVertexStreamState *)malloc((size_t)src->stream_snap_count * sizeof(MlnVertexStreamState));
        if (c->stream_snap) { memcpy(c->stream_snap, src->stream_snap, (size_t)src->stream_snap_count * sizeof(MlnVertexStreamState)); c->stream_snap_count = c->stream_snap_cap = src->stream_snap_count; }
    }
    if (src->draw_count) {
        c->draws = (MlnDrawItem *)malloc((size_t)src->draw_count * sizeof(MlnDrawItem));
        if (c->draws) { memcpy(c->draws, src->draws, (size_t)src->draw_count * sizeof(MlnDrawItem)); c->draw_count = c->draw_cap = src->draw_count; }
    }
    if (src->pass_count) {
        c->passes = (MlnPassNode *)malloc((size_t)src->pass_count * sizeof(MlnPassNode));
        if (c->passes) { memcpy(c->passes, src->passes, (size_t)src->pass_count * sizeof(MlnPassNode)); c->pass_count = c->pass_cap = src->pass_count; }
    }
    c->finalized = true;
    c->recording = false;
    c->content_gen = src->content_gen;
    return c;
}

MlnCmdBuffer *mlnCmdBufferTakeSnapshot(MlnCmdBuffer *owner, const MlnCmdBuffer *src) {
    (void)owner;
    if (!src) return NULL;
    if (src->refs) { ((MlnCmdBuffer *)src)->refs++; return (MlnCmdBuffer *)src; }  // already immutable: retain, no copy
    return snap_clone(NULL, src, 0);
}

// b338: EndRecording seals the recording.  The live buffer hands its arrays over to an immutable snapshot
// (zero-copy) and starts empty on the next BeginRecording; the game only queries the used count afterwards.
MlnCmdBuffer *mlnCmdBufferFreeze(MlnCmdBuffer *src) {
    MlnCmdBuffer *holder = mlnCmdBufferCreate();
    if (!holder) return NULL;
    if (src && src->op_count) {
        if (src->op_count > src->op_cap || src->op_cap > (1u << 20) || src->draw_count > src->draw_cap ||
            src->pass_count > src->pass_cap || src->rt_count > src->rt_cap || src->op_count > (1u << 20)) {
            mlnCmdBufferDestroy(holder); return NULL;
        }
        MlnCmdBuffer *root = (MlnCmdBuffer *)calloc(1, sizeof(MlnCmdBuffer));
        if (!root) { mlnCmdBufferDestroy(holder); return NULL; }
        root->refs = 1;
        g_freeze_ops += src->op_count; g_freeze_bytes += (uint64_t)src->op_count * sizeof(MlnOp); g_freeze_calls++;
        // move ownership of every recording array into the immutable snapshot
        root->ops = src->ops; root->op_count = root->op_cap = src->op_count;
        root->draws = src->draws; root->draw_count = root->draw_cap = src->draw_count;
        root->passes = src->passes; root->pass_count = root->pass_cap = src->pass_count;
        root->pass_descs = src->pass_descs; root->pass_desc_count = root->pass_desc_cap = src->pass_desc_count;
        root->rts = src->rts; root->rt_count = root->rt_cap = src->rt_count;
        root->attrib_snap = src->attrib_snap; root->attrib_snap_count = root->attrib_snap_cap = src->attrib_snap_count;
        root->stream_snap = src->stream_snap; root->stream_snap_count = src->stream_snap_cap = src->stream_snap_count;
        src->sealed_op_count = src->op_count;
        src->ops = NULL; src->op_count = src->op_cap = 0;
        src->draws = NULL; src->draw_count = src->draw_cap = 0;
        src->passes = NULL; src->pass_count = src->pass_cap = 0;
        src->pass_descs = NULL; src->pass_desc_count = src->pass_desc_cap = 0;
        src->rts = NULL; src->rt_count = src->rt_cap = 0;
        src->attrib_snap = NULL; src->attrib_snap_count = src->attrib_snap_cap = 0;
        src->stream_snap = NULL; src->stream_snap_count = src->stream_snap_cap = 0;
        root->finalized = true;
        root->recording = false;
        root->content_gen = src->content_gen;
        root->link = holder->sub_clones;
        holder->sub_clones = root;
    }
    return holder;
}

// b371: expose immutable-snapshot retain/release so QueueSubmit can drop the shim lock while lowering
// (recording threads then overlap with lowering; caller must hold the shim cmd lock for both calls).
void mlnCmdBufferRetain(MlnCmdBuffer *cb) { if (cb) cb->refs++; }
void mlnCmdBufferRelease(MlnCmdBuffer *cb) { if (cb) cmd_release(cb); }

// Recording -> Finalize bake check without a GPU (LARECOMP_MLN_SELFTEST=1 at startup).
int mlnCmdSelftest(void) {
    unsigned fail = 0;
    int checks = 0;
#define CHK(cond) do { checks++; if (!(cond)) fail |= (1u << (checks & 31)); } while (0)

    MlnCmdBuffer *sub = mlnCmdBufferCreate();
    MlnCmdBuffer *cb = mlnCmdBufferCreate();
    if (!sub || !cb) return 1;

    mlnCmdBufferBegin(sub);
    mlnCmdSetViewport(sub, 0, 0, 320, 240, 0, 1);
    mlnCmdDraw(sub, 4, 0, 4, 0, 1);
    mlnCmdBufferEnd(sub);

    MlnPassDesc pass;
    memset(&pass, 0, sizeof pass);
    pass.width = 1920; pass.height = 1080; pass.layers = 1; pass.samples = 1;
    pass.color_count = 1;
    pass.color[0].format = 0x1234; pass.color[0].load_op = MLN_LOAD_OP_CLEAR; pass.color[0].store_op = MLN_STORE_OP_STORE;
    pass.color[0].texture = (MlnTexture *)(uintptr_t)0x44;
    pass.has_depth = 1;

    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    rt.color_count = 2;
    rt.color[0] = (MlnTexture *)(uintptr_t)0x51; rt.color[1] = (MlnTexture *)(uintptr_t)0x52;
    rt.color_has_view[1] = 1; rt.color_view[1].layer_min = 2; rt.color_view[1].layer_max = 2;
    rt.depth = (MlnTexture *)(uintptr_t)0x53;

    MlnVertexAttribState at[2];
    mlnVertexAttribStateDefaults(&at[0]);
    mlnVertexAttribStateDefaults(&at[1]);
    mlnVertexAttribStateSetFormat(&at[0], 0x2A, 0);
    mlnVertexAttribStateSetFormat(&at[1], 0x2B, 12);
    MlnVertexStreamState st[1];
    mlnVertexStreamStateDefaults(&st[0]);
    mlnVertexStreamStateSetStride(&st[0], 32);

    MlnBlendState bs; mlnBlendStateDefaults(&bs); mlnBlendStateSetTarget(&bs, 1); mlnBlendStateSetBlendFunc(&bs, 6, 7, 6, 7);
    MlnColorState cs; mlnColorStateDefaults(&cs); mlnColorStateSetBlendEnable(&cs, 1, true);
    MlnChannelMaskState cm; mlnChannelMaskStateDefaults(&cm); mlnChannelMaskStateSetChannelMask(&cm, 0, true, true, false, false);
    MlnDepthStencilState ds; mlnDepthStencilStateDefaults(&ds); mlnDepthStencilStateSetDepthTestEnable(&ds, true);
    MlnPolygonState ps; mlnPolygonStateDefaults(&ps); mlnPolygonStateSetCullFace(&ps, 2);
    MlnMultisampleState ms; mlnMultisampleStateDefaults(&ms);
    MlnTextureView tv; mlnTextureViewDefaults(&tv);
    MlnTexture tex; mlnTextureDefaults(&tex);

    mlnCmdBufferBegin(cb);
    mlnCmdBindPipeline(cb, (MlnPipeline *)(uintptr_t)0x11);
    mlnCmdBindSet(cb, 0, (MlnBindingSet *)(uintptr_t)0x22);
    mlnCmdBindProgram(cb, (MlnProgram *)(uintptr_t)0x66);
    mlnCmdSetRenderTargets(cb, &rt);
    mlnCmdSetBlendState(cb, &bs);
    mlnCmdSetColorState(cb, &cs);
    mlnCmdSetChannelMaskState(cb, &cm);
    mlnCmdSetDepthStencilState(cb, &ds);
    mlnCmdSetPolygonState(cb, &ps);
    mlnCmdSetMultisampleState(cb, &ms);
    mlnCmdSetVertexAttribs(cb, 2, at);
    mlnCmdSetVertexStreams(cb, 1, st);
    mlnCmdBindVertexBuffer(cb, 0, 0x70000000ull, 4096, 32);
    mlnCmdBindUniform(cb, 0, 0, 0x80000000ull, 256);
    mlnCmdBindStorage(cb, 2, 1, 0x90000000ull, 1024);
    { MlnSampler smp; mlnSamplerDefaults(&smp); mlnCmdBindTexture(cb, 1, 2, &tex, &tv, true, 0x00010002, &smp); }
    mlnCmdBindTexturesDeferred(cb, 1, 4, 3, 0xA0000000ull);
    mlnCmdSetDepthRange(cb, 0.0f, 1.0f);
    mlnCmdSetBlendColor(cb, (const float[4]){0.25f, 0.5f, 0.75f, 1.0f});
    mlnCmdSetStencilRef(cb, 3);
    mlnCmdSetStencilMask(cb, 0xFF);
    mlnCmdSetStencilValueMask(cb, 0x7F);
    mlnCmdSetDepthBounds(cb, 0.1f, 0.9f);
    mlnCmdSetPolygonOffset(cb, 1.0f, 2.0f, 0.01f);
    mlnCmdSetLineWidth(cb, 1.5f);
    mlnCmdSetPointSize(cb, 8.0f);
    mlnCmdSetDepthClamp(cb, true);
    mlnCmdSetRasterizerDiscard(cb, false);
    mlnCmdSetTexturePool(cb, (void *)(uintptr_t)0xB0);
    mlnCmdSetSamplerPool(cb, (void *)(uintptr_t)0xB1);
    mlnCmdReportCounter(cb, 0, 0);
    mlnCmdResetCounter(cb, 0);
    mlnCmdSetTiledCache(cb, 1, 128, 64);
    mlnCmdSetScratchMemory(cb, 0xC0000000ull, 4096);
    float cclr[4] = {0.1f, 0.2f, 0.3f, 1.0f};
    int32_t crg[6] = {1, 2, 3, 4, 0, 0};
    MlnTexture ctex; mlnTextureDefaults(&ctex);
    mlnCmdClearColor(cb, 0, cclr, 0xF);
    mlnCmdClearDepthStencil(cb, 1, 1.0f, 0x5A, 0xFF);
    mlnCmdClearTexture(cb, &ctex, &tv, true, crg, cclr, 0xF);
    mlnCmdReportCounterAt(cb, 2, 0xD0000000ull);
    mlnCmdCall(cb, sub);
    mlnCmdBeginPass(cb, &pass);
    mlnCmdSetViewport(cb, 0, 0, 1920, 1080, 0, 1);
    mlnCmdDraw(cb, 4, 0, 3, 0, 1);
    mlnCmdBindSet(cb, 0, (MlnBindingSet *)(uintptr_t)0x33);
    mlnCmdDrawIndexed(cb, 4, 2, 0x60000000ull, 36, 1, 0, 0);
    mlnCmdEndPass(cb);
    mlnCmdDispatch(cb, 8, 8, 1);
    mlnCmdBeginPass(cb, &pass);  // left open: Finalize must close it implicitly
    mlnCmdDraw(cb, 4, 0, 6, 0, 1);
    mlnCmdBufferEnd(cb);

    // Guards keep a failing count from dereferencing NULL: the selftest must report FAIL, never crash.
    CHK(cb->pass_count == 2);
    CHK(cb->draw_count == 3);
    CHK(cb->dropped_ops == 0);
    int bp0 = -1, bp1 = -1, ep0 = -1;
    for (uint32_t i = 0; i < cb->op_count; i++) {
        uint32_t cd = cb->ops[i].hdr.code;
        if (cd == MLN_OP_BEGIN_PASS) { if (bp0 < 0) bp0 = (int)i; else if (bp1 < 0) bp1 = (int)i; }
        else if (cd == MLN_OP_END_PASS && ep0 < 0) ep0 = (int)i + 1;
    }
    CHK(cb->pass_count > 0 && cb->passes[0].draw_count == 2 && bp0 >= 0 && cb->passes[0].first_op == (uint32_t)bp0 && ep0 > 0 && cb->passes[0].end_op == (uint32_t)ep0);
    CHK(cb->pass_count > 1 && cb->passes[1].draw_count == 1 && bp1 >= 0 && cb->passes[1].first_op == (uint32_t)bp1 && (cb->passes[1].flags & MLN_PASS_FLAG_IMPLICIT_END));
    CHK(cb->draw_count > 1 && cb->draws[1].mode == 4 && cb->draws[1].index_type == 2 && cb->draws[1].index_addr == 0x60000000ull && cb->draws[1].index_count == 36);
    CHK(cb->draw_count > 0 && cb->draws[0].mode == 4 && cb->draws[0].first_instance == 0 && cb->draws[0].vertex_count == 3);
    CHK(cb->draw_count > 0 && cb->draws[0].pipeline == (MlnPipeline *)(uintptr_t)0x11);
    CHK(cb->draw_count > 0 && cb->draws[0].sets[0] == (MlnBindingSet *)(uintptr_t)0x22);
    CHK(cb->draw_count > 1 && cb->draws[1].sets[0] == (MlnBindingSet *)(uintptr_t)0x33);
    CHK(cb->draw_count > 1 && cb->draws[1].flags == MLN_DRAW_FLAG_INDEXED && cb->draws[1].index_count == 36);
    CHK(cb->draw_count > 2 && cb->draws[2].flags == 0 && cb->draws[2].vertex_count == 6);
    CHK(cb->draw_count > 2 && cb->draws[0].pass_index == 0 && cb->draws[2].pass_index == 1);
    CHK(cb->draw_count > 0 && cb->draws[0].op_index < cb->op_count && cb->ops[cb->draws[0].op_index].hdr.code == MLN_OP_DRAW);
    CHK(cb->draw_count > 1 && cb->draws[1].op_index < cb->op_count && cb->ops[cb->draws[1].op_index].hdr.code == MLN_OP_DRAW_INDEXED);
    CHK(cb->rt_count == 1 && cb->rts[0].color_count == 2 && cb->rts[0].color[1] == (MlnTexture *)(uintptr_t)0x52);
    CHK(cb->rt_count == 1 && cb->rts[0].depth == (MlnTexture *)(uintptr_t)0x53 && cb->rts[0].color_has_view[1] && cb->rts[0].color_view[1].layer_min == 2);
    CHK(cb->attrib_snap_count == 2 && cb->attrib_snap[1].format == 0x2B && cb->attrib_snap[1].offset == 12);
    CHK(cb->stream_snap_count == 1 && cb->stream_snap[0].stride == 32);
    CHK(cb->pass_desc_count == 2 && cb->pass_descs[0].color[0].texture == (MlnTexture *)(uintptr_t)0x44 && cb->pass_descs[0].has_depth);
    CHK(sub->draw_count == 1 && sub->finalized && sub->draws[0].op_index < sub->op_count && sub->ops[sub->draws[0].op_index].hdr.code == MLN_OP_DRAW);
    unsigned calls = 0;
    for (uint32_t i = 0; i < cb->op_count; i++) {
        if (cb->ops[i].hdr.code == MLN_OP_CALL) {
            calls++;
            CHK(cb->ops[i].call.sub == sub);
        }
        CHK(cb->ops[i].hdr.code < MLN_OP_COUNT && cb->ops[i].hdr.code != MLN_OP_NOP);
    }
    CHK(calls == 1);
    int named = 0;
    for (uint32_t k = 0; k < MLN_OP_COUNT; k++) if (mlnOpName(k) && mlnOpName(k)[0] != '?') named++;
    CHK(named == MLN_OP_COUNT);

#undef CHK
    LOG("[mln] selftest %s (checks=%d passes=%u draws=%u subs=%u ops=%u dropped=%u fail=0x%x)\n", fail ? "FAIL" : "PASS", checks,
        cb->pass_count, cb->draw_count, calls, cb->op_count, cb->dropped_ops, fail);
    mlnCmdBufferDestroy(sub);
    mlnCmdBufferDestroy(cb);
    return (int)fail;
}