// MLN ABI shims, slice 1: the small state objects (M1 inventory: 31 of the 196 symbols, 18.7% of steady-state calls).
//
// These guest objects are plain POD state blocks owned by the game (same calling convention as NVN's C ABI):
// the shim reads/writes the packed guest bytes exactly where the ABI says; the *meaning* of the values is
// translated when the command buffer records a bind into MLN state values (mlnCmdSet*State in mln_cmd.c).
#include "mln_shim.h"
#include <unistd.h>
#include "mln_vk.h"
#include "../vulkan/nvn_probe.h"  // (LARECOMP_PROBE=1: game-visible event probe, shared with the NVN path)
MlnCmdBuffer *mlnShimResolveCmd(uint64_t h);  // (mln_shim_more.c)
void mlnShimCmdLock(void);                     // (mln_shim_more.c, b119)
void mlnShimCmdUnlock(void);
uint64_t mlnShimWindowTexture(uint64_t win_guest, int idx);  // (defined below)

#include <stdlib.h>
#include <string.h>

// Host-call context accessors (same layout the HLE layer uses: c->x[0] is the return slot, c->x[1..] args).
#define SH_A(i) (c->x[(i)])
#define SH_AP(i) ((void *)(uintptr_t)c->x[(i)])
#define SH_RET(v) (c->x[0] = (uint64_t)(v))

extern int g_mln_trace_fast;
#define MSHIM(name) static void mshim_##name##_impl(Cpu *c); static void mshim_##name(Cpu *c) { if (g_mln_trace_fast) mln_trace_note(#name, c); mshim_##name##_impl(c); if (g_mln_trace_fast && c->x[0] == 0) mln_trace_zero_ret(#name, c); } static void mshim_##name##_impl(Cpu *c)

// ---- BlendState (8 bytes): [0]=target [1]=srcC [2]=dstC [3]=srcA [4]=dstA [5]=eqC [6]=eqA [7]=advanced
MSHIM(nvnBlendStateSetDefaults) {
    uint8_t *b = SH_AP(0);
    b[0] = 0; b[1] = 2; b[2] = 1; b[3] = 2; b[4] = 1; b[5] = 1; b[6] = 1; b[7] = 0;
}
MSHIM(nvnBlendStateSetBlendTarget) { *(uint8_t *)SH_AP(0) = (uint8_t)SH_A(1); }
MSHIM(nvnBlendStateSetBlendFunc) {
    uint8_t *b = SH_AP(0);
    b[1] = (uint8_t)SH_A(1); b[2] = (uint8_t)SH_A(2); b[3] = (uint8_t)SH_A(3); b[4] = (uint8_t)SH_A(4);
}
MSHIM(nvnBlendStateSetBlendEquation) {
    uint8_t *b = SH_AP(0);
    b[5] = (uint8_t)SH_A(1); b[6] = (uint8_t)SH_A(2);
}

// ---- ChannelMaskState (4 bytes): 4 bits per target
MSHIM(nvnChannelMaskStateSetDefaults) { *(uint32_t *)SH_AP(0) = 0xFFFFFFFFu; }
MSHIM(nvnChannelMaskStateSetChannelMask) {
    int t = (int)SH_A(1);
    uint32_t m = (SH_A(2) ? 1u : 0u) | (SH_A(3) ? 2u : 0u) | (SH_A(4) ? 4u : 0u) | (SH_A(5) ? 8u : 0u);
    uint32_t *p = (uint32_t *)SH_AP(0);
    *p = (*p & ~(0xFu << (t * 4))) | (m << (t * 4));
}

// ---- ColorState (4 bytes): [0]=blend enable mask [1]=logic op [2]=alpha test
MSHIM(nvnColorStateSetDefaults) {
    uint8_t *s = SH_AP(0);
    s[0] = 0; s[1] = 3; s[2] = 8;
}
MSHIM(nvnColorStateSetBlendEnable) {
    uint8_t *s = SH_AP(0);
    uint8_t bit = (uint8_t)(1u << SH_A(1));
    s[0] = SH_A(2) ? (uint8_t)(s[0] | bit) : (uint8_t)(s[0] & ~bit);
}
MSHIM(nvnColorStateSetLogicOp) { ((uint8_t *)SH_AP(0))[1] = (uint8_t)SH_A(1); }

// ---- DepthStencilState (8 bytes): [0]depthTest [1]depthWrite [2]depthFunc [3]stencilTest
//      [4]frontFunc|backFunc<<4 [5..7]front/back stencil ops in 4-bit fields
MSHIM(nvnDepthStencilStateSetDefaults) {
    uint8_t *d = SH_AP(0);
    d[0] = 0; d[1] = 1; d[2] = 2; d[3] = 0; d[4] = 0x88; d[5] = 0x11; d[6] = 0x11; d[7] = 0x11;
}
MSHIM(nvnDepthStencilStateSetDepthTestEnable) { ((uint8_t *)SH_AP(0))[0] = (uint8_t)SH_A(1); }
MSHIM(nvnDepthStencilStateSetDepthWriteEnable) { ((uint8_t *)SH_AP(0))[1] = (uint8_t)SH_A(1); }
MSHIM(nvnDepthStencilStateSetDepthFunc) { ((uint8_t *)SH_AP(0))[2] = (uint8_t)SH_A(1); }
MSHIM(nvnDepthStencilStateSetStencilTestEnable) { ((uint8_t *)SH_AP(0))[3] = (uint8_t)SH_A(1); }
MSHIM(nvnDepthStencilStateSetStencilFunc) {
    uint8_t *d = SH_AP(0);
    int face = (int)SH_A(1);
    if (face & 1) d[4] = (uint8_t)((d[4] & 0xF0) | (SH_A(2) & 0xF));
    if (face & 2) d[4] = (uint8_t)((d[4] & 0x0F) | ((SH_A(2) & 0xF) << 4));
}
MSHIM(nvnDepthStencilStateSetStencilOp) {
    uint8_t *d = SH_AP(0);
    int face = (int)SH_A(1);
    uint32_t ops = (uint32_t)((SH_A(2) & 0xF) | (SH_A(3) & 0xF) << 4 | (SH_A(4) & 0xF) << 8);
    uint32_t packed = (uint32_t)(d[5] | d[6] << 8 | d[7] << 16);
    if (face & 1) packed = (packed & ~0xFFFu) | ops;
    if (face & 2) packed = (packed & 0xFFFu) | (ops << 12);
    d[5] = (uint8_t)packed; d[6] = (uint8_t)(packed >> 8); d[7] = (uint8_t)(packed >> 16);
}

