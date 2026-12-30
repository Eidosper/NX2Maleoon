// MLN ABI shims, slices 3+4: the rest of the M1 surface (196 - 83 = 113 symbols).
//   - command buffer recording group (56): nvnCommandBuffer* -> mlnCmd* typed ops (mln_cmd.c)
//   - textures / views / pools (34), samplers (16), programs (4), device handle + proc address (3)
//
// Same conventions as mln_shim.c: guest pointers in c->x[i], float args in c->v[i], return value in c->x[0];
// the host object pointer lives in the guest object's first 8 bytes (SH_HOST), exactly like the legacy HLE
// objects, so guest code that shallow-copies opaque objects keeps working.  MLN's own tag (MLN_OBJ_TAG) at
// guest offset 8 marks an object initialized under MLN; the texture builder keeps the NVN 55 layout.
#include "mln_shim.h"
#include "../tegra.h"
#include "../vulkan/nvn_probe.h"  // (LARECOMP_PROBE=1: game-visible event probe, shared with the NVN path)
#include "../vulkan/passdbg.h"    // b190: passdbg_key (WATCH_FK wkprog diagnostic)

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

extern void mlnShimCmdLock(void), mlnShimCmdUnlock(void);
extern void mlnLowerLock(void), mlnLowerUnlock(void);

#define SH_A(i) (c->x[(i)])
#define SH_AP(i) ((void *)(uintptr_t)c->x[(i)])
#define SH_RET(v) (c->x[0] = (uint64_t)(v))
#define SH_F(i) (*(float *)&c->v[(i)])
#define SH_HOSTP(guest) (*(void **)(uintptr_t)(guest))

extern int g_mln_trace_fast;
#define MSHIM(name) static void mshim_##name##_impl(Cpu *c); static void mshim_##name(Cpu *c) { if (g_mln_trace_fast) mln_trace_note(#name, c); mshim_##name##_impl(c); if (g_mln_trace_fast && c->x[0] == 0) mln_trace_zero_ret(#name, c); } static void mshim_##name##_impl(Cpu *c)

#define MLN_OBJ_TAG 0x4d4c4e54u  // 'MLNT'

// libc helpers in the runtime (dispatch.c): the proc-address shim hands back HLE stubs.
extern uint64_t hle_register(const char *name, HostFn fn);
extern HostFn hle_lookup_impl(const char *name);

static uint32_t g32(const uint8_t *p, int off) { uint32_t v; memcpy(&v, p + off, 4); return v; }
static int vblog_on(void) {  // b90: LARECOMP_MLN_VBLOG=1 — log every distinct vertex attrib/stream state the guest binds
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_MLN_VBLOG") ? 1 : 0;
    return v;
}
// b116 (0069): LARECOMP_MLN_CMDLOG=1 — per-frame record/submit structure (which lists get called into which cb, with what
// op counts) to tell a game-side double call from a shim snapshot duplication
static int mln_cmdlog(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_CMDLOG"); v = e && *e && strcmp(e, "0") != 0; }
    return v;
}
static uint64_t g64(const uint8_t *p, int off) { uint64_t v; memcpy(&v, p + off, 8); return v; }
static void w32(uint8_t *p, int off, uint32_t v) { memcpy(p + off, &v, 4); }
static void w64(uint8_t *p, int off, uint64_t v) { memcpy(p + off, &v, 8); }

// b193: WATCH_FK phase B positive control — watched program pointers seen at nvnProgramSetShaders (wkprog).  BindProgram /
// ProgramFinalize compare against this list so "wbind=0" can be told apart from "the program pointer was never bound / freed".
static void *g_wk_ptr[8][16];
static uint32_t g_wk_ptr_n[8];
static uint32_t g_bind_calls, g_bind_fs, g_bind_wkptr, g_fin_calls, g_fin_wk;

// ---------------------------------------------------------------- texture layout (Tegra block-linear)

typedef struct MshTexLayout {
    uint32_t target, flags, width, height, depth, layers, levels, format, samples, ds_mode;
    uint64_t stride;
    uint64_t packed_layout;
    TexLayout l;
    uint64_t size;
} MshTexLayout;

static bool target_is_array(uint32_t t) { return t == 3 || t == 4 || t == 6 || t == 8 || t == 9; }
static bool bld_is_linear(const uint8_t *b) { return (g32(b, 8) & 0x10) || g32(b, 0xC) == 10; }

static void bld_layout(const uint8_t *b, TexLayout *t) {
    memset(t, 0, sizeof *t);
    uint32_t target = g32(b, 0xC);
    t->fmt = nvn_format_info(g32(b, 0x20));
    t->width = g32(b, 0x10);
    t->height = (target == 0 || target == 3) ? 1 : g32(b, 0x14);
    if (target == 3) t->layers = g32(b, 0x14);
    t->depth = target == 2 ? g32(b, 0x18) : 1;
    if (target_is_array(target) && target != 3) t->layers = g32(b, 0x18);
    if (target == 8) t->layers = 6;
    if (!t->layers) t->layers = 1;
    t->levels = g32(b, 0x1C) ? g32(b, 0x1C) : 1;
    tegra_layout_init(t);
    uint64_t pl = g64(b, 0x50);
    if (pl && (uint32_t)pl <= 5) t->block_height_log2 = (uint32_t)pl;
}

static uint64_t bld_storage_size(const uint8_t *b) {
    if (g32(b, 0xC) == 10) {  // buffer texture
        const FormatInfo *fi = nvn_format_info(g32(b, 0x20));
        return (uint64_t)g32(b, 0x10) * (fi ? fi->bpb : 0);
    }
    if (bld_is_linear(b)) return g64(b, 0x30) * (uint64_t)g32(b, 0x14);
    TexLayout t;
    bld_layout(b, &t);
    return tegra_total_size(&t);
}

static void tex_layout_of(const MlnTexture *t, TexLayout *l) {
    memset(l, 0, sizeof *l);
    l->width = (uint32_t)t->width; l->height = (uint32_t)t->height; l->depth = (uint32_t)t->depth;
    l->layers = t->layers; l->levels = (uint32_t)t->levels;
    l->fmt = nvn_format_info(t->format);
    l->block_height_log2 = t->block_height_log2;
    l->block_depth_log2 = t->block_depth_log2;
}

// ---------------------------------------------------------------- texture object table

typedef struct MshTexOwner {
    uint64_t guest;
    MlnTexture *t;
} MshTexOwner;

#define MSH_TEX_TAB 8192
static MlnTexture *g_mln_tex_tab[MSH_TEX_TAB];
static uint64_t g_mln_tex_debug;

static uint32_t tex_hash(uint64_t addr, uint32_t fmt) {
    uint64_t h = addr * 0x9E3779B97F4A7C15ull ^ ((uint64_t)fmt << 32);
    return (uint32_t)(h ^ (h >> 29)) & (MSH_TEX_TAB - 1);
}

static bool tex_same_desc(const MlnTexture *a, const MlnTexture *b) {
    return a->storage_addr == b->storage_addr && a->width == b->width && a->height == b->height &&
           a->depth == b->depth && a->layers == b->layers && a->levels == b->levels && a->format == b->format &&
           a->target == b->target && a->flags == b->flags && a->samples == b->samples && a->ds_mode == b->ds_mode &&
           a->stride == b->stride && a->block_height_log2 == b->block_height_log2;
}

static MlnTexture *tex_find_same(const MlnTexture *want) {
    uint32_t h = tex_hash(want->storage_addr, want->format);
    for (uint32_t i = 0; i < MSH_TEX_TAB; i++) {
        MlnTexture *e = g_mln_tex_tab[(h + i) & (MSH_TEX_TAB - 1)];
        if (!e) return NULL;
        if (tex_same_desc(e, want)) return e;
    }
    return NULL;
}

static void tex_track(MlnTexture *t) {
    uint32_t h = tex_hash(t->storage_addr, t->format);
    for (uint32_t i = 0; i < MSH_TEX_TAB; i++) {
        MlnTexture **e = &g_mln_tex_tab[(h + i) & (MSH_TEX_TAB - 1)];
        if (!*e) { *e = t; return; }
    }
}

// Guest texture object -> MLN texture: the pointer is at guest offset 0, the MLN tag at offset 8.
static MlnTexture *tex_of(uint64_t guest) {
    if (guest < 0x10000) return NULL;  // (small integers are texture indices, not guest object pointers)
    if (*(uint32_t *)(uintptr_t)(guest + 8) != MLN_OBJ_TAG) return NULL;
    return (MlnTexture *)SH_HOSTP(guest);
}

static void mlnTexDecode(const MlnTexture *t, uint8_t swz[4]) {
    for (int i = 0; i < 4; i++) swz[i] = (uint8_t)t->swizzle[i];
}

// ================================================================ textures (34)

#define TB32(off) g32((const uint8_t *)SH_AP(0), (off))
#define TB64(off) g64((const uint8_t *)SH_AP(0), (off))
#define TBW32(off, v) w32((uint8_t *)SH_AP(0), (off), (uint32_t)(v))
#define TBW64(off, v) w64((uint8_t *)SH_AP(0), (off), (uint64_t)(v))

MSHIM(nvnTextureBuilderSetDevice) { TBW64(0, SH_A(1)); }
MSHIM(nvnTextureBuilderSetDefaults) {
    uint8_t *b = SH_AP(0);
    memset(b + 8, 0, 0x58);
    w32(b, 0xC, 1);  // 2D
    w32(b, 0x10, 1); w32(b, 0x14, 1); w32(b, 0x18, 1);
    w32(b, 0x1C, 1);
    b[0x28] = 2; b[0x29] = 3; b[0x2A] = 4; b[0x2B] = 5;
}
MSHIM(nvnTextureBuilderSetFlags) { TBW32(8, SH_A(1)); }
MSHIM(nvnTextureBuilderSetTarget) { TBW32(0xC, SH_A(1)); }
MSHIM(nvnTextureBuilderSetWidth) { TBW32(0x10, SH_A(1)); }
MSHIM(nvnTextureBuilderSetHeight) { TBW32(0x14, SH_A(1)); }
MSHIM(nvnTextureBuilderSetDepth) { TBW32(0x18, SH_A(1)); }
MSHIM(nvnTextureBuilderSetSize2D) { TBW32(0x10, SH_A(1)); TBW32(0x14, SH_A(2)); TBW32(0x18, 1); }
MSHIM(nvnTextureBuilderSetLevels) { TBW32(0x1C, SH_A(1)); }
MSHIM(nvnTextureBuilderSetFormat) { TBW32(0x20, SH_A(1)); }
MSHIM(nvnTextureBuilderSetSamples) { TBW32(0x24, SH_A(1)); }
MSHIM(nvnTextureBuilderSetSwizzle) {
    uint8_t *b = SH_AP(0);
    b[0x28] = (uint8_t)SH_A(1); b[0x29] = (uint8_t)SH_A(2); b[0x2A] = (uint8_t)SH_A(3); b[0x2B] = (uint8_t)SH_A(4);
}
MSHIM(nvnTextureBuilderSetDepthStencilMode) { TBW32(0x2C, SH_A(1)); }
MSHIM(nvnTextureBuilderSetStride) { TBW64(0x30, SH_A(1)); }
MSHIM(nvnTextureBuilderSetStorage) { TBW64(0x38, SH_A(1)); TBW64(0x40, SH_A(2)); }
MSHIM(nvnTextureBuilderSetPackagedTextureLayout) {
    const uint8_t *src = SH_AP(1);
    TBW64(0x50, src ? *(const uint64_t *)src : 0);
}
MSHIM(nvnTextureBuilderGetStorageSize) { SH_RET(bld_storage_size(SH_AP(0))); }
MSHIM(nvnTextureBuilderGetStorageAlignment) { SH_RET(bld_is_linear(SH_AP(0)) ? 32 : 512); }
MSHIM(nvnTextureBuilderGetStorageClass) { SH_RET(0); }

static uint64_t g_mln_tex_live;

