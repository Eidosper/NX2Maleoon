// MLN object model & state blocks (MLN v1, M2-a).
//
// Vulkan-semantic value types owned by MLN.  Nothing here mirrors NVN's packed guest structs: the ABI shims read
// the guest's argument memory and fill these clean MLN values (enum numbers follow Vulkan once translated).
// The guest-visible objects stay in guest memory; MLN keeps one host object per guest object (mln_abi.c stores the
// pointer where legacy stored its own host pointer).
//
// Memory identity is a hard MLN rule (M1 inventory: nvnBufferGetAddress is 25% of all calls): a buffer's address
// IS the address the game computes and writes through -- MLN does not copy or relocate storage.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MLN_MAX_COLOR_TARGETS 8
#define MLN_MAX_VERTEX_ATTRIBS 32
#define MLN_MAX_VERTEX_STREAMS 17
#define MLN_MAX_SHADER_STAGES 6
#define MLN_TEXTURE_HANDLE_NONE 0xffffffffu
#define MLN_TEXTURE_HANDLE_MAX 8192

// ---------------------------------------------------------------- state blocks (MLN values, Vulkan semantics)

// Blend: one blend configuration for colour target `target` (0..7); the per-target enable mask lives in
// MlnColorState (bound alongside); logic op is a colour-state / pipeline field in MLN.
typedef struct MlnBlendState {
    uint8_t target;     // colour target 0..7 this configuration applies to
    uint8_t src_color;  // VkBlendFactor
    uint8_t dst_color;
    uint8_t src_alpha;
    uint8_t dst_alpha;
    uint8_t color_op;  // VkBlendOp
    uint8_t alpha_op;
    uint8_t _pad;
    float constant[4];
} MlnBlendState;

typedef struct MlnColorState {
    uint8_t blend_enable_mask;
    uint8_t logic_op;   // VkLogicOp (copy=3 in NVN terms; 0 = disabled by MLN convention until the shim sets it)
    uint8_t alpha_test; // NVN enum carried until the lowering maps it
    uint8_t _pad;
} MlnColorState;

typedef struct MlnChannelMaskState {
    uint32_t mask;  // 4 bits per target: bit0 R, bit1 G, bit2 B, bit3 A
} MlnChannelMaskState;

typedef struct MlnDepthStencilState {
    uint8_t depth_test;
    uint8_t depth_write;
    uint8_t depth_func;  // VkCompareOp
    uint8_t stencil_test;
    uint8_t front_func;  // VkCompareOp
    uint8_t back_func;
    uint8_t front_fail, front_zfail, front_zpass;  // VkStencilOp
    uint8_t back_fail, back_zfail, back_zpass;
} MlnDepthStencilState;

typedef struct MlnPolygonState {
    uint8_t cull;        // 0 none, 1 front, 2 back, 3 both (NVN enum)
    uint8_t front_face;  // 0 CW, 1 CCW (NVN enum)
    uint8_t polygon_mode;
    uint8_t offset_enables;  // bit0 point, bit1 line, bit2 fill
    float offset_units;
    float offset_scale;
    float offset_clamp;
} MlnPolygonState;

typedef struct MlnMultisampleState {
    uint8_t enable;
    uint32_t samples;
    uint32_t raster_samples;
    uint8_t alpha_to_coverage;
    uint8_t alpha_to_coverage_dither;
    uint8_t coverage_to_color_enable;
    uint8_t coverage_to_color_output;
    uint8_t coverage_modulation_mode;
} MlnMultisampleState;

typedef struct MlnVertexAttribState {
    uint32_t format;  // MLN vertex format id (shim translates NVN's format)
    uint8_t stream;
    uint8_t _pad[3];
    int64_t offset;   // relative offset
} MlnVertexAttribState;

typedef struct MlnVertexStreamState {
    uint32_t stride;
    uint32_t divisor;
} MlnVertexStreamState;