// ---- MultisampleState (0x18 bytes): [0]enable @4 samples @8 rasterSamples @0xC a2c @0xD a2cDither @0xE cov2color @0xF out
MSHIM(nvnMultisampleStateSetDefaults) {
    uint8_t *m = SH_AP(0);
    memset(m, 0, 0x18);
    m[0] = 1; m[0xD] = 1;
}
MSHIM(nvnMultisampleStateSetMultisampleEnable) { ((uint8_t *)SH_AP(0))[0] = (uint8_t)SH_A(1); }
MSHIM(nvnMultisampleStateSetSamples) { *(uint32_t *)((uint8_t *)SH_AP(0) + 4) = (uint32_t)SH_A(1); }
MSHIM(nvnMultisampleStateSetAlphaToCoverageEnable) { ((uint8_t *)SH_AP(0))[0xC] = (uint8_t)SH_A(1); }

// ---- PolygonState (4 bytes): [0]cull [1]frontFace [2]mode [3]offsetEnables
MSHIM(nvnPolygonStateSetDefaults) {
    uint8_t *p = SH_AP(0);
    p[0] = 0; p[1] = 1; p[2] = 2; p[3] = 0;
}
MSHIM(nvnPolygonStateSetCullFace) { ((uint8_t *)SH_AP(0))[0] = (uint8_t)SH_A(1); }
MSHIM(nvnPolygonStateSetFrontFace) { ((uint8_t *)SH_AP(0))[1] = (uint8_t)SH_A(1); }
MSHIM(nvnPolygonStateSetPolygonMode) { ((uint8_t *)SH_AP(0))[2] = (uint8_t)SH_A(1); }
MSHIM(nvnPolygonStateSetPolygonOffsetEnables) { ((uint8_t *)SH_AP(0))[3] = (uint8_t)SH_A(1); }

// ---- VertexAttribState (4 bytes): bits 0-7 format, bits 8-12 stream, relative offset from bit 13
MSHIM(nvnVertexAttribStateSetDefaults) { *(uint32_t *)SH_AP(0) = 0; }
MSHIM(nvnVertexAttribStateSetFormat) {
    uint32_t *p = (uint32_t *)SH_AP(0);
    *p = (*p & 0x1F00u) | (uint32_t)(SH_A(1) & 0xFF) | (uint32_t)((uint64_t)SH_A(2) << 13);
}
MSHIM(nvnVertexAttribStateSetStreamIndex) {
    uint32_t *p = (uint32_t *)SH_AP(0);
    *p = (*p & ~0x1F00u) | (uint32_t)((SH_A(1) & 0x1Fu) << 8);
}

// ---- VertexStreamState (8 bytes): [0]stride [4]divisor
MSHIM(nvnVertexStreamStateSetDefaults) { *(uint64_t *)SH_AP(0) = 0; }
MSHIM(nvnVertexStreamStateSetStride) { *(uint32_t *)SH_AP(0) = (uint32_t)SH_A(1); }
MSHIM(nvnVertexStreamStateSetDivisor) { *(uint32_t *)((uint8_t *)SH_AP(0) + 4) = (uint32_t)SH_A(1); }

// ====================================================================================================================
// Slice 2: device / queue / window / sync / memory pool / buffer (M1 groups: 9 + 18 symbols; the object builders are
// pure guest-struct setters -- the packed NVN builder bytes stay the game's, MLN host objects only take the values).
// ====================================================================================================================

static inline uint32_t sh_rd32(const void *p, size_t off) { uint32_t v; memcpy(&v, (const uint8_t *)p + off, 4); return v; }
static inline uint64_t sh_rd64(const void *p, size_t off) { uint64_t v; memcpy(&v, (const uint8_t *)p + off, 8); return v; }
static inline void sh_wr32(void *p, size_t off, uint32_t v) { memcpy((uint8_t *)p + off, &v, 4); }
static inline void sh_wr64(void *p, size_t off, uint64_t v) { memcpy((uint8_t *)p + off, &v, 8); }
static inline void sh_wrptr(void *p, size_t off, const void *v) { uint64_t x = (uint64_t)(uintptr_t)v; memcpy((uint8_t *)p + off, &x, 8); }
static inline void *sh_rdptr(const void *p, size_t off) { return (void *)(uintptr_t)sh_rd64(p, off); }
#define SH_HOST(guest) (*(void **)(uintptr_t)(guest))

// ---- device ----
static MlnDevice *g_mln_dev;
static uint32_t g_mln_window_origin;
static uint32_t g_mln_depth_mode;