MSHIM(nvnTextureInitialize) {
    uint64_t g = SH_A(0);
    const uint8_t *b = (const uint8_t *)SH_AP(1);
    MlnTexture *t = (MlnTexture *)calloc(1, sizeof *t);
    if (!t) { SH_RET(0); return; }
    mlnTextureDefaults(t);
    t->flags = g32(b, 8);
    t->target = g32(b, 0xC);
    t->width = (int32_t)g32(b, 0x10);
    t->height = (int32_t)g32(b, 0x14);
    t->depth = (int32_t)g32(b, 0x18);
    t->levels = g32(b, 0x1C) ? (int32_t)g32(b, 0x1C) : 1;
    t->format = g32(b, 0x20);
    t->samples = (int32_t)g32(b, 0x24);
    for (int i = 0; i < 4; i++) t->swizzle[i] = b[0x28 + i];
    t->ds_mode = g32(b, 0x2C);
    t->stride = (uint32_t)g64(b, 0x30);
    uint64_t pool_guest = g64(b, 0x38);
    MlnMemoryPool *pool = pool_guest ? (MlnMemoryPool *)SH_HOSTP(pool_guest) : NULL;
    t->pool = pool;
    t->pool_offset = g64(b, 0x40);
    t->storage_addr = pool ? (uint64_t)(uintptr_t)pool->storage + t->pool_offset : 0;
    TexLayout L;
    bld_layout(b, &L);
    t->depth = L.depth;  // b151: 0x18 is the layer count for array targets (2D array / cube): depth stays 1
                          // (was: depth = layers -> the upload layout treated an array as a 3D texture: lsize x layers, only
                          // layer 0 uploaded, mip offsets x layers -> every array texture (terrain 83/100 layers, ...) wrong)
    t->layers = (int32_t)(L.layers ? L.layers : 1);
    t->block_height_log2 = L.block_height_log2;
    t->block_depth_log2 = L.block_depth_log2;
    t->storage_size = bld_storage_size(b);
    t->debug_id = ++g_mln_tex_debug;
    t->finalized = true;
    uint8_t swz[4]; mlnTexDecode(t, swz);

    // Same description already live (BOTW creates thousands of duplicates, and copies objects): share one.
    MlnTexture *same = t->storage_addr ? tex_find_same(t) : NULL;
    if (same) {
        // b161: the shared MlnTexture keeps the first object's swizzle; an object with a different swizzle still maps
        // to it (same image), and its own swizzle travels with the pool slot (see nvnTexturePoolRegisterTexture).
        if (same->swizzle[0] != swz[0] || same->swizzle[1] != swz[1] || same->swizzle[2] != swz[2] ||
            same->swizzle[3] != swz[3]) {
            static uint32_t nswzdiff;
            if (nswzdiff++ < 16)
                LOG("[mln] texdedup swz-diff: guest=%llx fmt=%x %dx%d shared{swz=%u,%u,%u,%u} new{swz=%u,%u,%u,%u}\n",
                    (unsigned long long)g, t->format, t->width, t->height, same->swizzle[0], same->swizzle[1],
                    same->swizzle[2], same->swizzle[3], swz[0], swz[1], swz[2], swz[3]);
        }
        free(t);
        t = same;
    } else if (t->storage_addr) {
        tex_track(t);
    }
    t->refs++;
    uint64_t did = ++g_mln_tex_debug;  // the object's own debug id (like legacy: every Initialize gets one)
    (void)did;
    SH_HOSTP(g) = t;
    w32((uint8_t *)(uintptr_t)g, 8, MLN_OBJ_TAG);
    memcpy((uint8_t *)(uintptr_t)g + 12, swz, 4);
    w64((uint8_t *)(uintptr_t)g, 16, t->debug_id);
    g_mln_tex_live++;
    SH_RET(1);
}

MSHIM(nvnTextureFinalize) {
    uint64_t g = SH_A(0);
    SH_HOSTP(g) = NULL;
}

MSHIM(nvnTextureGetFlags) {
    MlnTexture *t = tex_of(SH_A(0));
    SH_RET(t ? t->flags : 0);
}

MSHIM(nvnTextureGetZCullStorageSize) { SH_RET(0); }

// b121: LARECOMP_MLN_TEXLOG=1 — log CPU -> texture writes (nvnTextureWriteTexels / FlushTexels): the save screen's
// blurred backdrop (320x180 0x3d) is never a draw target, so this is the candidate writer.
static int mln_texlog(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_MLN_TEXLOG") ? 1 : 0;
    return v;
}
MSHIM(nvnTextureFlushTexels) {
    nvn_probe_cnt("texflush");
    nvn_probe_ev("mln.texflush", SH_A(0), 0, 0, 0);
    if (mln_texlog()) {
        MlnTexture *t = tex_of(SH_A(0));
        if (t) LOG("[mln] FlushTexels tex=%p id=%u fmt=0x%x %dx%d flags=0x%x storage=%#llx\n", (void *)t, t->debug_id, t->format,
                   t->width, t->height, t->flags, (unsigned long long)t->storage_addr);
    }
    (void)c;
}

MSHIM(nvnTextureWriteTexels) {
    nvn_probe_cnt("texwrite");
    nvn_probe_ev("mln.texwrite", SH_A(0), SH_A(2), SH_A(4), SH_A(5));
    MlnTexture *t = tex_of(SH_A(0));
    const int32_t *r = (const int32_t *)SH_AP(2);
    if (!t || !r || !t->storage_addr) return;
    mlnLowerLock();  // b441: guest texture storage is read by an in-flight lowering (b371 unlocked lower)
    mlnShimCmdLock();
    {   static int nlog;
        if (mln_texlog() && nlog++ < 300)
            LOG("[mln] WriteTexels #%d tex=%p id=%u fmt=0x%x %dx%d lv=%d flags=0x%x region=%d,%d,%d %dx%dx%d data=%p storage=%#llx\n",
                nlog, (void *)t, t->debug_id, t->format, t->width, t->height, t->levels, t->flags, r[0], r[1], r[2], r[3],
                r[4], r[5], SH_AP(3), (unsigned long long)t->storage_addr);
    }
    TexLayout l; tex_layout_of(t, &l);
    LevelLayout ll = tegra_level(&l, 0);
    if (r[0] == 0 && r[1] == 0 && (uint32_t)r[3] == (uint32_t)t->width && (uint32_t)r[4] == (uint32_t)t->height) {
        tegra_swizzle((const uint8_t *)SH_AP(3), (uint8_t *)(uintptr_t)(t->storage_addr + ll.offset), ll.wb, ll.hb,
                      r[5] > 0 ? (uint32_t)r[5] : 1, l.fmt ? l.fmt->bpb : 1, ll.block_height_log2, ll.block_depth_log2);
    } else {
        LOG("[mln] partial WriteTexels not implemented\n");
    }
    mlnShimCmdUnlock();
    mlnLowerUnlock();
}

MSHIM(nvnTextureCompare) {
    uint64_t g0 = SH_A(0), g1 = SH_A(1);
    MlnTexture *a = tex_of(g0), *b = tex_of(g1);
    if (!a || !b) { SH_RET(0); return; }
    // b270: each object's own swizzle (guest +12, written by nvnTextureInitialize) is part of the comparison, as in
    // legacy nvnTextureCompare (upstream objects.c: obj_swizzle g0/g1 && texture_same_storage && memcmp swizzle).
    // Same image + another swizzle = NOT equal: told equal (both objects point at the shared MlnTexture) the game did
    // not register the second object, whose swizzle forces alpha to one; the "+" menu backdrop then sampled the
    // blurred world snapshot (A2B10G10R10, stored alpha 0) with alpha 0 through the plain RGBA view and SRC_ALPHA
    // blending drew it black instead of the blurred game world (NVN showed it correctly).
    if (!tex_same_desc(a, b)) { SH_RET(0); return; }
    const uint8_t *s0 = (const uint8_t *)(uintptr_t)(g0 + 12), *s1 = (const uint8_t *)(uintptr_t)(g1 + 12);
    SH_RET(memcmp(s0, s1, 4) == 0);
}

// ---- texture views (packed 16-byte guest struct)

MSHIM(nvnTextureViewSetDefaults) { memset(SH_AP(0), 0, 16); }
MSHIM(nvnTextureViewSetLevels) {
    uint8_t *v = SH_AP(0);
    v[6] |= 1; v[9] = (uint8_t)SH_A(1); v[10] = (uint8_t)SH_A(2);
}
MSHIM(nvnTextureViewSetLayers) {
    uint8_t *v = SH_AP(0);
    v[6] |= 2;
    uint16_t minl = (uint16_t)SH_A(1), num = (uint16_t)SH_A(2);
    memcpy(v + 0, &minl, 2); memcpy(v + 2, &num, 2);
}
MSHIM(nvnTextureViewSetFormat) {
    uint8_t *v = SH_AP(0);
    v[6] |= 4;
    uint16_t f = (uint16_t)SH_A(1);
    memcpy(v + 4, &f, 2);
}
MSHIM(nvnTextureViewSetSwizzle) {
    uint8_t *v = SH_AP(0);
    v[6] |= 8;
    for (int i = 0; i < 4; i++) v[11 + i] = (uint8_t)SH_A(1 + i);
}
MSHIM(nvnTextureViewSetDepthStencilMode) { uint8_t *v = SH_AP(0); v[6] |= 16; v[8] = (uint8_t)SH_A(1); }
MSHIM(nvnTextureViewSetTarget) { uint8_t *v = SH_AP(0); v[6] |= 32; v[7] = (uint8_t)SH_A(1); }

// ---- texture / sampler pools (guest: pool@0, mempool@8, offset@16, count@24)

MSHIM(nvnTexturePoolInitialize) {
    uint64_t g = SH_A(0);
    MlnMemoryPool *mp = (MlnMemoryPool *)SH_HOSTP(SH_A(1));
    uint64_t off = SH_A(2);
    uint32_t count = (uint32_t)SH_A(3);
    MlnDescPool *p = (MlnDescPool *)calloc(1, sizeof *p);
    if (!p) return;
    p->count = count;
    p->is_sampler = 0;
    p->mem_offset = off;
    p->addr = mp ? (void *)((uint8_t *)mp->storage + off) : NULL;
    p->tex = count ? (MlnTexSlot *)calloc(count, sizeof(MlnTexSlot)) : NULL;
    SH_HOSTP(g) = p;
    w64((uint8_t *)(uintptr_t)g, 8, SH_A(1));
    w64((uint8_t *)(uintptr_t)g, 16, off);
    w64((uint8_t *)(uintptr_t)g, 24, count);
}

MSHIM(nvnTexturePoolRegisterTexture) {
    mlnLowerLock();  // b441: pool entries are read by an in-flight lowering (unlocked from b371)
    mlnShimCmdLock();
    MlnDescPool *p = (MlnDescPool *)SH_HOSTP(SH_A(0));
    uint32_t id = (uint32_t)SH_A(1);
    if (!p || !p->tex || id >= p->count) { mlnShimCmdUnlock(); mlnLowerUnlock(); return; }
    MlnTexSlot *s = &p->tex[id];
    uint64_t tg = SH_A(2);
    s->texture = tex_of(tg);
    if (s->texture && tg >= 0x10000) {  // b161: this texture object's own swizzle (written at guest +12 by nvnTextureInitialize)
        const uint8_t *ps = (const uint8_t *)(uintptr_t)(tg + 12);
        for (int i = 0; i < 4; i++) s->tex_swz[i] = ps[i];
        s->has_tex_swz = 1;
        if (s->texture->format == 0x3d && s->texture->width == 320 && s->texture->height == 180) {  // b163 probe: registrations of the blur tex
            static uint32_t nreg;
            if (nreg++ < 96)
                LOG("[mln] texpool reg: id=%u guest=%llx swz=%u,%u,%u,%u view=%d\n", id, (unsigned long long)tg,
                    s->tex_swz[0], s->tex_swz[1], s->tex_swz[2], s->tex_swz[3], SH_A(3) ? 1 : 0);
        }
    }
    if (SH_A(3)) {
        mlnTextureViewFromGuest(&s->view, (const uint8_t *)SH_AP(3));
        s->has_view = 1;
    } else {
        s->has_view = 0;
    }
    mlnShimCmdUnlock();
    mlnLowerUnlock();
}

// ================================================================ samplers (16)

typedef struct MshSmpB {
    uint64_t device;
    uint8_t min_filter, mag_filter, wrap[3], compare_mode, compare_func, reduction;
    float lod_min, lod_max, lod_bias, max_aniso;
    float border[4];
} MshSmpB;