// State resolvers: defaults + the setters the ABI shims call.  They are pure memory writes (hot path: M1 measured
// 158k state-setter calls/s), no allocation, no locking.
void mlnBlendStateDefaults(MlnBlendState *s);
void mlnBlendStateSetTarget(MlnBlendState *s, uint32_t target);
void mlnBlendStateSetBlendFunc(MlnBlendState *s, uint32_t src_c, uint32_t dst_c, uint32_t src_a, uint32_t dst_a);
void mlnBlendStateSetBlendEquation(MlnBlendState *s, uint32_t color_op, uint32_t alpha_op);
void mlnColorStateDefaults(MlnColorState *s);
void mlnColorStateSetBlendEnable(MlnColorState *s, uint32_t target, bool enable);
void mlnColorStateSetLogicOp(MlnColorState *s, uint32_t op);
void mlnChannelMaskStateDefaults(MlnChannelMaskState *s);
void mlnChannelMaskStateSetChannelMask(MlnChannelMaskState *s, uint32_t target, bool r, bool g, bool b, bool a);
void mlnDepthStencilStateDefaults(MlnDepthStencilState *s);
void mlnDepthStencilStateSetDepthTestEnable(MlnDepthStencilState *s, bool on);
void mlnDepthStencilStateSetDepthWriteEnable(MlnDepthStencilState *s, bool on);
void mlnDepthStencilStateSetDepthFunc(MlnDepthStencilState *s, uint32_t fn);
void mlnDepthStencilStateSetStencilTestEnable(MlnDepthStencilState *s, bool on);
void mlnDepthStencilStateSetStencilFunc(MlnDepthStencilState *s, uint32_t face, uint32_t fn);  // face: 1 front, 2 back, 3 both
void mlnDepthStencilStateSetStencilOp(MlnDepthStencilState *s, uint32_t face, uint32_t fail, uint32_t zfail, uint32_t zpass);
void mlnPolygonStateDefaults(MlnPolygonState *s);
void mlnPolygonStateSetCullFace(MlnPolygonState *s, uint32_t cull);
void mlnPolygonStateSetFrontFace(MlnPolygonState *s, uint32_t front_face);
void mlnPolygonStateSetPolygonMode(MlnPolygonState *s, uint32_t mode);
void mlnPolygonStateSetPolygonOffsetEnables(MlnPolygonState *s, uint32_t enables);
void mlnMultisampleStateDefaults(MlnMultisampleState *s);
void mlnMultisampleStateSetEnable(MlnMultisampleState *s, bool on);
void mlnMultisampleStateSetSamples(MlnMultisampleState *s, uint32_t samples);
void mlnMultisampleStateSetAlphaToCoverageEnable(MlnMultisampleState *s, bool on);
void mlnVertexAttribStateDefaults(MlnVertexAttribState *s);
void mlnVertexAttribStateSetFormat(MlnVertexAttribState *s, uint32_t format, uint64_t offset);
void mlnVertexAttribStateSetStreamIndex(MlnVertexAttribState *s, uint32_t stream);
void mlnVertexStreamStateDefaults(MlnVertexStreamState *s);
void mlnVertexStreamStateSetStride(MlnVertexStreamState *s, uint32_t stride);
void mlnVertexStreamStateSetDivisor(MlnVertexStreamState *s, uint32_t divisor);

// ---------------------------------------------------------------- resource objects

typedef struct MlnMemoryPool {
    void *storage;  // identity: same virtual address the game writes through
    uint64_t size;
    uint32_t flags;
    bool mapped;
} MlnMemoryPool;

typedef struct MlnBuffer {
    uint64_t addr;  // guest address / GPU-visible address of element 0 (identity, no copy)
    uint64_t size;
    uint32_t flags;
    struct MlnMemoryPool *pool;
    uint64_t pool_offset;
} MlnBuffer;

// A view is a small value (the guest ABI ships 16 bytes); expanded into MLN's Vulkan-semantic fields.
typedef struct MlnTextureView {
    uint32_t target;
    uint32_t format;
    uint32_t swizzle[4];  // per channel: NVN swizzle enum carried until lowering
    uint32_t ds_mode;
    int32_t layer_min, layer_max;  // inclusive; -1 = unset (whole texture)
    int32_t level_min, level_max;
    uint32_t setmask;  // NVN view override bits: 1 levels, 2 layers, 4 format, 8 swizzle, 16 ds mode, 32 target
} MlnTextureView;

// Decode the guest's packed 16-byte NVNtextureView into the MLN value (the packed layout is the NVN 55 one:
// min_layer u16@0, num_layers u16@2, format u16@4, setmask u8@6, target@7, ds_mode@8, base_level@9,
// num_levels@10, swizzle[4]@11).
void mlnTextureViewFromGuest(MlnTextureView *v, const uint8_t guest[16]);

typedef struct MlnTexture {
    uint32_t target, format, flags;
    int32_t width, height, depth, layers, levels, samples;
    uint32_t swizzle[4];
    uint32_t ds_mode;
    uint32_t stride;
    uint32_t block_height_log2, block_depth_log2;
    uint64_t debug_id;
    uint64_t storage_addr;  // inside pool storage (or standalone host storage)
    uint64_t storage_size;
    struct MlnMemoryPool *pool;
    uint64_t pool_offset;
    uint32_t refs;
    bool finalized;
} MlnTexture;