MSHIM(nvnDeviceBuilderSetDefaults) { sh_wr32(SH_AP(0), 0, 0); }
MSHIM(nvnDeviceBuilderSetFlags) { sh_wr32(SH_AP(0), 0, (uint32_t)SH_A(1)); }
MSHIM(nvnDeviceInitialize) {
    if (!g_mln_dev) g_mln_dev = (MlnDevice *)calloc(1, sizeof(MlnDevice));
    if (g_mln_dev) mlnDeviceInit(g_mln_dev, g_mln_dev->flags);
    if (SH_A(0)) SH_HOST(SH_A(0)) = g_mln_dev;
    SH_RET(1);
}
// NVN 55.15 device info table (same answers the SDK 55.15 driver gives; BOTW 1.8.2 requires >= 55.15).
static uint32_t sh_device_integer_v55(uint32_t which) {
    static const uint32_t v[] = {
        [0] = 55, [1] = 15,
        [2] = 14, [3] = 0x10000, [4] = 0x100, [5] = 8, [6] = 0x10, [7] = 4, [8] = 0x10, [9] = 0x20,
        [10] = 0x10, [11] = 4, [12] = 4, [13] = 4, [14] = 0x10, [15] = 0x20, [16] = 0x20,
        [17] = 0x100, [18] = 0x100, [19] = 4, [20] = 8, [21] = 0x200, [22] = 0x100,
        [23] = 256, [24] = 256, [25] = 0x1000, [26] = 0x20000, [27] = 0x10, [28] = 0x600, [29] = 0x400,
        [30] = 0x40, [31] = 0x600, [32] = 0xffff, [33] = 0xffff, [34] = 0xffff, [35] = 8, [36] = 0x100000,
        [37] = 0x1000, [38] = 0x10, [39] = 0x1000, [40] = 1, [41] = 1, [42] = 1, [43] = 0x40000, [44] = 0xf,
        [45] = 0x800, [46] = 1, [47] = 1, [48] = 0x10, [49] = 5, [50] = 1, [51] = 8, [52] = 8, [53] = 4,
        [54] = 0x20, [55] = 256, [56] = 0x20, [57] = 0x80, [58] = 0x1000, [59] = 1, [60] = 4, [61] = 16384,
        [62] = 0x8000000, [63] = 2048, [64] = 16384, [65] = 16384, [66] = 1, [67] = 1, [68] = 1, [69] = 1,
        [70] = 5, [71] = 1, [72] = 1, [73] = 1, [74] = 1, [75] = 1, [76] = 1, [77] = 0x10, [78] = 0x400,
        [79] = 0x20, [80] = 0x1000, [81] = 0x10000, [82] = 0x10000, [83] = 0x100, [84] = 0x4000, [85] = 0x40000,
        [86] = 0x1000, [87] = 1, [88] = 4, [89] = 2, [90] = 0, [91] = 0x1000, [92] = 0x4000, [93] = 0x1000,
        [94] = 0x80, [95] = 0x20, [96] = 0xffff, [97] = 1, [98] = 0x20, [99] = 0x100, [100] = 0x10,
        [101] = 0xffff, [102] = 0xffff, [103] = 0x100, [104] = 0x3fff,
    };
    return which < sizeof v / sizeof *v ? v[which] : 0;
}
MSHIM(nvnDeviceGetInteger) {
    void *out = SH_AP(2);
    if (out) sh_wr32(out, 0, sh_device_integer_v55((uint32_t)SH_A(1)));
}
MSHIM(nvnDeviceGetTimestampInNanoseconds) {  // Switch GPU ticks: 614.4 MHz -> ns
    uint64_t ticks = SH_A(1) ? sh_rd64(SH_AP(1), 8) : 0;
    nvn_probe_cnt("ts");
    nvn_probe_ev("mln.ts", ticks, 0, 0, 0);
    SH_RET((ticks / 384) * 625 + ((ticks % 384) * 625) / 384);
}
MSHIM(nvnDeviceSetWindowOriginMode) {
    g_mln_window_origin = (uint32_t)SH_A(1);
    LOG("[mln] window origin mode %u\n", g_mln_window_origin);
}
MSHIM(nvnDeviceSetDepthMode) { g_mln_depth_mode = (uint32_t)SH_A(1); LOG("[mln] depth mode %u\n", g_mln_depth_mode); }
MSHIM(nvnDeviceRegisterFastClearColor) { SH_RET(1); }
uint32_t mlnShimWindowOrigin(void) { return g_mln_window_origin; }
uint32_t mlnShimDepthMode(void) { return g_mln_depth_mode; }

// ---- queue ----
typedef struct MlnQueueObj {
    void *device;
    uint32_t flags, cmd_size, compute_size, ctrl_size, flush_threshold, priority;
    uint64_t mem, mem_size;
} MlnQueueObj;