static void smp_from_builder(const MshSmpB *b, MlnSampler *s) {
    memset(s, 0, sizeof *s);
    s->min_filter = b->min_filter;
    s->mag_filter = b->mag_filter;
    s->mipmap_filter = b->min_filter >= 4 ? 1u : 0u;  // linear mip when the min filter is *_MIPMAP_LINEAR
    s->reduction_filter = b->reduction;
    s->wrap_s = b->wrap[0]; s->wrap_t = b->wrap[1]; s->wrap_r = b->wrap[2];
    s->lod_min = b->lod_min; s->lod_max = b->lod_max; s->lod_bias = b->lod_bias; s->max_aniso = b->max_aniso;
    memcpy(s->border_color, b->border, 16);
    s->compare = b->compare_mode ? (uint32_t)b->compare_func : 0u;
    s->finalized = true;
}

static bool smp_same(const MlnSampler *a, const MlnSampler *b) {
    return a->min_filter == b->min_filter && a->mag_filter == b->mag_filter && a->mipmap_filter == b->mipmap_filter &&
           a->reduction_filter == b->reduction_filter && a->wrap_s == b->wrap_s && a->wrap_t == b->wrap_t &&
           a->wrap_r == b->wrap_r && a->lod_min == b->lod_min && a->lod_max == b->lod_max && a->lod_bias == b->lod_bias &&
           a->max_aniso == b->max_aniso && a->compare == b->compare &&
           memcmp(a->border_color, b->border_color, sizeof a->border_color) == 0;
}

MSHIM(nvnSamplerBuilderSetDevice) { w64((uint8_t *)SH_AP(0), 0, SH_A(1)); }
MSHIM(nvnSamplerBuilderSetDefaults) {
    MshSmpB *b = (MshSmpB *)SH_AP(0);
    uint64_t dev = b->device;
    memset(b, 0, sizeof *b);
    b->device = dev;
    b->wrap[0] = b->wrap[1] = b->wrap[2] = 1;  // REPEAT
    b->lod_min = 0; b->lod_max = 1000.0f; b->max_aniso = 1.0f;
    b->compare_func = 4;
}
MSHIM(nvnSamplerBuilderSetMinMagFilter) {
    MshSmpB *b = (MshSmpB *)SH_AP(0);
    b->min_filter = (uint8_t)SH_A(1); b->mag_filter = (uint8_t)SH_A(2);
}
MSHIM(nvnSamplerBuilderSetWrapMode) {
    MshSmpB *b = (MshSmpB *)SH_AP(0);
    b->wrap[0] = (uint8_t)SH_A(1); b->wrap[1] = (uint8_t)SH_A(2); b->wrap[2] = (uint8_t)SH_A(3);
}
MSHIM(nvnSamplerBuilderSetLodClamp) { MshSmpB *b = (MshSmpB *)SH_AP(0); b->lod_min = SH_F(0); b->lod_max = SH_F(1); }
MSHIM(nvnSamplerBuilderSetLodBias) { ((MshSmpB *)SH_AP(0))->lod_bias = SH_F(0); }
MSHIM(nvnSamplerBuilderSetCompare) {
    MshSmpB *b = (MshSmpB *)SH_AP(0);
    b->compare_mode = (uint8_t)SH_A(1); b->compare_func = (uint8_t)SH_A(2);
}
MSHIM(nvnSamplerBuilderSetBorderColor) { memcpy(((MshSmpB *)SH_AP(0))->border, SH_AP(1), 16); }
MSHIM(nvnSamplerBuilderSetMaxAnisotropy) { ((MshSmpB *)SH_AP(0))->max_aniso = SH_F(0); }
MSHIM(nvnSamplerBuilderSetReductionFilter) { ((MshSmpB *)SH_AP(0))->reduction = (uint8_t)SH_A(1); }

MSHIM(nvnSamplerInitialize) {
    uint64_t g = SH_A(0);
    const MshSmpB *b = (const MshSmpB *)SH_AP(1);
    MlnSampler *s = (MlnSampler *)calloc(1, sizeof *s);
    if (!s) { SH_RET(0); return; }
    smp_from_builder(b, s);
    SH_HOSTP(g) = s;
    memcpy((uint8_t *)(uintptr_t)g + 8, (const uint8_t *)b + 8, sizeof(MshSmpB) - 8);
    SH_RET(1);
}

MSHIM(nvnSamplerFinalize) { SH_HOSTP(SH_A(0)) = NULL; }
MSHIM(nvnSamplerSetDebugLabel) { (void)c; }
MSHIM(nvnSamplerCompare) {
    MlnSampler *a = (MlnSampler *)SH_HOSTP(SH_A(0)), *b = (MlnSampler *)SH_HOSTP(SH_A(1));
    if (!a || !b) { SH_RET(0); return; }
    SH_RET(a == b || smp_same(a, b));
}

MSHIM(nvnSamplerPoolInitialize) {
    uint64_t g = SH_A(0);
    MlnMemoryPool *mp = (MlnMemoryPool *)SH_HOSTP(SH_A(1));
    uint64_t off = SH_A(2);
    uint32_t count = (uint32_t)SH_A(3);
    MlnDescPool *p = (MlnDescPool *)calloc(1, sizeof *p);
    if (!p) return;
    p->count = count;
    p->is_sampler = 1;
    p->mem_offset = off;
    p->addr = mp ? (void *)((uint8_t *)mp->storage + off) : NULL;
    p->smp = count ? (MlnSampler *)calloc(count, sizeof(MlnSampler)) : NULL;
    SH_HOSTP(g) = p;
    w64((uint8_t *)(uintptr_t)g, 8, SH_A(1));
    w64((uint8_t *)(uintptr_t)g, 16, off);
    w64((uint8_t *)(uintptr_t)g, 24, count);
}

MSHIM(nvnSamplerPoolRegisterSampler) {
    mlnLowerLock();
    mlnShimCmdLock();
    MlnDescPool *p = (MlnDescPool *)SH_HOSTP(SH_A(0));
    uint32_t id = (uint32_t)SH_A(1);
    if (!p || !p->smp || id >= p->count) { mlnShimCmdUnlock(); mlnLowerUnlock(); return; }
    MlnSampler *src = (MlnSampler *)SH_HOSTP(SH_A(2));
    if (src) p->smp[id] = *src;
    else memset(&p->smp[id], 0, sizeof(MlnSampler));
    mlnShimCmdUnlock();
    mlnLowerUnlock();
}

// ================================================================ programs (4)

static void prog_set_shaders(Cpu *c, int stride) {
    MlnProgram *p = (MlnProgram *)SH_HOSTP(SH_A(0));
    uint32_t n = (uint32_t)SH_A(1);
    const uint8_t *data = (const uint8_t *)SH_AP(2);
    if (!p) { SH_RET(0); return; }
    memset(p->stages, 0, sizeof p->stages);
    p->stage_mask = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t code = g64(data, (int)(i * (uint32_t)stride));
        uint64_t control = g64(data, (int)(i * (uint32_t)stride + 8));
        uint32_t stage = 5;
        if (code && *(const uint32_t *)(uintptr_t)code == 0x12345678u) {
            uint32_t sph0 = *(const uint32_t *)(uintptr_t)(code + 0x30);
            switch ((sph0 >> 10) & 0xF) {
                case 1: stage = 0; break;
                case 5: stage = 1; break;
                case 4: stage = 2; break;
                case 2: stage = 3; break;
                case 3: stage = 4; break;
                default: stage = 5; break;
            }
        }
        MlnShaderStage *st = &p->stages[stage];
        st->stage = stage;
        st->code_addr = code;
        st->code_size = 0;
        if (control) {
            uint32_t const_offset = *(const uint32_t *)(uintptr_t)(control + 0x700);
            st->const_size = *(const uint32_t *)(uintptr_t)(control + 0x6FC);
            // b63: the inline constant bank sits after the shader code at code + const_offset (legacy cbuf_info
            // k == 1: guest_copy(stages[stage].code_addr + const_offset, ...)).  It used to be control + const_offset,
            // which is a different object entirely.
            st->const_addr = code + const_offset;
            // b61: legacy translates with max_size = const_offset (inline-constant start = end of the code block) or
            // 0x10000 when unset (exec.c:5599 p->cmax[i]); decoding the whole fixed 0x2000 window ran into the inline
            // constant pool of shaders whose code ends earlier ("unknown instruction <float bits>").
            st->code_size = const_offset ? const_offset : 0x10000;
        }
        if (stage == 5) {  // b174: compute workgroup size, read exactly where NVN's compute_program_ex does (exec.c)
            for (int q = 0; q < 3; q++) {
                st->local[q] = control ? *(const uint32_t *)(uintptr_t)(control + 0x748 + 4 * q) : 1;
                if (!st->local[q]) st->local[q] = 1;
            }
            static uint32_t ncslog;
            if (ncslog++ < 32)
                LOG("[mln] cs prog #%u code=%llx control=%llx local=%ux%ux%u const=%u@%llx size=%llu\n", ncslog,
                    (unsigned long long)code, (unsigned long long)control, st->local[0], st->local[1], st->local[2],
                    st->const_size, (unsigned long long)st->const_addr, (unsigned long long)st->code_size);
        }
        p->stage_mask |= 1u << stage;
    }
    p->finalized = true;
    {   // b190: WATCH_FK phase A — did the game build a program containing a watched fs? (wkprog)
        extern int mlnVkWatchFkIdx(uint32_t fk8);
        if (p->stage_mask & (1u << 1)) {
            MlnShaderStage *f = &p->stages[1];
            uint32_t fk8 = (uint32_t)(passdbg_key(f->code_addr) >> 32);
            int wi = mlnVkWatchFkIdx(fk8);
            if (wi >= 0) {
                static uint32_t g_wkprog_n[8];
                if (g_wk_ptr_n[wi] < 16) g_wk_ptr[wi][g_wk_ptr_n[wi]++] = p;  // b193: positive-control pointer list
                if (g_wkprog_n[wi] < 8) {
                    g_wkprog_n[wi]++;
                    LOG("[mln] wkprog#%u prog=%p fk=%08x vs=%08x code=%llx\n", g_wkprog_n[wi], (void *)p, fk8,
                        (uint32_t)(passdbg_key(p->stages[0].code_addr) >> 32), (unsigned long long)f->code_addr);
                }
            }
        }
    }
    SH_RET(1);
}

MSHIM(nvnProgramInitialize) {
    MlnProgram *p = (MlnProgram *)calloc(1, sizeof *p);
    SH_HOSTP(SH_A(0)) = p;
    SH_RET(p ? 1 : 0);
}
MSHIM(nvnProgramFinalize) {
    uint64_t g = SH_A(0);
    mlnLowerLock();  // b441: free() must not race an in-flight lowering walking op->bind_program pointers
    void *pv = SH_HOSTP(g);
    g_fin_calls++;
    for (int k = 0; k < 8 && pv; k++)  // b193: was a wkprog program freed?
        for (uint32_t q = 0; q < g_wk_ptr_n[k]; q++)
            if (g_wk_ptr[k][q] == pv) {
                g_fin_wk++;
                if (g_fin_wk <= 8) LOG("[mln] wkfree#%u prog=%p wk=%d\n", g_fin_wk, pv, k);
            }
    free(pv);
    SH_HOSTP(g) = NULL;
    mlnLowerUnlock();
}
MSHIM(nvnProgramSetShaders) { prog_set_shaders(c, 16); }
MSHIM(nvnProgramSetShadersExt) { prog_set_shaders(c, 24); }

// ================================================================ command buffer recording (56)

typedef struct MshCmd {
    MlnCmdBuffer *cb;
    uint64_t cmd_addr, cmd_size;
    uint64_t ctrl_addr, ctrl_size;
    uint64_t callback, callback_data;
    MlnDescPool *tpool, *spool;
    // b192: WATCH_FK phase B shadow state — 0 = no watched program bound on this command buffer, else watch index + 1;
    // wbound_draws = draw records made while it stayed bound (see the wbind / wunbind / wdraw logs)
    uint32_t wbound_p1, wbound_draws;
} MshCmd;

// b192: watch index of a program whose FS is a watched fs key (-1 otherwise)
static int watch_prog_idx(const MlnProgram *p) {
    extern int mlnVkWatchFkIdx(uint32_t fk8);
    if (!p || !(p->stage_mask & (1u << 1)) || !p->stages[1].code_addr) return -1;
    return mlnVkWatchFkIdx((uint32_t)(passdbg_key(p->stages[1].code_addr) >> 32));
}