// One slot of an MLN texture pool (indexed by the texture id of a handle: handle low 20 bits) and the pool object.
typedef struct MlnTexSlot {
    MlnTexture *texture;
    MlnTextureView view;
    uint8_t has_view;
    uint8_t _pad[7];
    // b161: the swizzle of the texture OBJECT registered in this slot (copied from the guest object header at +12).
    // The shim's nvnTextureInitialize dedups same-layout texture objects onto one MlnTexture (sharing the VkImage);
    // two objects over the same storage can differ in swizzle only (e.g. RGBA vs (R,G,B,ONE), the save screen's
    // blur-cover texture had 3 objects over one address: 2x "2 3 4 5" + 1x "2 3 4 1"). Sampling must use the bound
    // object's own swizzle, not the shared MlnTexture's.
    uint32_t tex_swz[4];
    uint8_t has_tex_swz;
} MlnTexSlot;

typedef struct MlnDescPool {
    uint32_t count;
    uint8_t is_sampler;
    uint8_t _pad[3];
    uint64_t mem_offset;  // guest pool memory offset
    void *addr;           // host address of the pool memory (storage + offset)
    MlnTexSlot *tex;      // texture pool entries (count), NULL for a sampler pool
    struct MlnSampler *smp;  // sampler pool entries (count), NULL for a texture pool
} MlnDescPool;

typedef struct MlnSampler {
    uint32_t min_filter, mag_filter, mipmap_filter, reduction_filter;
    uint32_t wrap_s, wrap_t, wrap_r;
    float lod_bias, lod_min, lod_max, max_aniso;
    uint32_t border_color[4];
    uint32_t compare;  // 0 = none, else VkCompareOp
    bool finalized;
} MlnSampler;

typedef struct MlnShaderStage {
    uint32_t stage;
    uint32_t _pad;
    uint64_t code_addr;
    uint64_t code_size;
    uint64_t const_addr;
    uint32_t const_size;
    uint32_t _pad2;
    // b174: compute workgroup size (control block +0x748..+0x750, same place NVN's compute_program_ex reads it);
    // any component 0 reads as 1.  Unused by the graphics stages.
    uint32_t local[3];
    uint32_t _pad3;
} MlnShaderStage;

typedef struct MlnProgram {
    MlnShaderStage stages[MLN_MAX_SHADER_STAGES];
    uint32_t stage_mask;
    bool finalized;
} MlnProgram;

typedef struct MlnSync {
    bool signaled;
    uint64_t seq;
} MlnSync;

// Object initialisers (shims call these; pure value setup, no GPU work until lowering/finalize).
void mlnTextureDefaults(MlnTexture *t);
void mlnSamplerDefaults(MlnSampler *s);
void mlnSamplerSetWrapMode(MlnSampler *s, uint32_t s_mode, uint32_t t_mode, uint32_t r_mode);
void mlnSamplerSetMinMagFilter(MlnSampler *s, uint32_t min_f, uint32_t mag_f, uint32_t mip_f);
void mlnSamplerSetLodClamp(MlnSampler *s, float min_lod, float max_lod, float bias);
void mlnTextureViewDefaults(MlnTextureView *v);
void mlnTextureViewSetLayers(MlnTextureView *v, int32_t first, int32_t count);
void mlnTextureViewSetLevels(MlnTextureView *v, int32_t first, int32_t count);

// ---------------------------------------------------------------- device (handle table)

// One host-resident MLN device.  MlnDevice holds the texture handle table the game uses every draw
// (nvnDeviceGetTextureHandle 40k/s paired 1:1 with nvnCommandBufferBindTexture 44k/s: it must be O(1)).
typedef struct MlnDevice {
    bool initialized;
    uint32_t flags;
    // texture handle table: dense handles -> entries; entry carries the texture and the view used at creation.
    struct MlnTextureHandleEntry {
        MlnTexture *texture;
        MlnTextureView view;
        bool used;
    } tex_handles[MLN_TEXTURE_HANDLE_MAX];
    uint32_t tex_handle_live;
    uint32_t tex_handle_high_water;
} MlnDevice;

void mlnDeviceInit(MlnDevice *d, uint32_t flags);
uint32_t mlnDeviceCreateTextureHandle(MlnDevice *d, MlnTexture *t, const MlnTextureView *v);
MlnTexture *mlnDeviceTextureFromHandle(MlnDevice *d, uint32_t handle, const MlnTextureView **view);
void mlnDeviceDestroyTextureHandle(MlnDevice *d, uint32_t handle);
bool mlnDeviceCompareTextureHandle(MlnDevice *d, uint32_t a, uint32_t b);  // same handle value -> true

// Hash helpers for the pipeline cache key (FNV-1a on the value bytes; the lowering adds program + formats).
uint64_t mlnHashBytes(uint64_t h, const void *p, size_t n);

// Self test without a GPU: state defaults/setters, identity of buffer addresses, handle table.
int mlnObjSelftest(void);  // 0 = OK; logs [mln] obj selftest ...

#ifdef __cplusplus
}
#endif