MSHIM(nvnQueueBuilderSetDefaults) {
    void *b = SH_AP(0);
    memset(b, 0, 0x30);
    sh_wr32(b, 0x0C, 0x10000); sh_wr32(b, 0x10, 0x40000); sh_wr32(b, 0x14, 0x4000); sh_wr32(b, 0x28, 0x8000); sh_wr32(b, 0x2C, 1);
}
MSHIM(nvnQueueBuilderSetDevice) { sh_wrptr(SH_AP(0), 0, SH_AP(1)); }
MSHIM(nvnQueueBuilderSetFlags) { sh_wr32(SH_AP(0), 8, (uint32_t)SH_A(1)); }
MSHIM(nvnQueueBuilderSetCommandMemorySize) { sh_wr32(SH_AP(0), 0x0C, (uint32_t)SH_A(1)); }
MSHIM(nvnQueueBuilderSetComputeMemorySize) { sh_wr32(SH_AP(0), 0x10, (uint32_t)SH_A(1)); }
MSHIM(nvnQueueBuilderSetControlMemorySize) { sh_wr32(SH_AP(0), 0x14, (uint32_t)SH_A(1)); }
MSHIM(nvnQueueBuilderSetQueueMemory) { sh_wr64(SH_AP(0), 0x18, SH_A(1)); sh_wr64(SH_AP(0), 0x20, SH_A(2)); }
MSHIM(nvnQueueBuilderGetQueueMemorySize) { SH_RET(sh_rd64(SH_AP(0), 0x20)); }
MSHIM(nvnQueueInitialize) {
    MlnQueueObj *q = (MlnQueueObj *)calloc(1, sizeof *q);
    if (q && SH_A(1)) {
        const void *b = SH_AP(1);
        q->device = sh_rdptr(b, 0); q->flags = sh_rd32(b, 8);
        q->cmd_size = sh_rd32(b, 0x0C); q->compute_size = sh_rd32(b, 0x10); q->ctrl_size = sh_rd32(b, 0x14);
        q->mem = sh_rd64(b, 0x18); q->mem_size = sh_rd64(b, 0x20);
        q->flush_threshold = sh_rd32(b, 0x28); q->priority = sh_rd32(b, 0x2C);
    }
    if (SH_A(0)) SH_HOST(SH_A(0)) = q;
    SH_RET(1);
}
static pthread_mutex_t g_lower_mu = PTHREAD_MUTEX_INITIALIZER;
void mlnLowerLock(void) { pthread_mutex_lock(&g_lower_mu); }
void mlnLowerUnlock(void) { pthread_mutex_unlock(&g_lower_mu); }
static int mln_nolower(void) {  // b47/b48 experiment flags: split Vulkan lowering (submit) from present on the crash A path
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_NOLOWER"); v = e && *e && strcmp(e, "0") != 0; }
    return v;
}
static int mln_nopresent(void) {  // b48: skip only the MLN present (loading overlay stays up when this is set alone)
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_NOPRESENT"); v = e && *e && strcmp(e, "0") != 0; }
    return v;
}
MSHIM(nvnQueueSubmitCommands) {
    // M2-c: walk the submitted MLN command buffers through the lowering (inert until LARECOMP_MLN_VK=1 and the submit
    // path is switched over; the legacy backend owns the real queue meanwhile).
    const char *vke = getenv("LARECOMP_MLN_VK");
    if (!vke || !*vke || strcmp(vke, "0") == 0) return;
    if (mln_nolower()) return;
    nvn_probe_cnt("submit");
    mlnShimCmdLock();  // b119: hold off the recording threads while the frozen lists are walked (they evict ring slots)
    uint32_t n = (uint32_t)SH_A(1);
    const uint64_t *h = (const uint64_t *)SH_AP(2);
    if (!h) { mlnShimCmdUnlock(); return; }
    {
        static int clog = -1;
        if (clog < 0) { const char *e = getenv("LARECOMP_MLN_CMDLOG"); clog = e && *e && strcmp(e, "0") != 0; }
        if (clog) {
            for (uint32_t i = 0; i < n; i++) {
                MlnCmdBuffer *cb = mlnShimResolveCmd(h[i]);
                LOG("[mln] clog qsub n=%u [%u] h=0x%llx cb=%p ops=%u draws=%u\n", (unsigned)n, (unsigned)i,
                    (unsigned long long)h[i], (void *)cb, cb ? (unsigned)cb->op_count : 0u, cb ? (unsigned)cb->draw_count : 0u);
            }
        }
    } 
    // b371: pin the resolved frozen lists, drop the recording lock while lowering so other guest threads can keep
    // recording (they used to block in EndRecording/CallCommands for the whole 30ms lower), and serialize only the
    // Vulkan lowering/submit itself.
    static int unlock_lower = -1;
    if (unlock_lower < 0) {
        const char *e = getenv("LARECOMP_MLN_UNLOCKLOWER");
        unlock_lower = (!e || !*e) ? 1 : atoi(e) != 0;
    }
    if (!unlock_lower || n > 256) {
        if (n > 256) {
            for (uint32_t i = 0; i < n; i++) {
                MlnCmdBuffer *cb = mlnShimResolveCmd(h[i]);
                if (cb) mlnVkLower(cb);
            }
            mlnVkSubmitFrame();
            mlnShimCmdUnlock();
            return;
        }
        MlnCmdBuffer *cbs[256];
        uint32_t nc = 0;
        for (uint32_t i = 0; i < n; i++) {
            MlnCmdBuffer *cb = mlnShimResolveCmd(h[i]);
            if (cb) cbs[nc++] = cb;
        }
        mlnVkSubmitFrameCBs(cbs, nc);
        mlnShimCmdUnlock();
        return;
    }
    {
        MlnCmdBuffer *cbs[256];
        uint8_t pinned[256];
        uint32_t nc = 0;
        extern void mlnCmdBufferRetain(MlnCmdBuffer *);
        extern void mlnCmdBufferRelease(MlnCmdBuffer *);
        for (uint32_t i = 0; i < n; i++) {
            MlnCmdBuffer *cb = mlnShimResolveCmd(h[i]);
            if (!cb || cb->op_count == 0) continue;
            pinned[nc] = 0;
            if (cb->refs > 0) { mlnCmdBufferRetain(cb); pinned[nc] = 1; }
            cbs[nc++] = cb;
        }
        mlnShimCmdUnlock();
        {
            mlnLowerLock();
            mlnVkSubmitFrameCBs(cbs, nc);
            mlnLowerUnlock();
        }
        if (nc) {
            mlnShimCmdLock();
            for (uint32_t i = 0; i < nc; i++) if (pinned[i]) mlnCmdBufferRelease(cbs[i]);
            mlnShimCmdUnlock();
        }
    }
}
MSHIM(nvnQueueFlush) { (void)c; nvn_probe_cnt("flush"); }
static uint64_t g_mln_sync_seq;
static MlnSync *sh_sync_of(uint64_t guest) {
    if (!guest) return NULL;
    MlnSync *s = (MlnSync *)SH_HOST(guest);
    if (!s) { s = (MlnSync *)calloc(1, sizeof *s); SH_HOST(guest) = s; }
    return s;
}
MSHIM(nvnQueueFenceSync) {
    MlnSync *s = sh_sync_of(SH_A(1));
    if (s) { s->signaled = true; s->seq = ++g_mln_sync_seq; }
    nvn_probe_cnt("fence");
    nvn_probe_ev("mln.fence", SH_A(1), s ? s->seq : 0, 0, 0);
}
// ---- window ----
typedef struct MlnWindowObj {
    int num, active, interval, next;
    int crop[4];
    uint64_t textures[8];
} MlnWindowObj;