// b192: WATCH_FK phase B — the game called a draw while a watched program was the bound one (recorded at the shim, before
// any lowering / submission can drop it).  Phase A (wkprog) saw nvnProgramSetShaders; wdraw sees the draw call itself.
static uint32_t g_wb_n[8], g_wu_n[8], g_wd_n[8];  // per watch key: binds, unbinds, draws while bound (logged first 8)
static void watch_draw_note(MshCmd *m, const char *fn, uint32_t a, uint32_t b, uint32_t c2, uint32_t d, uint32_t e) {
    if (!m || !m->wbound_p1) return;
    uint32_t wi = m->wbound_p1 - 1;
    m->wbound_draws++;
    uint32_t n = ++g_wd_n[wi];
    if (n <= 8 || (n & 255u) == 0)
        LOG("[mln] wdraw#%u wi=%u fn=%s a=%u b=%u c=%u d=%u e=%u cb=%p\n", n, wi, fn, a, b, c2, d, e,
            (void *)m->cb);
}

// b192/193: phase B counters for the present stats line (mln_vk.c)
void mlnShimWatchStats(uint32_t *bind, uint32_t *unbind, uint32_t *draws, uint32_t *calls, uint32_t *fsprog,
                       uint32_t *wkptr) {
    uint32_t b = 0, u = 0, d = 0;
    for (int i = 0; i < 8; i++) { b += g_wb_n[i]; u += g_wu_n[i]; d += g_wd_n[i]; }
    if (bind) *bind = b;
    if (unbind) *unbind = u;
    if (draws) *draws = d;
    if (calls) *calls = g_bind_calls;
    if (fsprog) *fsprog = g_bind_fs;
    if (wkptr) *wkptr = g_bind_wkptr;
}
uint32_t mlnShimWatchFin(uint32_t *fin_calls, uint32_t *fin_wk) {
    if (fin_calls) *fin_calls = g_fin_calls;
    if (fin_wk) *fin_wk = g_fin_wk;
    return g_wk_ptr_n[0] + g_wk_ptr_n[1];
}

// b52: guest object address -> MshCmd, in HOST memory.  The game hands us a fresh stack NVNcommandBuffer whose 8 bytes
// are stale stack garbage (b51 read SH_HOSTP(g) first and dereferenced 0xffffffff -> SIGSEGV at 1.6 s).
typedef struct CmdMapEnt { uint64_t key; MshCmd *m; } CmdMapEnt;
static CmdMapEnt *g_cmd_map;
static uint32_t g_cmd_map_cap, g_cmd_map_n;
static MshCmd *cmd_map_get(uint64_t g) {
    if (!g || !g_cmd_map_cap) return NULL;
    uint32_t j = (uint32_t)((g >> 4) * 2654435761u) & (g_cmd_map_cap - 1);
    for (uint32_t i = 0; i < g_cmd_map_cap; i++) {
        if (g_cmd_map[j].key == g) return g_cmd_map[j].m;
        if (!g_cmd_map[j].key) return NULL;
        j = (j + 1) & (g_cmd_map_cap - 1);
    }
    return NULL;
}
static void cmd_map_grow(void) {
    uint32_t ncap = g_cmd_map_cap ? g_cmd_map_cap * 2 : 1024;
    CmdMapEnt *nm = (CmdMapEnt *)calloc(ncap, sizeof *nm);
    if (!nm) return;
    for (uint32_t i = 0; i < g_cmd_map_cap; i++) {
        if (!g_cmd_map[i].key) continue;
        uint32_t j = (uint32_t)((g_cmd_map[i].key >> 4) * 2654435761u) & (ncap - 1);
        while (nm[j].key) j = (j + 1) & (ncap - 1);
        nm[j] = g_cmd_map[i];
    }
    free(g_cmd_map);
    g_cmd_map = nm;
    g_cmd_map_cap = ncap;
}
static void cmd_map_put(uint64_t g, MshCmd *m) {
    if (!g || !m) return;
    if (g_cmd_map_n * 2 >= g_cmd_map_cap) cmd_map_grow();
    if (!g_cmd_map_cap) return;
    uint32_t j = (uint32_t)((g >> 4) * 2654435761u) & (g_cmd_map_cap - 1);
    while (g_cmd_map[j].key) {
        if (g_cmd_map[j].key == g) { g_cmd_map[j].m = m; return; }
        j = (j + 1) & (g_cmd_map_cap - 1);
    }
    g_cmd_map[j].key = g;
    g_cmd_map[j].m = m;
    g_cmd_map_n++;
}
static MshCmd *sh_cmd(uint64_t guest) { return cmd_map_get(guest); }

// Command-buffer handle resolution for CallCommands / SubmitCommands: the handle is either the opaque pointer returned
// by nvnCommandBufferEndRecording (a registered MlnCmdBuffer*) or a guest NVNcommandBuffer object pointer.
// b51: this was a fixed 1024-entry array.  BOTW re-initializes command buffers constantly (~27k/s at boot) and the
// table filled ~5 s after start: every later list handle was unresolvable and CallCommands/SubmitCommands dropped it
// (black screen).  Now an open-addressing set that grows, and one guest NVNcommandBuffer object keeps one MshCmd +
// MlnCmdBuffer for its whole life (re-Initialize reuses it), so the object count follows the game's distinct objects.
static MlnCmdBuffer **g_cb_set;
static uint32_t g_cb_set_cap, g_cb_set_n;
static uint64_t g_cb_resolved, g_cb_unresolved;

static void cb_set_grow(void) {
    uint32_t ncap = g_cb_set_cap ? g_cb_set_cap * 2 : 1024;
    MlnCmdBuffer **ns = (MlnCmdBuffer **)calloc(ncap, sizeof *ns);
    if (!ns) return;
    for (uint32_t i = 0; i < g_cb_set_cap; i++) {
        MlnCmdBuffer *e = g_cb_set[i];
        if (!e) continue;
        uint32_t j = (uint32_t)(((uintptr_t)e >> 4) * 2654435761u) & (ncap - 1);
        while (ns[j]) j = (j + 1) & (ncap - 1);
        ns[j] = e;
    }
    free(g_cb_set);
    g_cb_set = ns;
    g_cb_set_cap = ncap;
}
static void cb_register(MlnCmdBuffer *p) {
    if (!p) return;
    if (g_cb_set_n * 2 >= g_cb_set_cap) cb_set_grow();
    if (!g_cb_set_cap) return;
    uint32_t j = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u) & (g_cb_set_cap - 1);
    while (g_cb_set[j]) {
        if (g_cb_set[j] == p) return;
        j = (j + 1) & (g_cb_set_cap - 1);
    }
    g_cb_set[j] = p;
    g_cb_set_n++;
}
static bool cb_registered(const MlnCmdBuffer *p) {
    if (!p || !g_cb_set_cap) return false;
    uint32_t j = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u) & (g_cb_set_cap - 1);
    for (uint32_t i = 0; i < g_cb_set_cap; i++) {
        if (g_cb_set[j] == p) return true;
        if (!g_cb_set[j]) return false;
        j = (j + 1) & (g_cb_set_cap - 1);
    }
    return false;
}
// b119: the game calls NVN from several threads — a recording thread keeps calling Begin/EndRecording while the
// submit thread is inside nvnQueueSubmitCommands -> mlnVkLower.  Without a lock the recording thread evicted (and
// freed) the very frozen list the submit thread was walking (SIGSEGV inside apply_op, mln_lower.c:331).
// One recursive mutex serialises the command-buffer entry points (Begin/End/Call/Submit); recursive so a hook that
// ever re-enters the shim on the same thread cannot deadlock.
static pthread_mutex_t g_cmd_mu;
static void cmd_mu_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_cmd_mu, &a);
    pthread_mutexattr_destroy(&a);
}
void mlnShimCmdLock(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, cmd_mu_init);
    pthread_mutex_lock(&g_cmd_mu);
}
void mlnShimCmdUnlock(void) { pthread_mutex_unlock(&g_cmd_mu); }

