// MLN shader/program cache (M2-c part B, step 2): MlnProgram stages (Maxwell code) -> GLSL -> SPIR-V -> VkShaderModule
// + reflected descriptor bindings.  Reuses only the Vulkan-level shader infrastructure (maxwell translator, shaderc
// wrapper, module/reflection helpers); no legacy NvnProgram/Prog state is touched.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// b63: 96 like legacy's MAX_BIND (exec.c:4825): a shader can have up to 18 cbufs + 64 textures + gmem bindings.
#define MLN_SHADER_MAX_BINDS 96
#define MLN_SHADER_MAX_TEX 64

typedef struct MlnShaderBind {
    uint32_t set, binding, type;  // VkDescriptorType
} MlnShaderBind;

// b63: where a translated sampler binding (set, 32 + i) reads its texture from.  The translator declares textures in
// discovery order (binding 32 + i for its i-th ShaderTexture), while the nvn texture unit is the slot of the 64-bit
// handle the shader reads at cbuf offset `handle_offset` (legacy exec.c shader_texture_handle: slot = (off - 0x20)/8,
// or for a bindless access the handle word read from a constant buffer).  b61/b62 used i as the unit slot, so any
// shader whose first texture was not unit 0 looked up an unbound unit (descmiss ~1/draw).
typedef struct MlnShaderTexSrc {
    uint16_t slot;      // texture unit slot (non-bindless) = (handle_offset - 0x20) / 8; 0xffff if none
    uint8_t bindless;   // handle is a word in a constant buffer
    uint8_t type;       // TEXTYPE_*
    uint8_t cbuf;       // bindless: constant buffer index that holds the handle word
    uint32_t off;       // bindless: byte offset of the handle word in that constant buffer
} MlnShaderTexSrc;

typedef struct MlnShaderPair {
    uint64_t vs_code, fs_code;  // guest addresses of the two stage code blocks (cache key)
    uint64_t flags;             // translation flags: bit0 flip_y, bit1 depth_minus_one, bits 8.. attr_kind (2 bits each)
    uint32_t vs_csize, fs_csize;
    int state;                  // 0 empty, 1 translated+compiled, 2 failed
    uint64_t vs_mod, fs_mod;    // VkShaderModule handles (0 on failure)
    uint32_t vs_out_mask, fs_out_mask, vs_attr_mask;
    uint32_t vs_cbuf_mask, fs_cbuf_mask;
    uint32_t vs_ntex, fs_ntex;
    int vs_nbinds, fs_nbinds;
    MlnShaderBind vs_binds[MLN_SHADER_MAX_BINDS], fs_binds[MLN_SHADER_MAX_BINDS];
    // b63: descriptor source tables (per stage), aligned with legacy's cbuf_info / texture_info
    uint32_t vs_cbuf_size[18], fs_cbuf_size[18];
    uint64_t vs_const_addr, fs_const_addr;  // inline constant bank: code_addr + const_offset (control+0x700)
    uint32_t vs_const_size, fs_const_size;  // control+0x6FC
    MlnShaderTexSrc vs_tex[MLN_SHADER_MAX_TEX], fs_tex[MLN_SHADER_MAX_TEX];
    // b74: global memory usage per stage: bit0 uses the GMap/GFast path (maxwell_gmem_map_all: translated with the
    // map-all convention like legacy's gcopy_mode), bit1 stores (STG), bit2 uses global memory at all.
    uint8_t vs_gmemf, fs_gmemf;
} MlnShaderPair;

// Look up (or translate + compile) the pair.  vs_max/fs_max: byte cap of each code block (control-block size, as the
// game's memory protection would give it); vs_csize/fs_csize: constant buffer size from the control block.
// flags: bit0 flip_y, bit1 depth_minus_one, bits 8+2*i: attr_kind of vertex attribute i (0 float, 1 sint, 2 uint).
// b63: vs_const_addr/size, fs_const_addr/size: inline constant bank (code + const_offset, const_size).
const MlnShaderPair *mlnShaderPair(uint64_t vs_code, uint32_t vs_max, uint32_t vs_csize, uint64_t vs_const_addr,
                                   uint32_t vs_const_size, uint64_t fs_code, uint32_t fs_max, uint32_t fs_csize,
                                   uint64_t fs_const_addr, uint32_t fs_const_size, uint64_t flags);
uint32_t mlnShaderPairCount(void);
uint32_t mlnShaderFailCount(void);

#ifdef __cplusplus
}
#endif