// b124: frame limiter, the NVN path's (upstream objects.c nvnQueuePresentTexture). BOTW asks for a present interval of
// 2 (30 fps; its world steps 1/30 s a frame). With framepace on (default) presents sit on framepace's grid
// (framepace_period_ns) and the grid's phase is held to the display's vsync (backend_vsync_offset); with framepace off
// the game's vsync count is waited on. Before this the MLN present only slept LARECOMP_MLN_PACE_MS (16) after
// presenting: the period was work + 16 ms (~31 fps, 30-34 ms jitter) where NVN holds 30.0 fps on a 33.33 ms grid (0096).
static void sh_present_pace(int interval) {
    extern bool framepace_on(void);
    extern int framepace_target(void);
    extern uint64_t framepace_period_ns(void);
    extern void framepace_presented(uint64_t t, bool on_grid);
    extern bool backend_vsync_offset(uint64_t t, uint64_t grid, int64_t *off, uint64_t *period);
    extern int fps_mode_now(void);
    extern uint64_t plat_now_ns(void);
    extern void plat_sleep_until_ns(uint64_t t);
    extern volatile uint64_t g_vsync_count;
    extern __thread uint64_t g_blocked_ns;
    static int on = -1;
    static uint64_t last_vs;
    if (on < 0) on = !getenv("LARECOMP_PRESENT_WAIT") || atoi(getenv("LARECOMP_PRESENT_WAIT"));
    if (!on) return;
    int mode = fps_mode_now();
    int cap = mode == 2 || mode == 4 || mode == 5 ? 1 : mode == 3 ? 3 : 2;  // (20: 3; 45, 120: 60's)
    int n = interval > cap ? interval : cap;
    if (framepace_on()) {
        static uint64_t last;
        static int steer;  // the grid moving back by small steps: 1 later, -1 earlier (the same way round)
        static int64_t steered;  // ... this far so far; past a whole vsync it is not working: left until a restart
        static bool stuck;
        uint64_t period = framepace_period_ns(), target = last + period, t0 = plat_now_ns();
        if (last && t0 < target) plat_sleep_until_ns(target);
        uint64_t t1 = plat_now_ns();
        g_blocked_ns += t1 - t0;
        static int catchup_env = -2;
        if (catchup_env == -2) catchup_env = getenv("LARECOMP_PACE_CATCHUP") ? atoi(getenv("LARECOMP_PACE_CATCHUP")) : -1;
        int catchup = catchup_env > 0 ? catchup_env : mode == 5 && framepace_target() == 120 ? 3 : 1;
        bool on_grid = last && t1 < target + period * (uint64_t)catchup;
        last = on_grid ? target : t1;
        framepace_presented(last, on_grid);
        int64_t off;
        uint64_t vp;
        if (backend_vsync_offset(last + period, period, &off, &vp)) {
            if (!steer && !stuck && (off > 500000 || off < -500000)) steer = off > 0 ? 1 : -1, steered = 0;
            if (!on_grid) {
                static int logged;
                if (logged++ < 20) LOG("[pace] the grid starts again %+.2f ms from the vsync's half\n", off / 1e6);
                last += off, steer = 0, stuck = false;
            } else if (steer) {
                int64_t want = off, quarter = (int64_t)vp / 4;
                if (off && (off > 0) != (steer > 0))  // (past the half, or round the far side)
                    want = off < quarter && off > -quarter ? 0 : off + (steer > 0 ? (int64_t)vp : -(int64_t)vp);
                int64_t step = want > 250000 ? 250000 : want < -250000 ? -250000 : want;
                last += step;
                steered += step < 0 ? -step : step;
                if (step == want) steer = 0;
                else if (steered > (int64_t)vp) {
                    static int logged;
                    if (logged++ < 20) LOG("[pace] the grid's phase does not follow: left as it is\n");
                    steer = 0, stuck = true;
                }
            }
        }
    } else {
        uint64_t want = last_vs + (uint64_t)n, t0 = plat_now_ns();
        while (__atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED) < want) usleep(500);
        g_blocked_ns += plat_now_ns() - t0;
        last_vs = __atomic_load_n(&g_vsync_count, __ATOMIC_RELAXED);
    }
}

MSHIM(nvnQueuePresentTexture) {
    MlnWindowObj *win = SH_A(1) ? (MlnWindowObj *)SH_HOST(SH_A(1)) : NULL;
    int interval = win ? win->interval : 2;
    // LARECOMP_MLN_PACE_MS=<ms>: the old fixed sleep after the present (0: no limit), for A/B tests; unset: b124 limiter.
    static int pace_ms = -2;
    if (pace_ms == -2) pace_ms = getenv("LARECOMP_MLN_PACE_MS") ? atoi(getenv("LARECOMP_MLN_PACE_MS")) : -1;
    if (pace_ms < 0) sh_present_pace(interval);  // (like NVN: the wait comes before the present goes out)
    const char *vke = getenv("LARECOMP_MLN_VK");
    if (vke && *vke && strcmp(vke, "0") != 0) {
        static uint32_t n;
        if ((n++ & 63) == 0) LOG("[mln] present#%u tex=0x%llx win=0x%llx\n", n, (unsigned long long)SH_A(2), (unsigned long long)SH_A(1));
        uint64_t th = SH_A(2);
        if (th < 8) { uint64_t g = mlnShimWindowTexture(SH_A(1), (int)th); if (g) th = g; }  // small value = window texture index
        if (!mln_nopresent()) mlnVkPresent(th);
    }
    if (pace_ms > 0) usleep((useconds_t)pace_ms * 1000);
    SH_RET(0);
}

MSHIM(nvnWindowBuilderSetDefaults) { memset((uint8_t *)SH_AP(0) + 8, 0, 0x20); sh_wr32(SH_AP(0), 0x20, 1); }
MSHIM(nvnWindowBuilderSetDevice) { sh_wrptr(SH_AP(0), 0, SH_AP(1)); }
MSHIM(nvnWindowBuilderSetNativeWindow) { sh_wrptr(SH_AP(0), 8, SH_AP(1)); }
MSHIM(nvnWindowBuilderSetTextures) { sh_wr32(SH_AP(0), 0x10, (uint32_t)SH_A(1)); sh_wrptr(SH_AP(0), 0x18, SH_AP(2)); }
MSHIM(nvnWindowBuilderSetPresentInterval) { sh_wr32(SH_AP(0), 0x20, (uint32_t)SH_A(1)); }
MSHIM(nvnWindowInitialize) {
    MlnWindowObj *w = (MlnWindowObj *)calloc(1, sizeof *w);
    if (w && SH_A(1)) {
        const void *b = SH_AP(1);
        w->num = (int)sh_rd32(b, 0x10);
        if (w->num > 8) w->num = 8;
        const void *tex = (const void *)(uintptr_t)sh_rd64(b, 0x18);
        if (tex && w->num > 0) memcpy(w->textures, tex, (size_t)w->num * 8);
        w->interval = (int)sh_rd32(b, 0x20);
        uint32_t act = sh_rd32(b, 0x24);
        w->active = act ? (int)act : w->num;
    }
    if (SH_A(0)) SH_HOST(SH_A(0)) = w;
    SH_RET(1);
}
MSHIM(nvnWindowSetPresentInterval) {
    MlnWindowObj *w = (MlnWindowObj *)SH_HOST(SH_A(0));
    if (w) w->interval = (int)SH_A(1);
}
// b748: the window crop (nvnWindowSetCrop, window-texture pixels, top-left origin) the game asks the display to show.
// BOTW 1.9.0 in handheld mode keeps its window texture 1920x1080 and renders the 1280x720 layout into its top-left
// corner, then crops the window to (0,0,1280,720): the presenter shows only that rectangle (mln_vk.c mlnVkPresent).
int g_mln_win_crop[4];  // {x, y, w, h}; w/h 0 = whole window texture
MSHIM(nvnWindowSetCrop) {
    MlnWindowObj *w = (MlnWindowObj *)SH_HOST(SH_A(0));
    int cr[4] = {(int)SH_A(1), (int)SH_A(2), (int)SH_A(3), (int)SH_A(4)};
    if (w) memcpy(w->crop, cr, sizeof cr);
    static int lc[4] = {-99999, 0, 0, 0};
    if (memcmp(lc, cr, sizeof cr) != 0) {
        memcpy(lc, cr, sizeof cr);
        memcpy(g_mln_win_crop, cr, sizeof cr);
        LOG("[mln] window crop %d %d %d %d\n", cr[0], cr[1], cr[2], cr[3]);
    }
}
MSHIM(nvnWindowAcquireTexture) {
    MlnWindowObj *w = (MlnWindowObj *)SH_HOST(SH_A(0));
    if (SH_A(1)) { MlnSync *s = sh_sync_of(SH_A(1)); if (s) s->signaled = true; }
    uint64_t idx = 0;
    if (w) {
        idx = (uint64_t)w->next;
        if (SH_A(2)) sh_wr32(SH_AP(2), 0, (uint32_t)w->next);
        w->next = (w->next + 1) % (w->active ? w->active : 1);
    }
    nvn_probe_cnt("acq");
    nvn_probe_ev("mln.acq", SH_A(0), SH_A(1), idx, SH_A(2));
    SH_RET(0);  // NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS
}