// b117/b119 (0069): a list handle is per *recording*, not per command-buffer object.  BOTW re-records the same few
// NVNcommandBuffer objects dozens of times per frame (Begin..End in a loop) and keeps every handle EndRecording
// returned: with the handle being the object's MlnCmdBuffer*, an old handle resolved to whatever had last been
// recorded into that object.  Observed in clog: a state-only list's handle had become the 80-draw scene list, so
// frames drew the scene twice (and stale state everywhere else).
// Each EndRecording now freezes the list into its own immutable copy; the ring bounds memory.  Measured handle
// lifetime in b118 clog: p50 15 / p90 21 / p99 93 / max 286 EndRecording events -> 512 slots covers it.
// b197: FIFO 512 ring evicted list handles the game still held: b196 log showed four `cb? unresolved handle`
// at frame ~1041; a skipped sub-list drops all its draws (missing near grass/terrain), and a recycled pointer can
// even rebind an old handle to the wrong list (extra far mountain/tree draws).  Larger slot count + LRU: lists
// that are still being resolved stay pinned, dead ones are evicted.
#define MLN_FROZEN_N 4096
#define MLN_FROZEN_HT 32768
uint64_t g_frozen_adds, g_frozen_resolves;
static MlnCmdBuffer *g_frozen_holder[MLN_FROZEN_N], *g_frozen_list[MLN_FROZEN_N];
static uint16_t g_frozen_prev[MLN_FROZEN_N], g_frozen_next[MLN_FROZEN_N];
static uint32_t g_frozen_head = 0xFFFF, g_frozen_tail = 0xFFFF, g_frozen_used;
static uint32_t g_frozen_evict, g_frozen_evict_recent;
static uint64_t g_frozen_hits;
// b339: pointer -> slot map + LRU list (was a 4096-entry linear scan on every resolve and every add)
static uint32_t g_frozen_ht[MLN_FROZEN_HT];  // slot + 1; 0 empty, 0xFFFFFFFF tombstone
static uint32_t g_frozen_ht_n, g_frozen_ht_tomb;
static uint32_t fht_hash(const void *p) { return (uint32_t)((((uintptr_t)p >> 4) * 2654435761u) ^ (((uintptr_t)p >> 14) * 2246822519u)) & (MLN_FROZEN_HT - 1); }
static void fht_rebuild(void) {
    memset(g_frozen_ht, 0, sizeof g_frozen_ht);
    g_frozen_ht_n = g_frozen_ht_tomb = 0;
    for (uint32_t i = 0; i < MLN_FROZEN_N; i++) if (g_frozen_holder[i]) {
        const void *keys[2] = { g_frozen_list[i], g_frozen_holder[i] };
        int nk = (keys[0] == keys[1]) ? 1 : 2;
        for (int k = 0; k < nk; k++) {
            uint32_t j = fht_hash(keys[k]);
            while (g_frozen_ht[j]) j = (j + 1) & (MLN_FROZEN_HT - 1);
            g_frozen_ht[j] = i + 1; g_frozen_ht_n++;
        }
    }
}
static uint32_t fht_find(const void *p) {
    uint32_t j = fht_hash(p);
    for (uint32_t k = 0; k < MLN_FROZEN_HT; k++) {
        uint32_t v = g_frozen_ht[j];
        if (!v) return 0xFFFFFFFFu;
        if (v != 0xFFFFFFFFu) { uint32_t i = v - 1; if (g_frozen_list[i] == p || g_frozen_holder[i] == p) return i; }
        j = (j + 1) & (MLN_FROZEN_HT - 1);
    }
    return 0xFFFFFFFFu;
}
static void fht_del(const void *p) {
    uint32_t j = fht_hash(p);
    for (uint32_t k = 0; k < MLN_FROZEN_HT; k++) {
        uint32_t v = g_frozen_ht[j];
        if (!v) return;
        if (v != 0xFFFFFFFFu) {
            uint32_t i = v - 1;
            const void *keys[2] = { g_frozen_list[i], g_frozen_holder[i] };
            int nk = (keys[0] == keys[1]) ? 1 : 2, match = 0;
            for (int q = 0; q < nk; q++) if (keys[q] == p) match = 1;
            if (match) { g_frozen_ht[j] = 0xFFFFFFFFu; g_frozen_ht_tomb++; return; }
        }
        j = (j + 1) & (MLN_FROZEN_HT - 1);
    }
}
static void fht_put(const void *p, uint32_t slot) {
    if (g_frozen_ht_n + g_frozen_ht_tomb > MLN_FROZEN_HT / 2) fht_rebuild();
    if (!p) return;
    uint32_t j = fht_hash(p), first_tomb = 0xFFFFFFFFu;
    for (uint32_t k = 0; k < MLN_FROZEN_HT; k++) {
        uint32_t v = g_frozen_ht[j];
        if (v == 0) {
            uint32_t dst = first_tomb != 0xFFFFFFFFu ? first_tomb : j;
            if (first_tomb != 0xFFFFFFFFu) g_frozen_ht_tomb--;
            g_frozen_ht[dst] = slot + 1; g_frozen_ht_n++; return;
        }
        if (v != 0xFFFFFFFFu) {
            uint32_t i = v - 1;
            if (g_frozen_list[i] == p || g_frozen_holder[i] == p) return;
        }
        if (v == 0xFFFFFFFFu && first_tomb == 0xFFFFFFFFu) first_tomb = j;
        j = (j + 1) & (MLN_FROZEN_HT - 1);
    }
}
static void lru_unlink(uint32_t i) {
    uint32_t p = g_frozen_prev[i], n = g_frozen_next[i];
    if (p != 0xFFFF) g_frozen_next[p] = (uint16_t)n; else g_frozen_head = n;
    if (n != 0xFFFF) g_frozen_prev[n] = (uint16_t)p; else g_frozen_tail = p;
    g_frozen_prev[i] = g_frozen_next[i] = 0xFFFF;
}
static void lru_push_tail(uint32_t i) {
    g_frozen_prev[i] = (uint16_t)g_frozen_tail; g_frozen_next[i] = 0xFFFF;
    if (g_frozen_tail != 0xFFFF) g_frozen_next[g_frozen_tail] = (uint16_t)i; else g_frozen_head = i;
    g_frozen_tail = i;
}
static MlnCmdBuffer *frozen_owned(const MlnCmdBuffer *p) {
    if (!p) return NULL;
    uint32_t i = fht_find(p);
    if (i == 0xFFFFFFFFu) return NULL;
    if (g_frozen_tail != i) { lru_unlink(i); lru_push_tail(i); }
    g_frozen_hits++;
    return (MlnCmdBuffer *)p;
}
static MlnCmdBuffer *frozen_add(MlnCmdBuffer *cb) {
    g_frozen_adds++;
    MlnCmdBuffer *holder = mlnCmdBufferFreeze(cb);
    if (!holder) return NULL;
    uint32_t i;
    if (g_frozen_used < MLN_FROZEN_N) i = g_frozen_used++;
    else {  // full: evict the least-recently-resolved list that is not pinned for an in-flight lowering
        // b436: b371 lowers with g_cmd_mu released and pins resolved frozen lists via mlnCmdBufferRetain (root->refs++).
        // Evicting a pinned slot removes it from g_frozen_ht, so mlnShimCmdRegistered() in mlnVkLower returns false and
        // the command buffer gets skipped mid-submit (dropped layers / split screen).  Walk the LRU for an unpinned one.
        i = 0xFFFF;
        for (uint32_t s = g_frozen_head; s != 0xFFFF; s = g_frozen_next[s]) {
            MlnCmdBuffer *lst = g_frozen_list[s];
            if (!lst || lst->refs <= 1) { i = (uint32_t)s; break; }
        }
        if (i == 0xFFFF) {
            static uint32_t once;
            if (once++ < 8) LOG("[mln] cbmap all %u frozen slots pinned, not adding\n", MLN_FROZEN_N);
            return NULL;
        }
        uint64_t age = (uint64_t)g_frozen_adds;  // (approximate; only for the recent-evict log)
        if (mln_cmdlog() || g_frozen_evict < 8 || (g_frozen_evict & 1023) == 1023)
            LOG("[mln] cbmap evict slot=%u unresolved=%llu%s\n", i,
                (unsigned long long)g_cb_unresolved, age < 512 ? " (recent)" : "");
        fht_del(g_frozen_list[i]);
        if (g_frozen_holder[i] != g_frozen_list[i]) fht_del(g_frozen_holder[i]);
        if (g_frozen_holder[i]) mlnCmdBufferDestroy(g_frozen_holder[i]);  // frees the whole clone tree
        g_frozen_evict++;
        lru_unlink(i);
    }
    g_frozen_holder[i] = holder;
    g_frozen_list[i] = holder->sub_clones ? holder->sub_clones : holder;
    fht_put(g_frozen_list[i], i);
    if (holder != g_frozen_list[i]) fht_put(holder, i);
    lru_push_tail(i);
    if (mln_cmdlog())
        LOG("[mln] clog frozen slot=%u hold=%p list=%p ops=%u clone=%u\n", i, (void *)holder,
            (void *)g_frozen_list[i], (unsigned)holder->op_count, holder->sub_clones ? 1u : 0u);
    return g_frozen_list[i];
}
void mlnShimFrozenStats(uint64_t *unres, uint64_t *evict, uint64_t *evict_recent, uint64_t *hits, uint32_t *used,
                        uint32_t *cap) {
    if (unres) *unres = g_cb_unresolved;
    if (evict) *evict = g_frozen_evict;
    if (evict_recent) *evict_recent = g_frozen_evict_recent;
    if (hits) *hits = g_frozen_hits;
    if (used) *used = g_frozen_used;
    if (cap) *cap = MLN_FROZEN_N;
}
MlnCmdBuffer *mlnShimResolveCmd(uint64_t h) {
    if (!h) return NULL;
    g_frozen_resolves++;
    {   // handle from EndRecording: a frozen list (per-recording content)
        MlnCmdBuffer *fz = frozen_owned((const MlnCmdBuffer *)(uintptr_t)h);
        if (fz) { g_cb_resolved++; return fz; }
    }
    if (cb_registered((MlnCmdBuffer *)(uintptr_t)h)) { g_cb_resolved++; return (MlnCmdBuffer *)(uintptr_t)h; }
    // guest command-buffer object pointer route: only accept a cb that is one of ours (a garbage MshCmd* crashed here)
    if (h >= 0x10000 && h < 0x800000000ull) {
        MshCmd *mc = sh_cmd(h);
        if (mc && cb_registered(mc->cb)) { g_cb_resolved++; return mc->cb; }
    }
    g_cb_unresolved++;
    if (g_cb_unresolved <= 16 || (g_cb_unresolved & 0xFFFF) == 0)
        LOG("[mln] cb? unresolved handle 0x%llx (registered=%u unresolved=%llu)\n", (unsigned long long)h, g_cb_set_n,
            (unsigned long long)g_cb_unresolved);
    return NULL;
}

bool mlnShimCmdRegistered(const MlnCmdBuffer *cb) { return cb_registered(cb) || frozen_owned(cb) != NULL; }

MSHIM(nvnCommandBufferInitialize) {
    uint64_t g = SH_A(0);
    if (!g) return;
    MshCmd *m = sh_cmd(g);
    if (m && m->cb) {  // same guest object initialized again: reuse its slot (re-Initialize resets nothing until Begin)
        m->cmd_addr = 0; m->cmd_size = 0; m->ctrl_addr = 0; m->ctrl_size = 0;
        return;
    }
    m = (MshCmd *)calloc(1, sizeof *m);
    if (!m) return;
    m->cb = mlnCmdBufferCreate();
    if (!m->cb) { free(m); return; }
    cb_register(m->cb);
    cmd_map_put(g, m);
}

MSHIM(nvnCommandBufferFinalize) {
    // NVN command-buffer handles stay valid after Finalize; keep the MshCmd + MlnCmdBuffer so re-Initialize of the same
    // guest object reuses it and recorded list handles never dangle (nothing is freed until the process exits).
    (void)c;
}

MSHIM(nvnCommandBufferAddCommandMemory) {
    // Legacy skips the pool lookup once control memory is attached (BOTW calls this with a NULL pool then): dereferencing
    // A(1) unconditionally crashed the game's world-load path.
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    m->cmd_size = SH_A(3);
    if (m->ctrl_addr) return;
    uint64_t pool = SH_A(1);
    MlnMemoryPool *mp = pool ? (MlnMemoryPool *)SH_HOSTP(pool) : NULL;
    if (!mp) return;
    m->cmd_addr = (uint64_t)(uintptr_t)mp->storage + SH_A(2);
}

MSHIM(nvnCommandBufferAddControlMemory) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    m->ctrl_addr = SH_A(1);
    m->ctrl_size = SH_A(2);
}

MSHIM(nvnCommandBufferBeginRecording) {
    mlnShimCmdLock();
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) { if (mln_cmdlog()) LOG("[mln] clog begin cb=%p\n", (void *)m->cb); mlnCmdBufferBegin(m->cb); }
    mlnShimCmdUnlock();
}

MSHIM(nvnCommandBufferEndRecording) {
    mlnShimCmdLock();
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) { SH_RET(0); mlnShimCmdUnlock(); return; }
    mlnCmdBufferEnd(m->cb);
    MlnCmdBuffer *fz = frozen_add(m->cb);  // b117: seal the list (handle is per recording, not per cb object)
    if (mln_cmdlog())
        LOG("[mln] clog end cb=%p ops=%u draws=%u h=%p\n", (void *)m->cb, (unsigned)m->cb->op_count,
            (unsigned)m->cb->draw_count, (void *)(fz ? fz : m->cb));
    SH_RET((uint64_t)(uintptr_t)(fz ? fz : m->cb));  // opaque list handle (what CallCommands / QueueSubmitCommands receive)
    mlnShimCmdUnlock();
}

// Report usage the way NVN does (and the legacy HLE does): when control memory is attached the recorded commands
// live in control memory and command memory stays unused (GetCommandMemoryUsed == 0); only without control memory
// does command memory carry the list. Size each record like the legacy shadow record (CmdRec 80 B / SHADOW_K 8 = 10
// game bytes per op) instead of an inflated per-op estimate: the game branches on "command used != 0" and advances
// its command-memory arena by the returned count.
static uint64_t cmd_used(const MshCmd *m) {
    if (!m || !m->cb) return 0;
    uint32_t n = m->cb->op_count ? m->cb->op_count : m->cb->sealed_op_count;
    return (uint64_t)n * 10;
}
MSHIM(nvnCommandBufferGetCommandMemoryUsed) {
    MshCmd *m = sh_cmd(SH_A(0));
    uint64_t used = m && !m->ctrl_addr ? cmd_used(m) : 0;
    if (m && m->cmd_size && used > m->cmd_size) used = m->cmd_size;
    SH_RET(used);
}
MSHIM(nvnCommandBufferGetControlMemoryUsed) {
    MshCmd *m = sh_cmd(SH_A(0));
    uint64_t used = m && m->ctrl_addr ? cmd_used(m) : 0;
    if (m && m->ctrl_size && used > m->ctrl_size) used = m->ctrl_size;
    SH_RET(used);
}

MSHIM(nvnCommandBufferSetMemoryCallback) { MshCmd *m = sh_cmd(SH_A(0)); if (m) m->callback = SH_A(1); }
MSHIM(nvnCommandBufferSetMemoryCallbackData) { MshCmd *m = sh_cmd(SH_A(0)); if (m) m->callback_data = SH_A(1); }

MSHIM(nvnCommandBufferCallCommands) {
    nvn_probe_cnt("call");
    nvn_probe_ev("mln.call", SH_A(0), SH_A(1), SH_A(2), 0);
    mlnShimCmdLock();
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m || !m->cb) { mlnShimCmdUnlock(); return; }
    uint32_t n = (uint32_t)SH_A(1);
    const uint64_t *h = (const uint64_t *)SH_AP(2);
    if (!h) { mlnShimCmdUnlock(); return; }
    if (mln_cmdlog())
        LOG("[mln] clog call cb=%p n=%u h0=0x%llx%s\n", (void *)m->cb, (unsigned)n, (unsigned long long)(n ? h[0] : 0),
            n > 1 ? " ..." : "");
    for (uint32_t i = 0; i < n; i++) {
        MlnCmdBuffer *sub = mlnShimResolveCmd(h[i]);
        if (mln_cmdlog())
            LOG("[mln] clog   call[%u] sub=%p ops=%u draws=%u\n", (unsigned)i, (void *)sub,
                sub ? (unsigned)sub->op_count : 0u, sub ? (unsigned)sub->draw_count : 0u);
        if (!sub || sub == m->cb) continue;
        MlnCmdBuffer *snap = mlnCmdBufferTakeSnapshot(m->cb, sub);  // legacy copies the sub-list content at call time
        if (snap) mlnCmdCall(m->cb, snap);
    }
    mlnShimCmdUnlock();
}

// ---- state binds (guest packed bytes -> MLN value blocks; the enum numbers are the same in NVN and Vulkan:
// legacy put them straight into pipeline keys, so no renumbering happens here)

