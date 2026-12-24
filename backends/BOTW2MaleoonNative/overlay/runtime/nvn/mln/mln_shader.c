// MLN shader/program cache: see mln_shader.h.  The translator is not re-entrant (its internal string ring), so all
// MLN translation goes through one mutex of our own.
//
// b51: the cache is no longer a fixed 512-entry array (BOTW's overworld has more shader pairs than that: past the cap
// every new pair failed and its draws were dropped); it grows.  The ShaderKey now carries the platform conventions
// legacy's translator uses on this target: flip_y = (window origin mode == 0), depth_minus_one = (depth mode == 0,
// the default when the game never calls nvnDeviceSetDepthMode: NVN clip z in [-1,1]), and attr_kind per attribute
// (float / sint / uint inputs), which the vertex shader input declarations need.
#include "mln_shader.h"
#include "../vulkan/vk.h"
#include "../vulkan/shaders.h"
#include "../maxwell/shader.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static MlnShaderPair *g_pairs;
static uint32_t g_npairs, g_cpairs, g_nfail;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static int compile_stage(uint64_t code, uint32_t max_size, uint32_t csize, int stage, uint32_t vs_out_mask,
                         uint64_t flags, uint64_t *out_mod, uint32_t *out_outmask, uint32_t *out_attrmask,
                         uint32_t *out_cbufmask, uint32_t *out_cbuf_size, uint32_t *out_ntex, MlnShaderBind *binds,
                         int *nbinds, MlnShaderTexSrc *texsrc, uint8_t *out_gmemf) {
    ShaderKey k;
    memset(&k, 0, sizeof k);
    k.glsl = 1;                                   // Vulkan GLSL (not MSL), the contract shaders.c compiles
    k.vs_out_mask = vs_out_mask;                  // fragment: the varyings the vertex stage provides
    k.flip_y = (flags & 1) != 0;                  // legacy: vkey.flip_y = nvn_window_origin() == 0
    k.depth_minus_one = (flags & 2) != 0;         // legacy: vkey.depth_minus_one = nvn_depth_mode() == 0
    for (int i = 0; i < 16; i++) k.attr_kind[i] = (uint8_t)((flags >> (8 + 2 * i)) & 3);
    // b60: Maleoon has no shaderInt64.  Without this the translator emits GL_EXT_shader_explicit_arithmetic_types_int64
    // and glslang fails with "SPV01: Unsupported capability (11)" -> vkCreateGraphicsPipelines returns -1.  Legacy
    // sets it right before translating (exec.c:11710: maxwell_no_int64 = !g_vk.shader_int64 || ...).
    maxwell_no_int64 = !g_vk.shader_int64;
    // b74: global memory the way legacy's Android/OHOS path does it (exec.c:5313,11707): the heap base/size baked into
    // the translated shaders + the map-all convention (GMap table + GFast copy bound per draw, mln_vk.c gmem_prepare).
    // Before, these were left at 0: every LDG/STG was out of range and read zero (BOTW's UI text is drawn by a vertex
    // shader that reads its glyph vertices from the heap that way -> no text on the title screen).
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_gmem_map_all = true;
    ShaderInfo *si = maxwell_translate_bounded((const uint8_t *)(uintptr_t)code, max_size, csize, stage, &k);
    if (si && out_gmemf)
        *out_gmemf = (uint8_t)((si->uses_gmem_map ? 1u : 0u) | (si->uses_gmem_store ? 2u : 0u) | (si->uses_gmem ? 4u : 0u));
    if (!si || !si->msl) {
        if (si) { LOG("[mln] shader translate failed stage=%d code=%llx: %s\n", stage, (unsigned long long)code,
                      si->error[0] ? si->error : "?"); maxwell_free(si); }
        else LOG("[mln] shader translate failed stage=%d code=%llx: null result\n", stage, (unsigned long long)code);
        return 0;
    }
    size_t nwords = 0;
    uint64_t hash = 0;
    uint32_t *spv = vk_glsl_to_spirv_ex(si->msl, stage, stage == STAGE_VERTEX ? "vs" : "fs", &nwords, &hash);
    if (!spv || !nwords) {
        LOG("[mln] shader glsl->spirv failed stage=%d code=%llx\n", stage, (unsigned long long)code);
        maxwell_free(si);
        return 0;
    }
    VkShaderModule mod = vk_module(spv, nwords);
    if (!mod) {
        free(spv);
        maxwell_free(si);
        return 0;
    }
    VkBindingInfo bi[MLN_SHADER_MAX_BINDS];
    int nb = vk_reflect(spv, nwords, bi, MLN_SHADER_MAX_BINDS);
    if (nb > MLN_SHADER_MAX_BINDS) nb = MLN_SHADER_MAX_BINDS;
    for (int i = 0; i < nb; i++) { binds[i].set = bi[i].set; binds[i].binding = bi[i].binding; binds[i].type = (uint32_t)bi[i].type; }
    *nbinds = nb;
    *out_mod = (uint64_t)(uintptr_t)mod;
    *out_outmask = si->out_mask;
    *out_attrmask = si->attr_mask;
    *out_cbufmask = si->cbuf_mask;
    *out_ntex = (uint32_t)(si->ntex < 0 ? 0 : si->ntex);
    // b63: retain what the descriptor binder needs to resolve each binding to the nvn state (legacy cbuf_info /
    // texture_info semantics): constant buffer sizes, texture unit slot from handle_offset, bindless cbuf source.
    if (out_cbuf_size) memcpy(out_cbuf_size, si->cbuf_size, 18 * sizeof(uint32_t));
    if (texsrc) {
        int nt = si->ntex < 0 ? 0 : si->ntex;
        uint32_t nbindless = 0;
        for (int i = 0; i < MLN_SHADER_MAX_TEX; i++) {
            memset(&texsrc[i], 0, sizeof texsrc[i]);
            if (i >= nt) continue;
            const ShaderTexture *t = &si->tex[i];
            MlnShaderTexSrc *d = &texsrc[i];
            int slot = ((int)t->handle_offset - 0x20) / 8;
            d->slot = (!t->bindless && slot >= 0 && slot < 32) ? (uint16_t)slot : (uint16_t)0xffff;
            d->bindless = t->bindless ? 1 : 0;
            d->type = t->type;
            d->cbuf = (uint8_t)t->bindless_cbuf;
            d->off = t->bindless_offset;
            nbindless += t->bindless ? 1u : 0u;
        }
        static uint32_t nblogs;
        if (nbindless && nblogs++ < 12)
            LOG("[mln] %s code=%llx: %d textures, %u bindless (handle read from a cbuf)\n", stage == STAGE_VERTEX ? "vs" : "fs",
                (unsigned long long)code, nt, nbindless);
    }
    free(spv);
    maxwell_free(si);
    return 1;
}