// ---- sync ----
MSHIM(nvnSyncInitialize) {
    MlnSync *s = (MlnSync *)calloc(1, sizeof *s);
    if (SH_A(0)) SH_HOST(SH_A(0)) = s;
    SH_RET(1);
}
MSHIM(nvnSyncWait) {
    MlnSync *s = SH_A(0) ? (MlnSync *)SH_HOST(SH_A(0)) : NULL;
    uint32_t was = s && s->signaled;
    {   // b191 (Phase C): a real wait — GPU done + pending compute write-backs applied before the guest reads the heap
        extern void mlnVkSyncDrain(void);
        mlnVkSyncDrain();
        static uint32_t nswlog;
        if (nswlog < 6) LOG("[mln] syncwait#%u sync=%llx was=%u\n", nswlog, (unsigned long long)SH_A(0), was), nswlog++;
    }
    if (s) s->signaled = true;
    nvn_probe_cnt("syncwait");
    nvn_probe_ev("mln.syncwait", SH_A(0), SH_A(1), was, 1);
    SH_RET(1);  // NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED
}

// ---- memory pools ----
MSHIM(nvnMemoryPoolBuilderSetDefaults) { memset(SH_AP(0), 0, 0x20); sh_wr32(SH_AP(0), 8, 0x9); }
MSHIM(nvnMemoryPoolBuilderSetDevice) { sh_wrptr(SH_AP(0), 0, SH_AP(1)); }
MSHIM(nvnMemoryPoolBuilderSetFlags) { sh_wr32(SH_AP(0), 8, (uint32_t)SH_A(1)); }
MSHIM(nvnMemoryPoolBuilderSetStorage) { sh_wr64(SH_AP(0), 0x10, SH_A(1)); sh_wr64(SH_AP(0), 0x18, SH_A(2)); }
MSHIM(nvnMemoryPoolInitialize) {
    MlnMemoryPool *p = (MlnMemoryPool *)calloc(1, sizeof *p);
    if (p && SH_A(1)) {
        const void *b = SH_AP(1);
        p->storage = (void *)(uintptr_t)sh_rd64(b, 0x10);
        p->size = sh_rd64(b, 0x18);
        p->flags = sh_rd32(b, 8);
        p->mapped = true;
    }
    if (SH_A(0)) SH_HOST(SH_A(0)) = p;
    SH_RET(1);
}
MSHIM(nvnMemoryPoolFinalize) {
    mlnLowerLock();
    if (SH_A(0)) { free(SH_HOST(SH_A(0))); SH_HOST(SH_A(0)) = NULL; }
    mlnLowerUnlock();
}
MSHIM(nvnMemoryPoolSetDebugLabel) { (void)c; }
MSHIM(nvnMemoryPoolMap) { nvn_probe_cnt("poolmap"); MlnMemoryPool *p = (MlnMemoryPool *)SH_HOST(SH_A(0)); SH_RET(p ? (uint64_t)(uintptr_t)p->storage : 0); }
MSHIM(nvnMemoryPoolGetBufferAddress) { MlnMemoryPool *p = (MlnMemoryPool *)SH_HOST(SH_A(0)); SH_RET(p ? (uint64_t)(uintptr_t)p->storage : 0); }
MSHIM(nvnMemoryPoolGetFlags) { MlnMemoryPool *p = (MlnMemoryPool *)SH_HOST(SH_A(0)); SH_RET(p ? p->flags : 0); }
MSHIM(nvnMemoryPoolFlushMappedRange) { (void)c; nvn_probe_cnt("flushrng"); nvn_probe_ev("mln.flushrng", SH_A(0), SH_A(1), SH_A(2), 0); }  // (M2-c lowering will track written ranges for GPU visibility)
MSHIM(nvnMemoryPoolInvalidateMappedRange) { (void)c; nvn_probe_cnt("invalrng"); nvn_probe_ev("mln.invalrng", SH_A(0), SH_A(1), SH_A(2), 0); }
MSHIM(nvnMemoryPoolMapVirtual) {
    // Whole-pool contiguous alias (BOTW maps its 120 MiB virtual texture heap onto one physical pool before creating
    // textures): GPU addresses are CPU addresses here, so a contiguous alias is a pointer, never a copy. Partial or
    // sparse remapping needs an address translation layer -> report failure instead of pretending.
    typedef struct { uint64_t pool, physical_offset, virtual_offset, size; uint32_t storage_class, pad; } Mapping;
    MlnMemoryPool *dst = SH_A(0) ? (MlnMemoryPool *)SH_HOST(SH_A(0)) : NULL;
    const Mapping *maps = (const Mapping *)SH_AP(2);
    uint64_t base = 0, covered = 0;
    if (!SH_A(1)) { SH_RET(1); return; }
    bool valid = dst && (dst->flags & 0x200) && maps;
    for (uint64_t i = 0; valid && i < SH_A(1); i++) {
        const Mapping *m = &maps[i];
        MlnMemoryPool *src = m->pool ? (MlnMemoryPool *)SH_HOST(m->pool) : NULL;
        valid = src && src->storage && m->size && m->virtual_offset == covered &&
                m->physical_offset <= src->size && m->size <= src->size - m->physical_offset &&
                covered <= dst->size && m->size <= dst->size - covered;
        if (!valid) break;
        uint64_t addr = (uint64_t)(uintptr_t)src->storage + m->physical_offset;
        if (!i) base = addr;
        else if (addr != base + covered) { valid = false; break; }
        covered += m->size;
    }
    if (!valid || covered != dst->size) { SH_RET(0); return; }
    dst->storage = (void *)(uintptr_t)base;
    SH_RET(1);
}