MSHIM(nvnCommandBufferBindBlendState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *b = SH_AP(1);
    if (!m || !b) return;
    MlnBlendState s; mlnBlendStateDefaults(&s);
    mlnBlendStateSetTarget(&s, b[0] & 7);
    mlnBlendStateSetBlendFunc(&s, b[1], b[2], b[3], b[4]);
    mlnBlendStateSetBlendEquation(&s, b[5], b[6]);
    mlnCmdSetBlendState(m->cb, &s);
}

MSHIM(nvnCommandBufferBindColorState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *s = SH_AP(1);
    if (!m || !s) return;
    MlnColorState cs; mlnColorStateDefaults(&cs);
    cs.blend_enable_mask = s[0];
    cs.logic_op = s[1];
    cs.alpha_test = s[2];
    mlnCmdSetColorState(m->cb, &cs);
}

MSHIM(nvnCommandBufferBindChannelMaskState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *p = SH_AP(1);
    if (!m || !p) return;
    MlnChannelMaskState cs;
    cs.mask = g32(p, 0);
    mlnCmdSetChannelMaskState(m->cb, &cs);
}

MSHIM(nvnCommandBufferBindDepthStencilState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *d = SH_AP(1);
    if (!m || !d) return;
    MlnDepthStencilState ds; mlnDepthStencilStateDefaults(&ds);
    ds.depth_test = d[0] ? 1 : 0;
    ds.depth_write = d[1] ? 1 : 0;
    ds.depth_func = (uint8_t)(d[2] & 0xF);
    ds.stencil_test = d[3] ? 1 : 0;
    ds.front_func = (uint8_t)(d[4] & 0xF);
    ds.back_func = (uint8_t)(d[4] >> 4);
    uint32_t ops = (uint32_t)d[5] | (uint32_t)d[6] << 8 | (uint32_t)d[7] << 16;
    ds.front_fail = (uint8_t)(ops & 0xF);
    ds.front_zfail = (uint8_t)((ops >> 4) & 0xF);
    ds.front_zpass = (uint8_t)((ops >> 8) & 0xF);
    ds.back_fail = (uint8_t)((ops >> 12) & 0xF);
    ds.back_zfail = (uint8_t)((ops >> 16) & 0xF);
    ds.back_zpass = (uint8_t)((ops >> 20) & 0xF);
    mlnCmdSetDepthStencilState(m->cb, &ds);
}

MSHIM(nvnCommandBufferBindPolygonState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *p = SH_AP(1);
    if (!m || !p) return;
    MlnPolygonState ps; mlnPolygonStateDefaults(&ps);
    mlnPolygonStateSetCullFace(&ps, p[0]);
    mlnPolygonStateSetFrontFace(&ps, p[1]);
    mlnPolygonStateSetPolygonMode(&ps, p[2]);
    mlnPolygonStateSetPolygonOffsetEnables(&ps, p[3]);
    mlnCmdSetPolygonState(m->cb, &ps);
}

MSHIM(nvnCommandBufferBindMultisampleState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *s = SH_AP(1);
    if (!m || !s) return;
    MlnMultisampleState ms; mlnMultisampleStateDefaults(&ms);
    ms.enable = s[0] ? 1 : 0;
    ms.samples = g32(s, 4);
    ms.raster_samples = g32(s, 8);
    ms.alpha_to_coverage = s[0xC];
    ms.alpha_to_coverage_dither = s[0xD];
    ms.coverage_to_color_enable = s[0xE];
    ms.coverage_to_color_output = s[0xF];
    mlnCmdSetMultisampleState(m->cb, &ms);
}

MSHIM(nvnCommandBufferBindProgram) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    MlnProgram *pr = (MlnProgram *)SH_HOSTP(SH_A(1));
    mlnCmdBindProgram(m->cb, pr);
    {   // b192: WATCH_FK phase B — remember whether a watched program is bound on this command buffer (wbind/wunbind)
        int wi = watch_prog_idx(pr);
        // b193: positive control — total binds, binds of any FS program, and binds whose pointer is one of the wkprog programs
        g_bind_calls++;
        if (pr && (pr->stage_mask & (1u << 1))) g_bind_fs++;
        for (int k = 0; k < 8; k++)
            for (uint32_t q = 0; q < g_wk_ptr_n[k]; q++)
                if (g_wk_ptr[k][q] == (void *)pr) {
                    g_bind_wkptr++;
                    if (g_bind_wkptr <= 4)
                        LOG("[mln] wbptr#%u prog=%p wk=%d stage_mask=%x watch_wi=%d cb=%p\n", g_bind_wkptr,
                            (void *)pr, k, pr->stage_mask, wi, (void *)m->cb);
                }
        if (m->wbound_p1 && wi != (int)(m->wbound_p1 - 1)) {
            uint32_t pi = m->wbound_p1 - 1;
            if (g_wu_n[pi] < 8) {
                g_wu_n[pi]++;
                LOG("[mln] wunbind#%u wi=%u draws_while_bound=%u cb=%p new_w=%d\n", g_wu_n[pi], pi, m->wbound_draws,
                    (void *)m->cb, wi);
            }
        }
        m->wbound_p1 = wi >= 0 ? (uint32_t)wi + 1 : 0;
        m->wbound_draws = 0;
        if (wi >= 0 && g_wb_n[wi] < 8) {
            g_wb_n[wi]++;
            LOG("[mln] wbind#%u wi=%d prog=%p fk=%08x cb=%p\n", g_wb_n[wi], wi, (void *)pr,
                (uint32_t)(passdbg_key(pr->stages[1].code_addr) >> 32), (void *)m->cb);
        }
    }
}

MSHIM(nvnCommandBufferBindUniformBuffer) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdBindUniform(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), SH_A(3), (uint32_t)SH_A(4));
}

MSHIM(nvnCommandBufferBindStorageBuffer) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdBindStorage(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), SH_A(3), (uint32_t)SH_A(4));
}

// b66: record only the raw handle; mln_lower.c resolves it at apply time against the pool bound by the last
// SetTexturePool (legacy: the raw handle lives in st.tex[stage][slot], the texture is looked up at exec time).
static void cb_bind_tex_handle(MshCmd *m, uint32_t stage, uint32_t slot, uint64_t handle) {
    static const MlnTextureView zv;
    mlnCmdBindTexture(m->cb, stage, slot, NULL, &zv, false, (uint32_t)handle, NULL);
}

MSHIM(nvnCommandBufferBindTexture) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    cb_bind_tex_handle(m, (uint32_t)SH_A(1), (uint32_t)SH_A(2), SH_A(3));
}

MSHIM(nvnCommandBufferBindTexturesDeferred) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdBindTexturesDeferred(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3), SH_A(4));
}

MSHIM(nvnCommandBufferBindVertexBuffer) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdBindVertexBuffer(m->cb, (uint32_t)SH_A(1), SH_A(2), (uint32_t)SH_A(3), 0);
}

MSHIM(nvnCommandBufferBindVertexAttribState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *p = SH_AP(2);
    uint32_t n = (uint32_t)SH_A(1);
    if (!m || !p) return;
    if (n > MLN_MAX_VERTEX_ATTRIBS) n = MLN_MAX_VERTEX_ATTRIBS;
    MlnVertexAttribState a[MLN_MAX_VERTEX_ATTRIBS];
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = g32(p, (int)(i * 4));
        mlnVertexAttribStateDefaults(&a[i]);
        // legacy exec.c: off = a >> 13 on the uint32 word (19-bit unsigned); a signed shift turned a bit-31 offset
        // negative and the pipeline then got 4 GiB attribute offsets (b67)
        uint32_t off = w >> 13;
        mlnVertexAttribStateSetFormat(&a[i], w & 0xFFu, (uint64_t)off);
        mlnVertexAttribStateSetStreamIndex(&a[i], (w >> 8) & 0x1Fu);
    }
    if (vblog_on()) {
        static uint32_t lastw[16], lastn = 0xFFFFFFFFu, seq;
        uint32_t cur[16] = {0};
        for (uint32_t i = 0; i < n && i < 16; i++) cur[i] = g32(p, (int)(i * 4));
        bool chg = n != lastn;
        for (uint32_t i = 0; i < n && i < 16; i++) if (cur[i] != lastw[i]) chg = true;
        if (chg) {
            lastn = n;
            for (uint32_t i = 0; i < 16; i++) lastw[i] = cur[i];
            LOG("[mln] vblog#%u attrib n=%u %08x %08x %08x %08x\n", seq++, n,
                n > 0 ? cur[0] : 0, n > 1 ? cur[1] : 0, n > 2 ? cur[2] : 0, n > 3 ? cur[3] : 0);
        }
    }
    mlnCmdSetVertexAttribs(m->cb, n, a);
}

MSHIM(nvnCommandBufferBindVertexStreamState) {
    MshCmd *m = sh_cmd(SH_A(0));
    const uint8_t *p = SH_AP(2);
    uint32_t n = (uint32_t)SH_A(1);
    if (!m || !p) return;
    if (n > MLN_MAX_VERTEX_STREAMS) n = MLN_MAX_VERTEX_STREAMS;
    MlnVertexStreamState s[MLN_MAX_VERTEX_STREAMS];
    for (uint32_t i = 0; i < n; i++) {
        mlnVertexStreamStateDefaults(&s[i]);
        mlnVertexStreamStateSetStride(&s[i], g32(p, (int)(i * 8)));
        mlnVertexStreamStateSetDivisor(&s[i], g32(p, (int)(i * 8 + 4)));
    }
    if (vblog_on()) {
        static uint32_t lasts[16], lastsd[16], lastn = 0xFFFFFFFFu, seq;
        uint32_t cs[16] = {0}, cd[16] = {0};
        for (uint32_t i = 0; i < n && i < 16; i++) { cs[i] = g32(p, (int)(i * 8)); cd[i] = g32(p, (int)(i * 8 + 4)); }
        bool chg = n != lastn;
        for (uint32_t i = 0; i < n && i < 16; i++) if (cs[i] != lasts[i] || cd[i] != lastsd[i]) chg = true;
        if (chg) {
            lastn = n;
            for (uint32_t i = 0; i < 16; i++) { lasts[i] = cs[i]; lastsd[i] = cd[i]; }
            LOG("[mln] vblog#%u stream n=%u s0=%u/%u s1=%u/%u\n", seq++, n, cs[0], cd[0], n > 1 ? cs[1] : 0, n > 1 ? cd[1] : 0);
        }
    }
    mlnCmdSetVertexStreams(m->cb, n, s);
}

// Render targets: the guest record is { u64 tex[8]; u8 views[8][16]; u8 has_view[8]; u64 depth; u8 dview[16]; u8 has_dview; }
typedef struct MshRtRec {
    uint64_t tex[8];
    uint8_t views[8][16];
    uint8_t has_view[8];
    uint64_t depth;
    uint8_t dview[16];
    uint8_t has_dview;
} MshRtRec;

MSHIM(nvnCommandBufferSetRenderTargets) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    uint32_t n = (uint32_t)SH_A(1);
    const uint64_t *colors = (const uint64_t *)SH_AP(2);
    // b111: NVN's ABI (upstream cmdbuf.c:437): colors[] and views[] are arrays of POINTERS (const NVNtexture* const*,
    // const NVNtextureView* const*), depth is a pointer, depthView a pointer.  This shim read views as a flat array of
    // 16-byte structs, so every render-target view decoded as all-zero (setmask 0: no format / swizzle override) -
    // the display target's sRGB view (nvn 0x37 over the 0x25 image, legacy vk43) was lost: the whole title darker.
    const uint64_t *views = (const uint64_t *)SH_AP(3);
    uint64_t depth = SH_A(4);
    const uint8_t *dview = (const uint8_t *)SH_AP(5);
    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    if (n > MLN_MAX_COLOR_TARGETS) n = MLN_MAX_COLOR_TARGETS;
    rt.color_count = n;
    for (uint32_t i = 0; i < n; i++) {
        if (colors) rt.color[i] = tex_of(colors[i]);
        if (views && views[i] && rt.color[i]) {  // (a null view entry = default view: has_view stays 0)
            mlnTextureViewFromGuest(&rt.color_view[i], (const uint8_t *)(uintptr_t)views[i]);
            rt.color_has_view[i] = 1;
        }
    }
    if (depth) {
        rt.depth = tex_of(depth);
        if (rt.depth && dview) {
            mlnTextureViewFromGuest(&rt.depth_view, dview);
            rt.depth_has_view = 1;
        }
    }
    mlnCmdSetRenderTargets(m->cb, &rt);
}