const MlnShaderPair *mlnShaderPair(uint64_t vs_code, uint32_t vs_max, uint32_t vs_csize, uint64_t vs_const_addr,
                                   uint32_t vs_const_size, uint64_t fs_code, uint32_t fs_max, uint32_t fs_csize,
                                   uint64_t fs_const_addr, uint32_t fs_const_size, uint64_t flags) {
    // Only the conventions this target uses are part of the key; the code block addresses + cbuf sizes identify a
    // program pair.  (vs_max is a fixed window; kept out of the key like before.)
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; i < g_npairs; i++) {
        if (g_pairs[i].vs_code == vs_code && g_pairs[i].fs_code == fs_code && g_pairs[i].flags == flags &&
            g_pairs[i].vs_csize == vs_csize && g_pairs[i].fs_csize == fs_csize) {
            pthread_mutex_unlock(&g_lock);
            return &g_pairs[i];
        }
    }
    if (g_npairs == g_cpairs) {
        uint32_t cap = g_cpairs ? g_cpairs * 2 : 256;
        MlnShaderPair *n = (MlnShaderPair *)realloc(g_pairs, (size_t)cap * sizeof(MlnShaderPair));
        if (!n) { g_nfail++; pthread_mutex_unlock(&g_lock); return NULL; }
        g_pairs = n; g_cpairs = cap;
    }
    MlnShaderPair *p = &g_pairs[g_npairs];
    memset(p, 0, sizeof *p);
    p->vs_code = vs_code; p->fs_code = fs_code; p->flags = flags; p->vs_csize = vs_csize; p->fs_csize = fs_csize;
    p->vs_const_addr = vs_const_addr; p->vs_const_size = vs_const_size;
    p->fs_const_addr = fs_const_addr; p->fs_const_size = fs_const_size;
    int okv = compile_stage(vs_code, vs_max, vs_csize, STAGE_VERTEX, 0, flags, &p->vs_mod, &p->vs_out_mask, &p->vs_attr_mask,
                            &p->vs_cbuf_mask, p->vs_cbuf_size, &p->vs_ntex, p->vs_binds, &p->vs_nbinds, p->vs_tex, &p->vs_gmemf);
    uint32_t fs_attr_mask = 0;
    int okf = okv && compile_stage(fs_code, fs_max, fs_csize, STAGE_FRAGMENT, p->vs_out_mask, flags, &p->fs_mod, &p->fs_out_mask,
                                   &fs_attr_mask, &p->fs_cbuf_mask, p->fs_cbuf_size, &p->fs_ntex, p->fs_binds, &p->fs_nbinds,
                                   p->fs_tex, &p->fs_gmemf);
    {
        static uint32_t nlog;
        if (nlog++ < 24)
            LOG("[mln] shader pair #%u vs=%llx(%u) fs=%llx(%u) flags=%llx ok=%d/%d binds=%d/%d gmem=%x/%x\n", nlog,
                (unsigned long long)vs_code, vs_csize, (unsigned long long)fs_code, fs_csize, (unsigned long long)flags, okv, okf,
                p->vs_nbinds, p->fs_nbinds, p->vs_gmemf, p->fs_gmemf);
    }
    // (the fragment's attr_mask is not kept: only the binding reflection and the masks the pipeline needs are)
    p->state = (okv && okf) ? 1 : 2;
    if (p->state != 1) g_nfail++;
    g_npairs++;
    pthread_mutex_unlock(&g_lock);
    return p;
}

uint32_t mlnShaderPairCount(void) { return g_npairs; }
uint32_t mlnShaderFailCount(void) { return g_nfail; }