// ---- buffers ----
// NVNbuffer guest layout (written by nvnBufferInitialize, read by the game): address@0 pool@8 offset@0x10 size@0x18 id@0x20
static uint64_t g_mln_next_buf_id;
MSHIM(nvnBufferBuilderSetDefaults) { memset((uint8_t *)SH_AP(0) + 8, 0, 0x18); }
MSHIM(nvnBufferBuilderSetDevice) { sh_wrptr(SH_AP(0), 0, SH_AP(1)); }
MSHIM(nvnBufferBuilderSetStorage) { sh_wr64(SH_AP(0), 8, SH_A(1)); sh_wr64(SH_AP(0), 0x10, SH_A(2)); sh_wr64(SH_AP(0), 0x18, SH_A(3)); }
MSHIM(nvnBufferInitialize) {
    void *buf = SH_AP(0);
    const void *b = SH_AP(1);
    if (!buf) { SH_RET(0); return; }
    uint64_t pool_guest = b ? sh_rd64(b, 8) : 0, off = b ? sh_rd64(b, 0x10) : 0;
    MlnMemoryPool *pool = pool_guest ? (MlnMemoryPool *)SH_HOST(pool_guest) : NULL;
    uint64_t addr = (pool ? (uint64_t)(uintptr_t)pool->storage : 0) + off;
    sh_wr64(buf, 0, addr);
    sh_wr64(buf, 8, pool_guest);
    sh_wr64(buf, 0x10, off);
    sh_wr64(buf, 0x18, b ? sh_rd64(b, 0x18) : 0);
    sh_wr64(buf, 0x20, ++g_mln_next_buf_id);
    SH_RET(1);
}
MSHIM(nvnBufferFinalize) { (void)c; }
MSHIM(nvnBufferSetDebugLabel) { (void)c; }
MSHIM(nvnBufferMap) { nvn_probe_cnt("bufmap"); SH_RET(SH_A(0) ? sh_rd64(SH_AP(0), 0) : 0); }
MSHIM(nvnBufferGetAddress) { SH_RET(SH_A(0) ? sh_rd64(SH_AP(0), 0) : 0); }

// ---- shim table ----

typedef struct MlnShimEntry {
    const char *name;
    HostFn fn;
} MlnShimEntry;