MSHIM(nvnCommandBufferSetViewport) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdSetViewport(m->cb, (float)(int32_t)SH_A(1), (float)(int32_t)SH_A(2), (float)(int32_t)SH_A(3),
                      (float)(int32_t)SH_A(4), 0.0f, 1.0f);
}

MSHIM(nvnCommandBufferSetScissor) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdSetScissor(m->cb, (int32_t)SH_A(1), (int32_t)SH_A(2), (int32_t)SH_A(3), (int32_t)SH_A(4));
}

MSHIM(nvnCommandBufferSetDepthRange) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdSetDepthRange(m->cb, SH_F(0), SH_F(1));
}
MSHIM(nvnCommandBufferSetDepthBounds) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdSetDepthBounds(m->cb, SH_F(0), SH_F(1));
}
MSHIM(nvnCommandBufferSetBlendColor) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m && SH_AP(1)) mlnCmdSetBlendColor(m->cb, (const float *)SH_AP(1));
}
MSHIM(nvnCommandBufferSetStencilRef) { MshCmd *m = sh_cmd(SH_A(0)); if (m) mlnCmdSetStencilRef(m->cb, (uint32_t)SH_A(1)); }
MSHIM(nvnCommandBufferSetStencilMask) { MshCmd *m = sh_cmd(SH_A(0)); if (m) mlnCmdSetStencilMask(m->cb, (uint32_t)SH_A(1)); }
MSHIM(nvnCommandBufferSetStencilValueMask) { MshCmd *m = sh_cmd(SH_A(0)); if (m) mlnCmdSetStencilValueMask(m->cb, (uint32_t)SH_A(1)); }
MSHIM(nvnCommandBufferSetDepthClamp) { MshCmd *m = sh_cmd(SH_A(0)); if (m) mlnCmdSetDepthClamp(m->cb, SH_A(1) != 0); }
MSHIM(nvnCommandBufferSetRasterizerDiscard) { MshCmd *m = sh_cmd(SH_A(0)); if (m) mlnCmdSetRasterizerDiscard(m->cb, SH_A(1) != 0); }
MSHIM(nvnCommandBufferSetPolygonOffsetClamp) {
    MshCmd *m = sh_cmd(SH_A(0));
    // b203/b204: raw guest args (dedup by value, first 200 distinct) — compare the factor/units/clamp with what the NVN dump shows.
    float a0 = SH_F(0), a1 = SH_F(1), a2 = SH_F(2);
    static int po_n; static float po_last[3];
    if (po_n < 200 && (a0 != po_last[0] || a1 != po_last[1] || a2 != po_last[2])) {
        po_last[0] = a0; po_last[1] = a1; po_last[2] = a2; po_n++;
        LOG("[mln] poff#%d cb=%p raw f0=%.9g f1=%.9g f2=%.9g\n", po_n, (void *)(m ? m->cb : 0), (double)a0, (double)a1, (double)a2);
    }
    if (m) mlnCmdSetPolygonOffset(m->cb, a0, a1, a2);
}
MSHIM(nvnCommandBufferSetLineWidth) { MshCmd *m = sh_cmd(SH_A(0)); if (m) mlnCmdSetLineWidth(m->cb, SH_F(0)); }
MSHIM(nvnCommandBufferSetPointSize) { MshCmd *m = sh_cmd(SH_A(0)); if (m) mlnCmdSetPointSize(m->cb, SH_F(0)); }

MSHIM(nvnCommandBufferSetTexturePool) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    MlnDescPool *p = (MlnDescPool *)SH_HOSTP(SH_A(1));
    m->tpool = p;
    mlnCmdSetTexturePool(m->cb, p);
    if (!p) { static uint32_t nn; if (nn++ < 8) LOG("[mln-shim] SetTexturePool: guest=%llx -> NULL host pool\n", (unsigned long long)SH_A(1)); }
}
MSHIM(nvnCommandBufferSetSamplerPool) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    MlnDescPool *p = (MlnDescPool *)SH_HOSTP(SH_A(1));
    m->spool = p;
    mlnCmdSetSamplerPool(m->cb, p);
}

MSHIM(nvnCommandBufferSetShaderScratchMemory) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdSetScratchMemory(m->cb, SH_A(1), (uint32_t)SH_A(2));
}
MSHIM(nvnCommandBufferSetTiledCacheAction) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdSetTiledCache(m->cb, (uint32_t)SH_A(1), 0, 0);
}
MSHIM(nvnCommandBufferSetTiledCacheTileSize) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdSetTiledCache(m->cb, 0, (uint32_t)SH_A(1), (uint32_t)SH_A(2));
}

MSHIM(nvnCommandBufferReportCounter) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdReportCounterAt(m->cb, (uint32_t)SH_A(1), SH_A(2));
    nvn_probe_ev("mln.cmdrc", SH_A(1), SH_A(2), 0, 0);
}
MSHIM(nvnCommandBufferResetCounter) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdResetCounter(m->cb, (uint32_t)SH_A(1));
    nvn_probe_cnt("resetc");
    nvn_probe_ev("mln.resetc", SH_A(1), 0, 0, 0);
}

MSHIM(nvnCommandBufferUpdateUniformBuffer) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnLowerLock();  // b441: memcpy below mutates guest UBO bytes an in-flight lowering may be snapshotting
    mlnShimCmdLock();
    mlnCmdUpdateUniform(m->cb, SH_A(1) + SH_A(3), SH_AP(5), (uint32_t)SH_A(4));
    mlnShimCmdUnlock();
    mlnLowerUnlock();
}
MSHIM(nvnCommandBufferBarrier) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdBarrier(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3), (uint32_t)SH_A(4));
}

MSHIM(nvnCommandBufferClearColor) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdClearColor(m->cb, (uint32_t)SH_A(1), (const float *)SH_AP(2), (uint32_t)SH_A(3));
}
MSHIM(nvnCommandBufferClearDepthStencil) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    mlnCmdClearDepthStencil(m->cb, (uint32_t)SH_A(1), SH_F(0), (uint32_t)SH_A(2), (uint32_t)SH_A(3));
}
MSHIM(nvnCommandBufferClearTexture) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    MlnTexture *t = tex_of(SH_A(1));
    MlnTextureView v; memset(&v, 0, sizeof v);
    bool has_view = false;
    if (SH_A(2)) { mlnTextureViewFromGuest(&v, (const uint8_t *)SH_AP(2)); has_view = true; }
    uint32_t mask = (uint32_t)SH_A(5);
    if (!mask) mask = 0xF;
    mlnCmdClearTexture(m->cb, t, &v, has_view, (const int32_t *)SH_AP(3), (const float *)SH_AP(4), mask);
}
MSHIM(nvnCommandBufferCopyBufferToTexture) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (!m) return;
    MlnTexture *t = tex_of(SH_A(2));
    if (!t) return;
    MlnTextureView v; memset(&v, 0, sizeof v);
    bool has_view = false;
    if (SH_A(3)) { mlnTextureViewFromGuest(&v, (const uint8_t *)SH_AP(3)); has_view = true; }
    mlnCmdCopyBufferToTexture(m->cb, SH_A(1), t, &v, has_view, (const int32_t *)SH_AP(4));
}
MSHIM(nvnCommandBufferCopyTextureToBuffer) {
    // b290: autosave reads the save thumbnail back with this command.  The legacy NVN fallback crashed reading an MLN
    // command buffer as an NVN one; the thumbnail is cosmetic, so drop the readback safely instead of dying.
    static uint32_t nlog;
    if (nlog++ < 8) LOG("[mln] copy_texture_to_buffer: skipped (thumbnail readback) dst=%#llx\n", (unsigned long long)SH_A(4));
}
MSHIM(nvnCommandBufferCopyTextureToTexture) {
    static uint32_t nlog;
    if (nlog++ < 8) LOG("[mln] copy_texture_to_texture: skipped\n");
}
MSHIM(nvnCommandBufferCopyBufferToBuffer) {
    static uint32_t nlog;
    if (nlog++ < 8) LOG("[mln] copy_buffer_to_buffer: skipped\n");
}
MSHIM(nvnCommandBufferSetCopyRowStride) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdSetCopyRowStride(m->cb, SH_A(1));
}
MSHIM(nvnCommandBufferSetCopyImageStride) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdSetCopyImageStride(m->cb, SH_A(1));
}
MSHIM(nvnCommandBufferGetCopyRowStride) {
    MshCmd *m = sh_cmd(SH_A(0));
    SH_RET(m ? m->cb->copy_row_stride : 0);
}
MSHIM(nvnCommandBufferGetCopyImageStride) {
    MshCmd *m = sh_cmd(SH_A(0));
    SH_RET(m ? m->cb->copy_image_stride : 0);
}

MSHIM(nvnCommandBufferDispatchCompute) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdDispatch(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3));
    nvn_probe_cnt("cmddispatch");
}

// Draw ABI (as legacy records it, r->x[0..] after the cmd pointer):
//   DrawArraysInstanced:      x[0]=mode x[1]=first x[2]=count x[3]=baseInst x[4]=instances
//   DrawElements:             x[0]=mode x[1]=indexType x[2]=count x[3]=iaddr (+baseVertex=0, baseInst=0, instances=1)
//   DrawElementsBaseVertex:   ... x[4]=baseVertex (+baseInst=0, instances=1)
//   DrawElementsInstanced:    ... x[4]=baseVertex x[5]=baseInst x[6]=instances
MSHIM(nvnCommandBufferDrawArraysInstanced) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdDraw(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3), (uint32_t)SH_A(4), (uint32_t)SH_A(5));
    watch_draw_note(m, "DrawArraysInstanced", (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3), (uint32_t)SH_A(4), (uint32_t)SH_A(5));
}
MSHIM(nvnCommandBufferDrawElements) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdDrawIndexed(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), SH_A(4), (uint32_t)SH_A(3), 1, 0, 0);
    watch_draw_note(m, "DrawElements", (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3), 0, 1);
}
MSHIM(nvnCommandBufferDrawElementsBaseVertex) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdDrawIndexed(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), SH_A(4), (uint32_t)SH_A(3), 1, (int32_t)SH_A(5), 0);
    watch_draw_note(m, "DrawElementsBaseVertex", (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3), (uint32_t)SH_A(5), 1);
}
MSHIM(nvnCommandBufferDrawElementsInstanced) {
    MshCmd *m = sh_cmd(SH_A(0));
    if (m) mlnCmdDrawIndexed(m->cb, (uint32_t)SH_A(1), (uint32_t)SH_A(2), SH_A(4), (uint32_t)SH_A(3), (uint32_t)SH_A(7), (int32_t)SH_A(5), (uint32_t)SH_A(6));
    watch_draw_note(m, "DrawElementsInstanced", (uint32_t)SH_A(1), (uint32_t)SH_A(2), (uint32_t)SH_A(3), (uint32_t)SH_A(5), (uint32_t)SH_A(7));
}

// ================================================================ device: handle + proc address (3)

MSHIM(nvnDeviceGetTextureHandle) {
    SH_RET((SH_A(1) & 0xFFFFFull) | ((SH_A(2) & 0xFFFull) << 20));
}

MSHIM(nvnDeviceGetProcAddress) {
    const char *name = (const char *)SH_AP(1);
    SH_RET(name && *name ? hle_register(name, hle_lookup_impl(name)) : 0);
}

// ================================================================ table