static const MlnShimEntry kShims[] = {
    {"nvnBlendStateSetDefaults", mshim_nvnBlendStateSetDefaults},
    {"nvnBlendStateSetBlendTarget", mshim_nvnBlendStateSetBlendTarget},
    {"nvnBlendStateSetBlendFunc", mshim_nvnBlendStateSetBlendFunc},
    {"nvnBlendStateSetBlendEquation", mshim_nvnBlendStateSetBlendEquation},
    {"nvnChannelMaskStateSetDefaults", mshim_nvnChannelMaskStateSetDefaults},
    {"nvnChannelMaskStateSetChannelMask", mshim_nvnChannelMaskStateSetChannelMask},
    {"nvnColorStateSetDefaults", mshim_nvnColorStateSetDefaults},
    {"nvnColorStateSetBlendEnable", mshim_nvnColorStateSetBlendEnable},
    {"nvnColorStateSetLogicOp", mshim_nvnColorStateSetLogicOp},
    {"nvnDepthStencilStateSetDefaults", mshim_nvnDepthStencilStateSetDefaults},
    {"nvnDepthStencilStateSetDepthTestEnable", mshim_nvnDepthStencilStateSetDepthTestEnable},
    {"nvnDepthStencilStateSetDepthWriteEnable", mshim_nvnDepthStencilStateSetDepthWriteEnable},
    {"nvnDepthStencilStateSetDepthFunc", mshim_nvnDepthStencilStateSetDepthFunc},
    {"nvnDepthStencilStateSetStencilTestEnable", mshim_nvnDepthStencilStateSetStencilTestEnable},
    {"nvnDepthStencilStateSetStencilFunc", mshim_nvnDepthStencilStateSetStencilFunc},
    {"nvnDepthStencilStateSetStencilOp", mshim_nvnDepthStencilStateSetStencilOp},
    {"nvnMultisampleStateSetDefaults", mshim_nvnMultisampleStateSetDefaults},
    {"nvnMultisampleStateSetMultisampleEnable", mshim_nvnMultisampleStateSetMultisampleEnable},
    {"nvnMultisampleStateSetSamples", mshim_nvnMultisampleStateSetSamples},
    {"nvnMultisampleStateSetAlphaToCoverageEnable", mshim_nvnMultisampleStateSetAlphaToCoverageEnable},
    {"nvnPolygonStateSetDefaults", mshim_nvnPolygonStateSetDefaults},
    {"nvnPolygonStateSetCullFace", mshim_nvnPolygonStateSetCullFace},
    {"nvnPolygonStateSetFrontFace", mshim_nvnPolygonStateSetFrontFace},
    {"nvnPolygonStateSetPolygonMode", mshim_nvnPolygonStateSetPolygonMode},
    {"nvnPolygonStateSetPolygonOffsetEnables", mshim_nvnPolygonStateSetPolygonOffsetEnables},
    {"nvnVertexAttribStateSetDefaults", mshim_nvnVertexAttribStateSetDefaults},
    {"nvnVertexAttribStateSetFormat", mshim_nvnVertexAttribStateSetFormat},
    {"nvnVertexAttribStateSetStreamIndex", mshim_nvnVertexAttribStateSetStreamIndex},
    {"nvnVertexStreamStateSetDefaults", mshim_nvnVertexStreamStateSetDefaults},
    {"nvnVertexStreamStateSetStride", mshim_nvnVertexStreamStateSetStride},
    {"nvnVertexStreamStateSetDivisor", mshim_nvnVertexStreamStateSetDivisor},
    // slice 2: device / queue / window / sync
    {"nvnDeviceBuilderSetDefaults", mshim_nvnDeviceBuilderSetDefaults},
    {"nvnDeviceBuilderSetFlags", mshim_nvnDeviceBuilderSetFlags},
    {"nvnDeviceInitialize", mshim_nvnDeviceInitialize},
    {"nvnDeviceGetInteger", mshim_nvnDeviceGetInteger},
    {"nvnDeviceGetTimestampInNanoseconds", mshim_nvnDeviceGetTimestampInNanoseconds},
    {"nvnDeviceSetWindowOriginMode", mshim_nvnDeviceSetWindowOriginMode},
    {"nvnDeviceSetDepthMode", mshim_nvnDeviceSetDepthMode},
    {"nvnDeviceRegisterFastClearColor", mshim_nvnDeviceRegisterFastClearColor},
    {"nvnQueueBuilderSetDefaults", mshim_nvnQueueBuilderSetDefaults},
    {"nvnQueueBuilderSetDevice", mshim_nvnQueueBuilderSetDevice},
    {"nvnQueueBuilderSetFlags", mshim_nvnQueueBuilderSetFlags},
    {"nvnQueueBuilderSetCommandMemorySize", mshim_nvnQueueBuilderSetCommandMemorySize},
    {"nvnQueueBuilderSetComputeMemorySize", mshim_nvnQueueBuilderSetComputeMemorySize},
    {"nvnQueueBuilderSetControlMemorySize", mshim_nvnQueueBuilderSetControlMemorySize},
    {"nvnQueueBuilderSetQueueMemory", mshim_nvnQueueBuilderSetQueueMemory},
    {"nvnQueueBuilderGetQueueMemorySize", mshim_nvnQueueBuilderGetQueueMemorySize},
    {"nvnQueueInitialize", mshim_nvnQueueInitialize},
    {"nvnQueueSubmitCommands", mshim_nvnQueueSubmitCommands},
    {"nvnQueueFlush", mshim_nvnQueueFlush},
    {"nvnQueueFenceSync", mshim_nvnQueueFenceSync},
    {"nvnQueuePresentTexture", mshim_nvnQueuePresentTexture},
    {"nvnWindowBuilderSetDefaults", mshim_nvnWindowBuilderSetDefaults},
    {"nvnWindowBuilderSetDevice", mshim_nvnWindowBuilderSetDevice},
    {"nvnWindowBuilderSetNativeWindow", mshim_nvnWindowBuilderSetNativeWindow},
    {"nvnWindowBuilderSetTextures", mshim_nvnWindowBuilderSetTextures},
    {"nvnWindowBuilderSetPresentInterval", mshim_nvnWindowBuilderSetPresentInterval},
    {"nvnWindowInitialize", mshim_nvnWindowInitialize},
    {"nvnWindowSetPresentInterval", mshim_nvnWindowSetPresentInterval},
    {"nvnWindowSetCrop", mshim_nvnWindowSetCrop},
    {"nvnWindowAcquireTexture", mshim_nvnWindowAcquireTexture},
    {"nvnSyncInitialize", mshim_nvnSyncInitialize},
    {"nvnSyncWait", mshim_nvnSyncWait},
    // slice 2: memory pool / buffer
    {"nvnMemoryPoolBuilderSetDefaults", mshim_nvnMemoryPoolBuilderSetDefaults},
    {"nvnMemoryPoolBuilderSetDevice", mshim_nvnMemoryPoolBuilderSetDevice},
    {"nvnMemoryPoolBuilderSetFlags", mshim_nvnMemoryPoolBuilderSetFlags},
    {"nvnMemoryPoolBuilderSetStorage", mshim_nvnMemoryPoolBuilderSetStorage},
    {"nvnMemoryPoolInitialize", mshim_nvnMemoryPoolInitialize},
    {"nvnMemoryPoolFinalize", mshim_nvnMemoryPoolFinalize},
    {"nvnMemoryPoolSetDebugLabel", mshim_nvnMemoryPoolSetDebugLabel},
    {"nvnMemoryPoolMap", mshim_nvnMemoryPoolMap},
    {"nvnMemoryPoolGetBufferAddress", mshim_nvnMemoryPoolGetBufferAddress},
    {"nvnMemoryPoolGetFlags", mshim_nvnMemoryPoolGetFlags},
    {"nvnMemoryPoolFlushMappedRange", mshim_nvnMemoryPoolFlushMappedRange},
    {"nvnMemoryPoolInvalidateMappedRange", mshim_nvnMemoryPoolInvalidateMappedRange},
    {"nvnMemoryPoolMapVirtual", mshim_nvnMemoryPoolMapVirtual},
    {"nvnBufferBuilderSetDefaults", mshim_nvnBufferBuilderSetDefaults},
    {"nvnBufferBuilderSetDevice", mshim_nvnBufferBuilderSetDevice},
    {"nvnBufferBuilderSetStorage", mshim_nvnBufferBuilderSetStorage},
    {"nvnBufferInitialize", mshim_nvnBufferInitialize},
    {"nvnBufferFinalize", mshim_nvnBufferFinalize},
    {"nvnBufferSetDebugLabel", mshim_nvnBufferSetDebugLabel},
    {"nvnBufferMap", mshim_nvnBufferMap},
    {"nvnBufferGetAddress", mshim_nvnBufferGetAddress},
};

int mln_shim_count(void) { return (int)(sizeof kShims / sizeof kShims[0]) + mln_shim_more_count(); }

HostFn mln_shim_lookup(const char *name) {
    if (!name) return NULL;
    // (a name is resolved once per bootstrap: linear scan over the shim table is fine)
    for (size_t i = 0; i < sizeof kShims / sizeof kShims[0]; i++)
        if (strcmp(kShims[i].name, name) == 0) return kShims[i].fn;
    return mln_shim_more_lookup(name);
}
// exported query: window guest handle + texture index -> guest texture handle (nvnWindowAcquireTexture's index)
uint64_t mlnShimWindowTexture(uint64_t win_guest, int idx) {
    MlnWindowObj *w = (MlnWindowObj *)SH_HOST(win_guest);
    if (!w || idx < 0 || idx >= 8) return 0;
    return w->textures[idx];
}