static const struct { const char *name; HostFn fn; } kShimsMore[] = {
    // textures / views / pools (34)
    {"nvnTextureBuilderSetDevice", mshim_nvnTextureBuilderSetDevice},
    {"nvnTextureBuilderSetDefaults", mshim_nvnTextureBuilderSetDefaults},
    {"nvnTextureBuilderSetFlags", mshim_nvnTextureBuilderSetFlags},
    {"nvnTextureBuilderSetTarget", mshim_nvnTextureBuilderSetTarget},
    {"nvnTextureBuilderSetWidth", mshim_nvnTextureBuilderSetWidth},
    {"nvnTextureBuilderSetHeight", mshim_nvnTextureBuilderSetHeight},
    {"nvnTextureBuilderSetDepth", mshim_nvnTextureBuilderSetDepth},
    {"nvnTextureBuilderSetSize2D", mshim_nvnTextureBuilderSetSize2D},
    {"nvnTextureBuilderSetLevels", mshim_nvnTextureBuilderSetLevels},
    {"nvnTextureBuilderSetFormat", mshim_nvnTextureBuilderSetFormat},
    {"nvnTextureBuilderSetSamples", mshim_nvnTextureBuilderSetSamples},
    {"nvnTextureBuilderSetSwizzle", mshim_nvnTextureBuilderSetSwizzle},
    {"nvnTextureBuilderSetDepthStencilMode", mshim_nvnTextureBuilderSetDepthStencilMode},
    {"nvnTextureBuilderSetStride", mshim_nvnTextureBuilderSetStride},
    {"nvnTextureBuilderSetStorage", mshim_nvnTextureBuilderSetStorage},
    {"nvnTextureBuilderSetPackagedTextureLayout", mshim_nvnTextureBuilderSetPackagedTextureLayout},
    {"nvnTextureBuilderGetStorageSize", mshim_nvnTextureBuilderGetStorageSize},
    {"nvnTextureBuilderGetStorageAlignment", mshim_nvnTextureBuilderGetStorageAlignment},
    {"nvnTextureBuilderGetStorageClass", mshim_nvnTextureBuilderGetStorageClass},
    {"nvnTextureInitialize", mshim_nvnTextureInitialize},
    {"nvnTextureFinalize", mshim_nvnTextureFinalize},
    {"nvnTextureGetFlags", mshim_nvnTextureGetFlags},
    {"nvnTextureGetZCullStorageSize", mshim_nvnTextureGetZCullStorageSize},
    {"nvnTextureFlushTexels", mshim_nvnTextureFlushTexels},
    {"nvnTextureWriteTexels", mshim_nvnTextureWriteTexels},
    {"nvnTextureCompare", mshim_nvnTextureCompare},
    {"nvnTextureViewSetDefaults", mshim_nvnTextureViewSetDefaults},
    {"nvnTextureViewSetLevels", mshim_nvnTextureViewSetLevels},
    {"nvnTextureViewSetLayers", mshim_nvnTextureViewSetLayers},
    {"nvnTextureViewSetFormat", mshim_nvnTextureViewSetFormat},
    {"nvnTextureViewSetSwizzle", mshim_nvnTextureViewSetSwizzle},
    {"nvnTextureViewSetDepthStencilMode", mshim_nvnTextureViewSetDepthStencilMode},
    {"nvnTextureViewSetTarget", mshim_nvnTextureViewSetTarget},
    {"nvnTexturePoolInitialize", mshim_nvnTexturePoolInitialize},
    {"nvnTexturePoolRegisterTexture", mshim_nvnTexturePoolRegisterTexture},
    // samplers (16)
    {"nvnSamplerBuilderSetDevice", mshim_nvnSamplerBuilderSetDevice},
    {"nvnSamplerBuilderSetDefaults", mshim_nvnSamplerBuilderSetDefaults},
    {"nvnSamplerBuilderSetMinMagFilter", mshim_nvnSamplerBuilderSetMinMagFilter},
    {"nvnSamplerBuilderSetWrapMode", mshim_nvnSamplerBuilderSetWrapMode},
    {"nvnSamplerBuilderSetLodClamp", mshim_nvnSamplerBuilderSetLodClamp},
    {"nvnSamplerBuilderSetLodBias", mshim_nvnSamplerBuilderSetLodBias},
    {"nvnSamplerBuilderSetCompare", mshim_nvnSamplerBuilderSetCompare},
    {"nvnSamplerBuilderSetBorderColor", mshim_nvnSamplerBuilderSetBorderColor},
    {"nvnSamplerBuilderSetMaxAnisotropy", mshim_nvnSamplerBuilderSetMaxAnisotropy},
    {"nvnSamplerBuilderSetReductionFilter", mshim_nvnSamplerBuilderSetReductionFilter},
    {"nvnSamplerInitialize", mshim_nvnSamplerInitialize},
    {"nvnSamplerFinalize", mshim_nvnSamplerFinalize},
    {"nvnSamplerSetDebugLabel", mshim_nvnSamplerSetDebugLabel},
    {"nvnSamplerCompare", mshim_nvnSamplerCompare},
    {"nvnSamplerPoolInitialize", mshim_nvnSamplerPoolInitialize},
    {"nvnSamplerPoolRegisterSampler", mshim_nvnSamplerPoolRegisterSampler},
    // programs (4)
    {"nvnProgramInitialize", mshim_nvnProgramInitialize},
    {"nvnProgramFinalize", mshim_nvnProgramFinalize},
    {"nvnProgramSetShaders", mshim_nvnProgramSetShaders},
    {"nvnProgramSetShadersExt", mshim_nvnProgramSetShadersExt},
    // command buffer recording (56)
    {"nvnCommandBufferInitialize", mshim_nvnCommandBufferInitialize},
    {"nvnCommandBufferFinalize", mshim_nvnCommandBufferFinalize},
    {"nvnCommandBufferAddCommandMemory", mshim_nvnCommandBufferAddCommandMemory},
    {"nvnCommandBufferAddControlMemory", mshim_nvnCommandBufferAddControlMemory},
    {"nvnCommandBufferBeginRecording", mshim_nvnCommandBufferBeginRecording},
    {"nvnCommandBufferEndRecording", mshim_nvnCommandBufferEndRecording},
    {"nvnCommandBufferGetCommandMemoryUsed", mshim_nvnCommandBufferGetCommandMemoryUsed},
    {"nvnCommandBufferGetControlMemoryUsed", mshim_nvnCommandBufferGetControlMemoryUsed},
    {"nvnCommandBufferSetMemoryCallback", mshim_nvnCommandBufferSetMemoryCallback},
    {"nvnCommandBufferSetMemoryCallbackData", mshim_nvnCommandBufferSetMemoryCallbackData},
    {"nvnCommandBufferCallCommands", mshim_nvnCommandBufferCallCommands},
    {"nvnCommandBufferBindBlendState", mshim_nvnCommandBufferBindBlendState},
    {"nvnCommandBufferBindColorState", mshim_nvnCommandBufferBindColorState},
    {"nvnCommandBufferBindChannelMaskState", mshim_nvnCommandBufferBindChannelMaskState},
    {"nvnCommandBufferBindDepthStencilState", mshim_nvnCommandBufferBindDepthStencilState},
    {"nvnCommandBufferBindPolygonState", mshim_nvnCommandBufferBindPolygonState},
    {"nvnCommandBufferBindMultisampleState", mshim_nvnCommandBufferBindMultisampleState},
    {"nvnCommandBufferBindProgram", mshim_nvnCommandBufferBindProgram},
    {"nvnCommandBufferBindUniformBuffer", mshim_nvnCommandBufferBindUniformBuffer},
    {"nvnCommandBufferBindStorageBuffer", mshim_nvnCommandBufferBindStorageBuffer},
    {"nvnCommandBufferBindTexture", mshim_nvnCommandBufferBindTexture},
    {"nvnCommandBufferBindTexturesDeferred", mshim_nvnCommandBufferBindTexturesDeferred},
    {"nvnCommandBufferBindVertexBuffer", mshim_nvnCommandBufferBindVertexBuffer},
    {"nvnCommandBufferBindVertexAttribState", mshim_nvnCommandBufferBindVertexAttribState},
    {"nvnCommandBufferBindVertexStreamState", mshim_nvnCommandBufferBindVertexStreamState},
    {"nvnCommandBufferSetRenderTargets", mshim_nvnCommandBufferSetRenderTargets},
    {"nvnCommandBufferSetViewport", mshim_nvnCommandBufferSetViewport},
    {"nvnCommandBufferSetScissor", mshim_nvnCommandBufferSetScissor},
    {"nvnCommandBufferSetDepthRange", mshim_nvnCommandBufferSetDepthRange},
    {"nvnCommandBufferSetDepthBounds", mshim_nvnCommandBufferSetDepthBounds},
    {"nvnCommandBufferSetBlendColor", mshim_nvnCommandBufferSetBlendColor},
    {"nvnCommandBufferSetStencilRef", mshim_nvnCommandBufferSetStencilRef},
    {"nvnCommandBufferSetStencilMask", mshim_nvnCommandBufferSetStencilMask},
    {"nvnCommandBufferSetStencilValueMask", mshim_nvnCommandBufferSetStencilValueMask},
    {"nvnCommandBufferSetDepthClamp", mshim_nvnCommandBufferSetDepthClamp},
    {"nvnCommandBufferSetRasterizerDiscard", mshim_nvnCommandBufferSetRasterizerDiscard},
    {"nvnCommandBufferSetPolygonOffsetClamp", mshim_nvnCommandBufferSetPolygonOffsetClamp},
    {"nvnCommandBufferSetLineWidth", mshim_nvnCommandBufferSetLineWidth},
    {"nvnCommandBufferSetPointSize", mshim_nvnCommandBufferSetPointSize},
    {"nvnCommandBufferSetTexturePool", mshim_nvnCommandBufferSetTexturePool},
    {"nvnCommandBufferSetSamplerPool", mshim_nvnCommandBufferSetSamplerPool},
    {"nvnCommandBufferSetShaderScratchMemory", mshim_nvnCommandBufferSetShaderScratchMemory},
    {"nvnCommandBufferSetTiledCacheAction", mshim_nvnCommandBufferSetTiledCacheAction},
    {"nvnCommandBufferSetTiledCacheTileSize", mshim_nvnCommandBufferSetTiledCacheTileSize},
    {"nvnCommandBufferReportCounter", mshim_nvnCommandBufferReportCounter},
    {"nvnCommandBufferResetCounter", mshim_nvnCommandBufferResetCounter},
    {"nvnCommandBufferUpdateUniformBuffer", mshim_nvnCommandBufferUpdateUniformBuffer},
    {"nvnCommandBufferBarrier", mshim_nvnCommandBufferBarrier},
    {"nvnCommandBufferClearColor", mshim_nvnCommandBufferClearColor},
    {"nvnCommandBufferClearDepthStencil", mshim_nvnCommandBufferClearDepthStencil},
    {"nvnCommandBufferClearTexture", mshim_nvnCommandBufferClearTexture},
    {"nvnCommandBufferCopyBufferToTexture", mshim_nvnCommandBufferCopyBufferToTexture},
    {"nvnCommandBufferCopyTextureToBuffer", mshim_nvnCommandBufferCopyTextureToBuffer},
    {"nvnCommandBufferCopyTextureToTexture", mshim_nvnCommandBufferCopyTextureToTexture},
    {"nvnCommandBufferCopyBufferToBuffer", mshim_nvnCommandBufferCopyBufferToBuffer},
    {"nvnCommandBufferSetCopyRowStride", mshim_nvnCommandBufferSetCopyRowStride},
    {"nvnCommandBufferSetCopyImageStride", mshim_nvnCommandBufferSetCopyImageStride},
    {"nvnCommandBufferGetCopyRowStride", mshim_nvnCommandBufferGetCopyRowStride},
    {"nvnCommandBufferGetCopyImageStride", mshim_nvnCommandBufferGetCopyImageStride},
    {"nvnCommandBufferDispatchCompute", mshim_nvnCommandBufferDispatchCompute},
    {"nvnCommandBufferDrawArraysInstanced", mshim_nvnCommandBufferDrawArraysInstanced},
    {"nvnCommandBufferDrawElements", mshim_nvnCommandBufferDrawElements},
    {"nvnCommandBufferDrawElementsBaseVertex", mshim_nvnCommandBufferDrawElementsBaseVertex},
    {"nvnCommandBufferDrawElementsInstanced", mshim_nvnCommandBufferDrawElementsInstanced},
    // device (3)
    {"nvnDeviceGetTextureHandle", mshim_nvnDeviceGetTextureHandle},
    {"nvnDeviceGetProcAddress", mshim_nvnDeviceGetProcAddress},
};

int mln_shim_more_count(void) { return (int)(sizeof kShimsMore / sizeof kShimsMore[0]); }

HostFn mln_shim_more_lookup(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof kShimsMore / sizeof kShimsMore[0]; i++)
        if (strcmp(kShimsMore[i].name, name) == 0) return kShimsMore[i].fn;
    return NULL;
}
// exported query for the emission layer (mln_vk.c): guest texture handle -> MLN texture (NULL if not an MLN texture)
MlnTexture *mlnShimTextureOf(uint64_t guest) { return tex_of(guest); }

