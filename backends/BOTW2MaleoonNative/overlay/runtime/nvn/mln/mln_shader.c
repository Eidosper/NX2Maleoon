// MLN shader/program cache: see mln_shader.h.  The translator is not re-entrant (its internal string ring), so all
// MLN translation goes through one mutex of our own.
//
// b51: the cache is no longer a fixed 512-entry array (BOTW's overworld has more shader pairs than that: past the cap
// every new pair failed and its draws were dropped); it grows.  The ShaderKey now carries the platform conventions
// legacy's translator uses on this target: flip_y = (window origin mode == 0), depth_minus_one = (depth mode == 0,
// the default when the game never calls nvnDeviceSetDepthMode: NVN clip z in [-1,1]), and attr_kind per attribute
// (float / sint / uint inputs), which the vertex shader input declarations need.
#include "mln_shader.h"
#include "mln_maleoon.h"
#include "../vulkan/vk.h"
#include "../vulkan/shaders.h"
#include "../maxwell/shader.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <fcntl.h>
#include <unistd.h>

// b83: without a prototype the call returns int and the pointer gets truncated to 32 bits (crash at first use)
extern const char *rt_data_root(void);
// b619: direct-backend switch (mln_maleoon.cpp); the vertex textureSize table rewrite is for the MLN direct renderer only
int mlnDirectShadowEnabled(void);
int mln_gfx_mode_direct(void);  // b680: mln_backend.c: 1 only in mln mode (direct Maleoon lowering)

// b79: LARECOMP_MLN_SAVE_GLSL=1 dumps every translated MLN shader's GLSL into <rt_data_root()>/build/glsl/<code>_<vs|fs>.glsl
// (same layout/name as legacy exec.c save_glsl, so the legacy dump tooling works)
static void mln_save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_MLN_SAVE_GLSL") || !src) return;
    static int ndump;
    if (ndump == 0) LOG("[mln] dumpglsl: enabled, first shader\n");
    const char *root = rt_data_root();
    if (!root || !root[0]) { if (ndump == 0) LOG("[mln] dumpglsl: no data root\n"); return; }
    // b84: the key passdbg uses (FNV-1a over code+0x30..+0x230), so dump files match passdbg's fs/vs keys
    uint64_t key = 0;
    if (addr) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)(addr + 0x30);
        uint64_t h = 1469598103934665603ull;
        for (int i = 0; i < 0x200; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
        key = h;
    }
    char *path = malloc(4096);
    if (!path) return;
    snprintf(path, 4096, "%s/build", root); mkdir(path, 0755);
    snprintf(path, 4096, "%s/build/glsl", root); mkdir(path, 0755);
    snprintf(path, 4096, "%s/build/glsl/%08llx_%s.glsl", root, (unsigned long long)(key >> 32), suffix);
    if (ndump < 4) LOG("[mln] dumpglsl #%d key=%016llx addr=%llx %s\n", ndump, (unsigned long long)key, (unsigned long long)addr, suffix);
    size_t len = 0;
    while (len < (8u << 20) && src[len]) len++;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { size_t off = 0; while (off < len) { ssize_t w = write(fd, src + off, len - off); if (w <= 0) break; off += (size_t)w; } close(fd); }
    else if (ndump < 4) LOG("[mln] dumpglsl #%d open failed\n", ndump);
    free(path);
    ndump++;
}

// b99: LARECOMP_MLN_GLSLDBG=<stage>:<key8hex>:<mode>[,...] patches the translated GLSL of one shader (key = the same
// FNV passdbg uses, see mln_save_glsl) to bisect MLN-only rendering faults on the device:
//   fs magenta  -> output opaque magenta everywhere, no discard (does the draw cover its quad at all?)
//   fs mask     -> output (sampled alpha) as grey, no discard (what does the atlas sample return?)
//   fs uv       -> output (v1.x, v1.y, v1.z) (are the varyings wired?)
//   vs fullscreen -> gl_Position = fullscreen quad (does the vertex stage / pipeline work at all?)
//   vs posn     -> gl_Position = vec4(a0.xy*2-1, 0, 1) (does the vertex input reach the shader?)
//   vs pos      -> gl_Position = raw a0 local pos mapped to centre (b134; is the vertex stream/IB shape sane?)
//   vs skin     -> straight-line 3-influence LBS (a6[0..2]/a4[0..2]) + cb3 view/proj (b134; b128 版误把 a4[3]=1.0 当第4个权重)
//   vs skin4    -> same with 4 influences (a6[0..3]/a4[0..3]) for 4-bone VS like 7324d87d
//   vs skin2    -> same with 2 influences (a6[0..1]/a4[0..1]) for 2-bone VS like ba59e0d6/d1a6084b/3697ec06 (b136)
//   vs skin1    -> 1 influence, weight 1.0, only a6[0] (no a4 input in those VS: 8f413222/68a3fa64/033e5a61) (b136)
//   vs skin8    -> 8 influences: (a4[0..3],a6[0..3]) + (a5[0..3],a7[0..3]) for 7324d87d/f65d0f66/93704614 (b137; skin4/skin1 以前对这些是错的)
//   vs nofma    -> #define fma(a,b,c) ((a)*(b)+(c))  (b139: is Maleoon's fma/codegen what breaks the 4-infl loop shaders?)
//   vs noprecise-> strip invariant/precise on gl_Position (b139)
//   vs tailfix  -> phase-A result (r21,r20,r17) + straight-line cb3 projection (b139: phase A wrong, or only the tail?)
//   vs skin4cbr -> skin4 but cb6 read through the cbr() macro like the translated code (b139: cbr indexing form?)
//   vs pafix    -> overwrite phase-A regs (r21,r20,r17) with probe LBS, keep translated tail (b139: phase A vs tail)
//   vs nouadd   -> #define uaddCarry(a,b,c) plain add (b139: loop counters)
//   vs noswitch -> state machine switch(pc) rewritten as if/else-if chain (b141: switch-in-for miscompiled?)
//   vs vecfix   -> gl_Position[0..3] component writes -> float gpx_..gpw_ + one vec4 assignment (b142: component writes broken?)
//   vs showpa   -> gl_Position mapped around the clean-LBS world pos (-1063,250.3,1832): shows what phase A produced (b142)
static char *glsl_dbg_replace(const char *src, const char *from, const char *to) {
    size_t fl = strlen(from), tl = strlen(to);
    size_t n = 0;
    const char *p = src;
    while ((p = strstr(p, from)) != NULL) { n++; p += fl; }
    if (!n) return NULL;
    size_t sl = strlen(src);
    char *out = (char *)malloc(sl + n * (tl > fl ? tl - fl : 0) + 1);
    if (!out) return NULL;
    char *o = out;
    p = src;
    const char *q;
    while ((q = strstr(p, from)) != NULL) {
        size_t c = (size_t)(q - p);
        memcpy(o, p, c); o += c;
        memcpy(o, to, tl); o += tl;
        p = q + fl;
    }
    strcpy(o, p);
    return out;
}
static char *glsl_dbg_chain(char *cur, const char *from, const char *to) {
    if (!cur) return NULL;
    char *nx = glsl_dbg_replace(cur, from, to);
    if (nx) { free(cur); return nx; }
    return cur;
}
static int glsl_dbg_line_has(const char *L, size_t len, const char *needle) {
    size_t nl2 = strlen(needle);
    for (size_t k = 0; k + nl2 <= len; k++) if (!memcmp(L + k, needle, nl2)) return 1;
    return 0;
}
// b141: rewrite the translator's pc state machine
//   for (guard...) { switch (pc) { case Nu: ... default: exit_now = true; break; } if (exit_now) break; }
// into an equivalent if/else-if chain (fall-through points get an explicit `pc = next; continue;`).
// Hypothesis: Maleoon's driver miscompiles the giant switch-in-for (jump table / liveness across cases).
static char *glsl_dbg_noswitch(const char *src) {
    const char *sw = strstr(src, "  switch (pc) {\n");
    if (!sw) return NULL;
    size_t n = 0;
    const char *q = src;
    while ((q = strchr(q, '\n')) != NULL) { n++; q++; }
    const char **ls = (const char **)malloc(sizeof(char *) * (n + 2));
    size_t *ll = (size_t *)malloc(sizeof(size_t) * (n + 2));
    if (!ls || !ll) { free(ls); free(ll); return NULL; }
    size_t nl = 0;
    const char *p = src;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p + 1) : strlen(p);
        ls[nl] = p; ll[nl] = len; nl++;
        p += len;
        if (!e) break;
    }
    size_t cap = strlen(src) * 2 + 65536;
    char *out = (char *)malloc(cap);
    if (!out) { free(ls); free(ll); return NULL; }
    size_t o = 0;
    int state = 0, first = 1, skip_close = 0;
    for (size_t i = 0; i < nl; i++) {
        const char *L = ls[i]; size_t len = ll[i];
        if (state == 0) {
            if (L == sw) { state = 1; continue; }
            memcpy(out + o, L, len); o += len; continue;
        }
        if (state == 2) {
            if (skip_close) {  // drop the original `  }` that closed the switch
                skip_close = 0;
                if (glsl_dbg_line_has(L, len, "}") && !glsl_dbg_line_has(L, len, ";" ) ) continue;
            }
            memcpy(out + o, L, len); o += len; continue;
        }
        if (len > 9 && !strncmp(L, "  case ", 7) && L[len - 2] == ':') {
            const char *tok = L + 7; size_t tl = len - 2 - 7;
            if (!first) {
                int term = 0;
                size_t j = i;
                while (j > 0) { j--; if (ll[j] > 1) { term = glsl_dbg_line_has(ls[j], ll[j], "continue;") || glsl_dbg_line_has(ls[j], ll[j], "break;"); break; } }
                if (!term) {
                    o += (size_t)snprintf(out + o, cap - o, "    pc = %.*s; continue;\n", (int)tl, tok);
                }
            }
            o += (size_t)snprintf(out + o, cap - o, "  %sif (pc == %.*s) {\n", first ? "" : "} else ", (int)tl, tok);
            first = 0;
            continue;
        }
        if (len > 10 && !strncmp(L, "  default:", 10)) {
            o += (size_t)snprintf(out + o, cap - o, "  } else {\n    exit_now = true;\n  }\n");
            state = 2; skip_close = 1;
            continue;
        }
        memcpy(out + o, L, len); o += len;
    }
    free(ls); free(ll);
    out[o] = 0;
    return out;
}
static char *glsl_dbg_patch(const char *src, int stage, uint64_t code) {
    const char *e = getenv("LARECOMP_MLN_GLSLDBG");
    if (!e || !*e || !src) return NULL;
    const uint8_t *p8 = (const uint8_t *)(uintptr_t)(code + 0x30);
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 0x200; i++) { h ^= p8[i]; h *= 0x100000001B3ull; }
    uint32_t want = (uint32_t)(h >> 32);
    const char *st = stage == STAGE_VERTEX ? "vs" : "fs";
    char *cur = NULL;
    const char *s = e;
    while (*s) {
        while (*s == ',' || *s == ' ') s++;
        const char *ep = s;
        while (*ep && *ep != ',') ep++;
        // token: stage:key8:mode
        char tok[128];
        size_t tl = (size_t)(ep - s);
        if (tl > 0 && tl < sizeof tok) {
            memcpy(tok, s, tl); tok[tl] = 0;
            char *c1 = strchr(tok, ':');
            if (c1) {
                *c1 = 0;
                char *c2 = strchr(c1 + 1, ':');
                if (c2) {
                    *c2 = 0;
                    uint32_t key = (uint32_t)strtoul(c1 + 1, NULL, 16);
                    const char *mode = c2 + 1;
                    if (!strcmp(tok, st) && key == want) {
                        if (!strcmp(st, "fs")) {
                            if (!strcmp(mode, "dbg")) {
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "void main() {",
                                                     "void main() { { c0 = vec4(clamp(v0.x,0.0,1.0), clamp(v0.y,0.0,1.0), clamp(v0.z,0.0,1.0), 1.0); return; }");
                            } else if (!strcmp(mode, "magenta")) {
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "discard;", ";");
                                cur = glsl_dbg_chain(cur, "c0[0] = as_f(r0);", "c0[0] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c0[1] = as_f(r1);", "c0[1] = 0.0;");
                                cur = glsl_dbg_chain(cur, "c0[2] = as_f(r2);", "c0[2] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c0[3] = as_f(r3);", "c0[3] = 1.0;");
                                // b229: FS tail ltint block re-tints c0.rgb after the overrides (916ac5ca water has it; without this magenta turns dark)
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            } else if (!strcmp(mode, "mask")) {
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "discard;", ";");
                                cur = glsl_dbg_chain(cur, "c0[0] = as_f(r0);", "c0[0] = as_f(r3);");
                                cur = glsl_dbg_chain(cur, "c0[1] = as_f(r1);", "c0[1] = as_f(r3);");
                                cur = glsl_dbg_chain(cur, "c0[2] = as_f(r2);", "c0[2] = as_f(r3);");
                                cur = glsl_dbg_chain(cur, "c0[3] = as_f(r3);", "c0[3] = 1.0;");
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            } else if (!strcmp(mode, "uv")) {
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "discard;", ";");
                                cur = glsl_dbg_chain(cur, "c0[0] = as_f(r0);", "c0[0] = as_f(as_u(v1[0]));");
                                cur = glsl_dbg_chain(cur, "c0[1] = as_f(r1);", "c0[1] = as_f(as_u(v1[1]));");
                                cur = glsl_dbg_chain(cur, "c0[2] = as_f(r2);", "c0[2] = as_f(as_u(v1[2]));");
                                cur = glsl_dbg_chain(cur, "c0[3] = as_f(r3);", "c0[3] = 1.0;");
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            } else if (!strcmp(mode, "texprobe")) {
                                // b489: right after the atlas sample -> R = sampled alpha, G = sampled red,
                                // B = layer-count code (0.25 = 1 layer, 0.5 = 0 layers, 0.75 = other)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "r3 = as_u(t[3]);",
                                                     "r3 = as_u(t[3]);\n      { ivec3 tsz_ = tsize0(0); c0 = vec4(t[3], t[0], (tsz_.z == 1) ? 0.25 : ((tsz_.z == 0) ? 0.5 : 0.75), 1.0); return; }");
                            } else if (!strcmp(mode, "texlod")) {
                                // b489: explicit textureLod(..., 0.0) at the interpolated uv, layer 0 (no implicit LOD)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "r2 = uint(clamp(roundEven(uintBitsToFloat(r6)), 0.0f, 65535.0f));",
                                                     "r2 = uint(clamp(roundEven(uintBitsToFloat(r6)), 0.0f, 65535.0f));\n      { vec4 tl_ = textureLod(t0, vec3(uintBitsToFloat(r3), uintBitsToFloat(r0), 0.0), 0.0); c0 = vec4(tl_[3], tl_[0], 1.0, 1.0); return; }");
                            } else if (!strcmp(mode, "m2")) {
                                // b546: constant output, same SPIR-V structure/bindings as the original (no ltint rewrite -> layout unchanged).
                                // Does the 480 MRT2 pipeline write AT ALL when the FS result no longer depends on the math?
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "c0[0] = as_f(r0);", "c0[0] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c0[1] = as_f(r1);", "c0[1] = 0.0;");
                                cur = glsl_dbg_chain(cur, "c0[2] = as_f(r2);", "c0[2] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c0[3] = as_f(r3);", "c0[3] = 1.0;");
                            } else if (!strcmp(mode, "m3")) {
                                // b546: cb3 read-back probe: write cb3[0][0] / cb3[1][3] / cb3[1][0] straight to c0 (bitcast identity,
                                // 8-bit readback of the HDR buffer is approximate but "nonzero" vs "zero" is decisive).
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "c0[0] = as_f(r0);", "c0[0] = uintBitsToFloat(cb3[0][0]);");
                                cur = glsl_dbg_chain(cur, "c0[1] = as_f(r1);", "c0[1] = uintBitsToFloat(cb3[1][3]);");
                                cur = glsl_dbg_chain(cur, "c0[2] = as_f(r2);", "c0[2] = uintBitsToFloat(cb3[1][0]);");
                                cur = glsl_dbg_chain(cur, "c0[3] = as_f(r3);", "c0[3] = 1.0;");
                            } else if (!strcmp(mode, "m4")) {
                                // b547: dump the sampled texture (before the math) straight to c0
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "r0 = as_u(t[0]);",
                                                     "c0 = vec4(t[0], t[1], t[2], t[3]); return;\n      r0 = as_u(t[0]);");
                            } else if (!strcmp(mode, "at05")) {
                                // b623: override the foliage alpha-test threshold (cb7[38][1]) with a literal 0.5 (CB value probe)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "uintBitsToFloat(cb7[38][1])", "(0.5f)");
                            } else if (!strcmp(mode, "at005")) {
                                // b629: threshold sweep: 0.05 (how much of the card passes if the threshold is tiny?)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "uintBitsToFloat(cb7[38][1])", "(0.05f)");
                            } else if (!strcmp(mode, "at025")) {
                                // b629: threshold sweep: 0.25
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "uintBitsToFloat(cb7[38][1])", "(0.25f)");
                            } else if (!strcmp(mode, "atneg")) {
                                // b630: threshold -1.0 => the alpha-test discard can never trigger (isolates discard vs shading)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "uintBitsToFloat(cb7[38][1])", "(-1.0f)");
                            } else if (!strcmp(mode, "lod0")) {
                                // b627: force the foliage alpha sample to explicit LOD 0 (diagnose implicit-LOD/mip averaging)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "vec4 t = texture(t0, vec2(uintBitsToFloat(r15), uintBitsToFloat(r17)));",
                                                     "vec4 t = textureLod(t0, vec2(uintBitsToFloat(r15), uintBitsToFloat(r17)), 0.0);");
                            } else if (!strcmp(mode, "uvs2")) {
                                // b627: scale the foliage UVs x2 (diagnose UV scale / tiling mismatch)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "vec2(uintBitsToFloat(r15), uintBitsToFloat(r17))",
                                                     "(vec2(uintBitsToFloat(r15), uintBitsToFloat(r17)) * 2.0)");
                            } else if (!strcmp(mode, "aout")) {
                                // b628: visualize the sampled t0 alpha (whole card, no discard): write alpha to all MRT outputs
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "r0 = as_u(t[3]);",
                                                     "r0 = as_u(t[3]);\n      { float av_ = uintBitsToFloat(r0); c0 = vec4(av_, av_, av_, 1.0); c1 = vec4(av_, av_, av_, 1.0); c3 = vec4(av_, av_, av_, 1.0); return; }");
                            } else if (!strcmp(mode, "c1yneg")) {
                                // b638: no-discard + paint c1 yellow => shows the full geometric coverage of the main pass
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "uintBitsToFloat(cb7[38][1])", "(-1.0f)");
                                cur = glsl_dbg_chain(cur, "c1[0] = as_f(r4);", "c1[0] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c1[1] = as_f(r5);", "c1[1] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c1[2] = as_f(r6);", "c1[2] = 0.0;");
                            } else if (!strcmp(mode, "c1y")) {
                                // b636: paint MRT c1 yellow (keep c0/c3) -> which G-buffer channel carries the foliage color?
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "c1[0] = as_f(r4);", "c1[0] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c1[1] = as_f(r5);", "c1[1] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c1[2] = as_f(r6);", "c1[2] = 0.0;");
                            } else if (!strcmp(mode, "c3m")) {
                                // b636: paint MRT c3 magenta (keep c0/c1)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "c3[0] = as_f(r8);", "c3[0] = 1.0;");
                                cur = glsl_dbg_chain(cur, "c3[1] = as_f(r9);", "c3[1] = 0.0;");
                                cur = glsl_dbg_chain(cur, "c3[2] = as_f(r10);", "c3[2] = 1.0;");
                            } else if (!strcmp(mode, "t1v")) {
                                // b631: visualize sampled t1 (r2,r3 = t1.rg) to all MRT outputs
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "r3 = as_u(t[1]);",
                                                     "r3 = as_u(t[1]);\n      { vec3 q_ = clamp(vec3(uintBitsToFloat(r2), uintBitsToFloat(r3), 0.0), 0.0, 1.0); c0 = vec4(q_, 1.0); c1 = vec4(q_, 1.0); c3 = vec4(q_, 1.0); return; }");
                            } else if (!strcmp(mode, "t2v")) {
                                // b631: visualize sampled t2 (r0,r1,r8 = t2.rgb) to all MRT outputs
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "r8 = as_u(t[2]);",
                                                     "r8 = as_u(t[2]);\n      { vec3 q_ = clamp(vec3(uintBitsToFloat(r0), uintBitsToFloat(r1), uintBitsToFloat(r8)), 0.0, 1.0); c0 = vec4(q_, 1.0); c1 = vec4(q_, 1.0); c3 = vec4(q_, 1.0); return; }");
                            } else if (!strcmp(mode, "t3v")) {
                                // b631: visualize sampled t3 (r4,r5,r6 = t3.rgb, RGBA32F) compressed x/(1+|x|)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "r6 = as_u(t[2]);",
                                                     "r6 = as_u(t[2]);\n      { vec3 q_ = vec3(uintBitsToFloat(r4), uintBitsToFloat(r5), uintBitsToFloat(r6)); q_ = q_ / (1.0 + abs(q_)); c0 = vec4(q_, 1.0); c1 = vec4(q_, 1.0); c3 = vec4(q_, 1.0); return; }");
                            } else if (!strcmp(mode, "t1dbg") || !strcmp(mode, "t1lod0")) {
                                // b588: dump the SECOND sampler (t1 = D207 bloom pyramid) to c0.  No early return
                                // (early return inside the do{}while produced an all-zero frame on Maleoon): keep the
                                // original flow and override the final outputs from a dbg_t1 temp.
                                int lod0 = !strcmp(mode, "t1lod0");
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "uint r0 = 0u;",
                                                     "uint r0 = 0u; vec3 dbg_t1 = vec3(0.0);");
                                if (lod0)
                                    cur = glsl_dbg_chain(cur, "r2 = as_u(t[0]);",
                                                         "{ vec4 tv_ = textureLod(t1, vec2(uintBitsToFloat(r4), uintBitsToFloat(r5)), 0.0); dbg_t1 = vec3(tv_[0], tv_[1], tv_[2]); }\n      r2 = as_u(t[0]);");
                                else
                                    cur = glsl_dbg_chain(cur, "r2 = as_u(t[0]);",
                                                         "dbg_t1 = vec3(t[0], t[1], t[2]);\n      r2 = as_u(t[0]);");
                                cur = glsl_dbg_chain(cur, "c0[0] = as_f(r0);\n  c0[1] = as_f(r1);\n  c0[2] = as_f(r2);\n  c0[3] = as_f(r3);",
                                                     "c0[0] = clamp(dbg_t1.x, 0.0, 1e6) / (1.0 + clamp(dbg_t1.x, 0.0, 1e6));\n  c0[1] = clamp(dbg_t1.y, 0.0, 1e6) / (1.0 + clamp(dbg_t1.y, 0.0, 1e6));\n  c0[2] = clamp(dbg_t1.z, 0.0, 1e6) / (1.0 + clamp(dbg_t1.z, 0.0, 1e6));\n  c0[3] = 1.0f;");
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            } else if (!strcmp(mode, "m5")) {
                                // b547: constant texture (100,100,100,0) -> run the real math on known input
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "vec4 t = texture(t0, vec2(uintBitsToFloat(r2), uintBitsToFloat(r3)));",
                                                     "vec4 t = vec4(100.0, 100.0, 100.0, 0.0);");
                            } else if (!strcmp(mode, "m6")) {
                                // b547: intermediates: R = luma r6, G = saturate factor r7, B = scale r10
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "c0[0] = as_f(r0);", "c0[0] = uintBitsToFloat(r6);");
                                cur = glsl_dbg_chain(cur, "c0[1] = as_f(r1);", "c0[1] = uintBitsToFloat(r7);");
                                cur = glsl_dbg_chain(cur, "c0[2] = as_f(r2);", "c0[2] = uintBitsToFloat(r10);");
                                cur = glsl_dbg_chain(cur, "c0[3] = as_f(r3);", "c0[3] = 1.0;");
                            } else if (!strcmp(mode, "p0dbg")) {
                                // b696: 0f68c27d probe: c0 = (p0, t8.x, cb1[2][3], 1); c1 = magenta (coverage marker); c2/c3 untouched.
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  uint r0 = 0u;",
                                                     "  uint r0 = 0u;\n  float dbg0 = 0.0; float dbg1 = 0.0; float dbg2 = 0.0;");
                                cur = glsl_dbg_chain(cur, "p0 = cmp && pp;",
                                                     "p0 = cmp && pp; dbg0 = p0 ? 1.0 : 0.0; dbg1 = uintBitsToFloat(r27); dbg2 = uintBitsToFloat(cb1[2][3]);");
                                cur = glsl_dbg_chain(cur,
                                    "  c0[0] = as_f(r0);\n  c0[1] = as_f(r1);\n  c0[2] = as_f(r2);\n  c0[3] = as_f(r3);\n  c1[0] = as_f(r4);\n  c1[1] = as_f(r5);\n  c1[2] = as_f(r6);\n  c1[3] = as_f(r7);",
                                    "  c0[0] = dbg0;\n  c0[1] = clamp(dbg1, 0.0, 1.0);\n  c0[2] = clamp(dbg2, 0.0, 1.0);\n  c0[3] = 1.0;\n  c1[0] = 1.0;\n  c1[1] = 0.0;\n  c1[2] = 1.0;\n  c1[3] = 1.0;");
                            } else if (!strcmp(mode, "c2p")) {
                                // b702: b481157a c2 (ly0) base/factor numeric probe.
                                // c0(RGBA8 clamp) = (base0 r28@460, base1 r41@463, base2 r26@468, 1)
                                // c1(f122) = (r34 weight@450, r27 depth scalar, t8.y, cb4[1][3])
                                // c2(f122) = (r40@381, r39@387, r21@460, r6@460)
                                // c3(f122) = (t5.x LUT, t5.y, t5.z)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  uint r0 = 0u;",
                                    "  uint r0 = 0u;\n  float d0_=0.0,d1_=0.0,d2_=0.0,d3_=0.0,d4_=0.0,d5_=0.0,d6_=0.0,d7_=0.0,d8_=0.0,d9_=0.0,d10_=0.0,d11_=0.0,d12_=0.0,d13_=0.0;");
                                cur = glsl_dbg_chain(cur, "      r45 = as_u(t[2]);\n    }",
                                    "      r45 = as_u(t[2]);\n    }\n    d11_ = uintBitsToFloat(r0); d12_ = uintBitsToFloat(r1); d13_ = uintBitsToFloat(r45);");
                                cur = glsl_dbg_chain(cur, "    r34 = floatBitsToUint(saturate(fma(uintBitsToFloat(r27), uintBitsToFloat(cb1[0][2]), (-uintBitsToFloat(r34)))));",
                                    "    r34 = floatBitsToUint(saturate(fma(uintBitsToFloat(r27), uintBitsToFloat(cb1[0][2]), (-uintBitsToFloat(r34)))));\n    d0_ = uintBitsToFloat(r34); d1_ = uintBitsToFloat(r27);");
                                cur = glsl_dbg_chain(cur, "    r28 = floatBitsToUint(fma(uintBitsToFloat(r34), uintBitsToFloat(r40), uintBitsToFloat(r39)));",
                                    "    r28 = floatBitsToUint(fma(uintBitsToFloat(r34), uintBitsToFloat(r40), uintBitsToFloat(r39)));\n    d2_ = uintBitsToFloat(r28); d3_ = uintBitsToFloat(r40); d4_ = uintBitsToFloat(r39); d9_ = uintBitsToFloat(r21); d10_ = uintBitsToFloat(r6);");
                                cur = glsl_dbg_chain(cur, "    r41 = floatBitsToUint(fma(uintBitsToFloat(r34), uintBitsToFloat(r44), uintBitsToFloat(r41)));",
                                    "    r41 = floatBitsToUint(fma(uintBitsToFloat(r34), uintBitsToFloat(r44), uintBitsToFloat(r41)));\n    d5_ = uintBitsToFloat(r41);");
                                cur = glsl_dbg_chain(cur, "    r26 = floatBitsToUint(fma(uintBitsToFloat(r34), uintBitsToFloat(r45), uintBitsToFloat(r46)));",
                                    "    r26 = floatBitsToUint(fma(uintBitsToFloat(r34), uintBitsToFloat(r45), uintBitsToFloat(r46)));\n    d6_ = uintBitsToFloat(r26);");
                                cur = glsl_dbg_chain(cur, "    r11 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(cb4[1][3])));",
                                    "    d7_ = uintBitsToFloat(r1); d8_ = uintBitsToFloat(cb4[1][3]);\n    r11 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(cb4[1][3])));");
                                cur = glsl_dbg_chain(cur,
                                    "  c0[0] = as_f(r0);\n  c0[1] = as_f(r1);\n  c0[2] = as_f(r2);\n  c0[3] = as_f(r3);",
                                    "  c0[0] = clamp(d2_, 0.0, 1.0);\n  c0[1] = clamp(d5_, 0.0, 1.0);\n  c0[2] = clamp(d6_, 0.0, 1.0);\n  c0[3] = 1.0;");
                                cur = glsl_dbg_chain(cur,
                                    "  c1[0] = as_f(r4);\n  c1[1] = as_f(r5);\n  c1[2] = as_f(r6);\n  c1[3] = as_f(r7);\n  c2[0] = as_f(r8);\n  c2[1] = as_f(r9);\n  c2[2] = as_f(r10);\n  c2[3] = as_f(r11);\n  c3[0] = as_f(r12);\n  c3[1] = as_f(r13);\n  c3[2] = as_f(r14);\n  c3[3] = as_f(r15);",
                                    "  c1[0] = d0_; c1[1] = d1_; c1[2] = d7_; c1[3] = d8_;\n  c2[0] = d3_; c2[1] = d4_; c2[2] = d9_; c2[3] = d10_;\n  c3[0] = d11_; c3[1] = d12_; c3[2] = d13_; c3[3] = 1.0;");
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            } else if (!strcmp(mode, "c2q")) {
                                // b702: 0d9a9bac c2 probe. c0 = (base0 r37@455, base1 r35@452, base2 r24@518, 1)
                                // c1(f122) = (r17 factor, t8.y@445, result0 r22@455, result1 r9@452)
                                // c2(f122) = (result2 r24@518, t8.x, t8.y)
                                // c3(f122) = (cb4[1][0..3])
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  uint r0 = 0u;",
                                    "  uint r0 = 0u;\n  float d0_=0.0,d1_=0.0,d2_=0.0,d3_=0.0,d4_=0.0,d5_=0.0,d6_=0.0,d7_=0.0,d8_=0.0,d9_=0.0;");
                                cur = glsl_dbg_chain(cur, "    { vec4 t = texture(t8, vec2(uintBitsToFloat(r7), uintBitsToFloat(r6)));\n      r6 = as_u(t[0]);\n      r7 = as_u(t[1]);\n    }",
                                    "    { vec4 t = texture(t8, vec2(uintBitsToFloat(r7), uintBitsToFloat(r6)));\n      r6 = as_u(t[0]);\n      r7 = as_u(t[1]);\n    }\n    d8_ = uintBitsToFloat(r6); d9_ = uintBitsToFloat(r7);");
                                cur = glsl_dbg_chain(cur, "    r17 = floatBitsToUint((uintBitsToFloat(r7) * uintBitsToFloat(cb4[1][3])));",
                                    "    d1_ = uintBitsToFloat(r7);\n    r17 = floatBitsToUint((uintBitsToFloat(r7) * uintBitsToFloat(cb4[1][3])));\n    d0_ = uintBitsToFloat(r17);");
                                cur = glsl_dbg_chain(cur, "    r9 = floatBitsToUint(fma(uintBitsToFloat(r35), uintBitsToFloat(r9), uintBitsToFloat(r35)));",
                                    "    d3_ = uintBitsToFloat(r35);\n    r9 = floatBitsToUint(fma(uintBitsToFloat(r35), uintBitsToFloat(r9), uintBitsToFloat(r35)));\n    d5_ = uintBitsToFloat(r9);");
                                cur = glsl_dbg_chain(cur, "    r22 = floatBitsToUint(fma(uintBitsToFloat(r37), uintBitsToFloat(r22), uintBitsToFloat(r37)));",
                                    "    d2_ = uintBitsToFloat(r37);\n    r22 = floatBitsToUint(fma(uintBitsToFloat(r37), uintBitsToFloat(r22), uintBitsToFloat(r37)));\n    d6_ = uintBitsToFloat(r22);");
                                cur = glsl_dbg_chain(cur, "    r24 = floatBitsToUint(fma(uintBitsToFloat(r24), uintBitsToFloat(r30), uintBitsToFloat(r24)));",
                                    "    d4_ = uintBitsToFloat(r24);\n    r24 = floatBitsToUint(fma(uintBitsToFloat(r24), uintBitsToFloat(r30), uintBitsToFloat(r24)));\n    d7_ = uintBitsToFloat(r24);");
                                cur = glsl_dbg_chain(cur,
                                    "  c0[0] = as_f(r0);\n  c0[1] = as_f(r1);\n  c0[2] = as_f(r2);\n  c0[3] = as_f(r3);",
                                    "  c0[0] = clamp(d2_, 0.0, 1.0);\n  c0[1] = clamp(d3_, 0.0, 1.0);\n  c0[2] = clamp(d4_, 0.0, 1.0);\n  c0[3] = 1.0;");
                                cur = glsl_dbg_chain(cur,
                                    "  c1[0] = as_f(r4);\n  c1[1] = as_f(r5);\n  c1[2] = as_f(r6);\n  c1[3] = as_f(r7);\n  c2[0] = as_f(r8);\n  c2[1] = as_f(r9);\n  c2[2] = as_f(r10);\n  c2[3] = as_f(r11);\n  c3[0] = as_f(r12);\n  c3[1] = as_f(r13);\n  c3[2] = as_f(r14);\n  c3[3] = as_f(r15);",
                                    "  c1[0] = d0_; c1[1] = d1_; c1[2] = d5_; c1[3] = d6_;\n  c2[0] = d7_; c2[1] = d8_; c2[2] = d9_; c2[3] = 1.0;\n  c3[0] = uintBitsToFloat(cb4[1][0]); c3[1] = uintBitsToFloat(cb4[1][1]); c3[2] = uintBitsToFloat(cb4[1][2]); c3[3] = uintBitsToFloat(cb4[1][3]);");
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            } else if (!strcmp(mode, "lutp")) {
                                // b704: 2781f18f (12x1 LUT generator) probe.  c0 = (t1.x sample, r4 weight, cube.x code)
                                // cube.x code: 0 = cube branch not taken, 0.25 = sampled 0.0, 0.25+0.75*v = value
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  uint r0 = 0u;",
                                    "  uint r0 = 0u;\n  float pt1_ = 0.0; float pr4_ = 0.0; float pc_ = -1.0;");
                                cur = glsl_dbg_chain(cur,
                                    "    { vec4 t = texture(t1, vec2(uintBitsToFloat(r0), uintBitsToFloat(r1)));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r2 = as_u(t[2]);\n    }",
                                    "    { vec4 t = texture(t1, vec2(uintBitsToFloat(r0), uintBitsToFloat(r1)));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r2 = as_u(t[2]);\n    }\n    pt1_ = uintBitsToFloat(r0);");
                                cur = glsl_dbg_chain(cur,
                                    "    r4 = floatBitsToUint(fma(uintBitsToFloat(r2), uintBitsToFloat(cb1[0][1]), uintBitsToFloat(r4)));",
                                    "    r4 = floatBitsToUint(fma(uintBitsToFloat(r2), uintBitsToFloat(cb1[0][1]), uintBitsToFloat(r4)));\n    pr4_ = uintBitsToFloat(r4);");
                                cur = glsl_dbg_chain(cur,
                                    "    { vec4 t = textureLod(t2, vec3(uintBitsToFloat(r0), uintBitsToFloat(r1), uintBitsToFloat(r2)), uintBitsToFloat(r3));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r3 = as_u(t[2]);\n    }",
                                    "    { vec4 t = textureLod(t2, vec3(uintBitsToFloat(r0), uintBitsToFloat(r1), uintBitsToFloat(r2)), uintBitsToFloat(r3));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r3 = as_u(t[2]);\n    }\n    pc_ = max(pc_, uintBitsToFloat(r0));");
                                cur = glsl_dbg_chain(cur,
                                    "    { vec4 t = textureLod(t2, vec3(uintBitsToFloat(r0), uintBitsToFloat(r1), uintBitsToFloat(r2)), uintBitsToFloat(r3));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r2 = as_u(t[2]);\n    }\n    r7 = cb3[5][1];",
                                    "    { vec4 t = textureLod(t2, vec3(uintBitsToFloat(r0), uintBitsToFloat(r1), uintBitsToFloat(r2)), uintBitsToFloat(r3));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r2 = as_u(t[2]);\n    }\n    pc_ = max(pc_, uintBitsToFloat(r0));\n    r7 = cb3[5][1];");
                                cur = glsl_dbg_chain(cur,
                                    "    { vec4 t = textureLod(t2, vec3(uintBitsToFloat(r0), uintBitsToFloat(r1), uintBitsToFloat(r2)), uintBitsToFloat(r3));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r2 = as_u(t[2]);\n    }\n    r7 = cb3[6][0];",
                                    "    { vec4 t = textureLod(t2, vec3(uintBitsToFloat(r0), uintBitsToFloat(r1), uintBitsToFloat(r2)), uintBitsToFloat(r3));\n      r0 = as_u(t[0]);\n      r1 = as_u(t[1]);\n      r2 = as_u(t[2]);\n    }\n    pc_ = max(pc_, uintBitsToFloat(r0));\n    r7 = cb3[6][0];");
                                cur = glsl_dbg_chain(cur,
                                    "  c0[0] = as_f(r0);\n  c0[1] = as_f(r1);\n  c0[2] = as_f(r2);\n  c0[3] = as_f(r3);",
                                    "  c0[0] = clamp(pt1_, 0.0, 1.0);\n  c0[1] = clamp(pr4_, 0.0, 1.0);\n  c0[2] = (pc_ < 0.0) ? 0.0 : (0.25 + 0.75 * clamp(pc_, 0.0, 1.0));\n  c0[3] = 1.0;");
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            } else if (!strcmp(mode, "cst")) {
                                // b708: cube-mip write probe for fdfa1d1c (cube face copy / prefilter).  Ignores the sampled
                                // colour: c0 = (0.5 write marker, lod r11, sampled r0, 1).  If a cube mip scope really writes
                                // its (mip, layer) slice view, that subresource becomes nonzero (and G/B tell the lod and the
                                // sampled value that fed it).
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                    "  c0[0] = as_f(r0);\n  c0[1] = as_f(r1);\n  c0[2] = as_f(r2);\n  c0[3] = as_f(r3);",
                                    "  c0[0] = 0.5;\n  c0[1] = clamp(uintBitsToFloat(r11), 0.0, 1.0);\n  c0[2] = clamp(uintBitsToFloat(r0), 0.0, 1.0);\n  c0[3] = 1.0;");
                                cur = glsl_dbg_chain(cur, "if (ltint[0].w > 0.0f)", "if (false)");
                            }
                        } else {
                            if (!strcmp(mode, "fullscreen")) {
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(0.0, 0.0, 0.0, 1.0);");
                            } else if (!strcmp(mode, "nocollapse") || !strcmp(mode, "nocvec") || !strcmp(mode, "nocndc") || !strcmp(mode, "nogate") || !strcmp(mode, "zfix") || !strcmp(mode, "zclip")) {
                                // b229: 9d468ef0 has 3 `if (!p0) { break; }` (lines 133/151/1290). The b228 global replace turned the
                                // two early-out gates into unconditional breaks, so every vertex fell out before gl_Position was
                                // computed (nothing ever showed). Now: force the normal path at the early gates, and skip only the
                                // final r10<=0 collapse block by breaking right before it (normal gl_Position/varyings already set).
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "    v9[2] = uintBitsToFloat(r18);\n  if (!p0) { break; }\n",
                                                     "    v9[2] = uintBitsToFloat(r18);\n  break;\n");
                                cur = glsl_dbg_chain(cur, "if (!p0) { break; }", "p0 = true;");
                                if (!strcmp(mode, "nogate") || !strcmp(mode, "zfix") || !strcmp(mode, "zclip")) {
                                    // b235: also neutralize r4 = 60 - a5.w, which feeds r30 = saturate(r4*100) and scales gl_Position.xyz
                                    // (water tiles' a5.w grows over time -> r30 becomes 0 -> all vertices collapse to (0,0)). Force r30=1.
                                    cur = glsl_dbg_chain(cur, "r4 = floatBitsToUint(((-uintBitsToFloat(r4)) + uintBitsToFloat(cb10[2][0])));",
                                                         "r4 = floatBitsToUint(0.5f);");
                                }
                                if (!strcmp(mode, "nocvec") || !strcmp(mode, "nocndc") || !strcmp(mode, "zfix") || !strcmp(mode, "zclip")) {
                                    // b231: also apply b142 vecfix: gl_Position[k] component writes -> locals + one vec4 store
                                    cur = glsl_dbg_chain(cur, "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                         "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n");
                                    cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                    cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                    cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                    cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                    if (!strcmp(mode, "nocvec")) {
                                        cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                             "gl_Position = vec4(gpx_, gpy_, gpz_, gpw_);\n  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;");
                                    } else if (!strcmp(mode, "nocndc")) {  // nocndc: visualize gpx_/gpy_/gpw_ (clamped NDC, z=0) -- is the clip pos sane/finite/in front?
                                        cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                             "gl_Position = vec4(clamp(gpx_ / (abs(gpw_) > 1e-6 ? gpw_ : 1.0), -1.0, 1.0), clamp(gpy_ / (abs(gpw_) > 1e-6 ? gpw_ : 1.0), -1.0, 1.0), 0.0, 1.0);");
                                    } else if (!strcmp(mode, "zfix")) {  // zfix: normal xy, z clamped to [0,w] and w kept -- only z was clipped/broken?
                                        cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                             "{ float zz_ = (gpw_ > 1e-6 ? clamp(gpz_ / gpw_, 0.0, 1.0) : 0.5); gl_Position = vec4(gpx_, gpy_, zz_ * gpw_, gpw_); }");
                                    } else {  // zclip: r30 forced 1 + real gpw sign; xy clamped from |gpw|, w=1 -- are the real positions finite and near expected?
                                        cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                             "{ float aw_ = (abs(gpw_) > 1e-6 ? abs(gpw_) : 1.0); gl_Position = vec4(clamp(gpx_ / aw_, -1.0, 1.0), clamp(gpy_ / aw_, -1.0, 1.0), 0.0, 1.0); }");
                                    }
                                }
                            } else if (!strcmp(mode, "state")) {  // b238: per-instance status grid (no r4/gate changes): bad(finite) / w<=0 / offscreen(|ndc|>2) / on-screen-ish
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n");
                                cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ bool bad_ = isnan(gpx_) || isnan(gpy_) || isnan(gpz_) || isnan(gpw_) || isinf(gpx_) || isinf(gpy_) || isinf(gpw_); "
                                                     "float ndx_ = (abs(gpw_) > 1e-6) ? gpx_ / gpw_ : 9.0; float ndy_ = (abs(gpw_) > 1e-6) ? gpy_ / gpw_ : 9.0; "
                                                     "float cy_ = bad_ ? -0.9 : (gpw_ <= 1e-6 ? -0.45 : ((abs(ndx_) > 2.0 || abs(ndy_) > 2.0) ? 0.0 : 0.45)); "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.09, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "state2")) {  // b239: grid tiles colored by log-encoded (ndc_x, ndc_y, w) via v0 -> fs:dbg
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n");
                                cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ float aw_ = (abs(gpw_) > 1e-6 ? gpw_ : 1e-6); float ndx_ = gpx_ / aw_; float ndy_ = gpy_ / aw_; "
                                                     "float ex_ = 0.5 + 0.5 * sign(ndx_) * log(1.0 + abs(ndx_)) / 11.5129; "
                                                     "float ey_ = 0.5 + 0.5 * sign(ndy_) * log(1.0 + abs(ndy_)) / 11.5129; "
                                                     "float ew_ = clamp(log(1.0 + abs(gpw_)) / 11.5129, 0.0, 1.0); "
                                                     "v0 = vec4(ex_, ey_, ew_, 1.0); "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; "
                                                     "float cy_ = 0.7 - float(gl_InstanceIndex / 16u) * 0.32; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.07, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "state5")) {  // b486: direct GMap/GFast constant-index read probe. R: gmap[32].x==1(0.9)/0(0.3)/other(0.6); G: gmap[0].x>0x80000000(0.9)/0(0.3)/other(0.6); B: gfast_.w[1024] in (1,1000)(0.9)/0(0.3)/other(0.6)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ uint c_ = gmap[32].x; uint lx_ = gmap[0].x; float fw_ = uintBitsToFloat(gfast_.w[1024u]); "
                                                     "float r_ = (c_ == 1u) ? 0.9 : (c_ == 0u ? 0.3 : 0.6); "
                                                     "float g_ = (lx_ > 0x80000000u) ? 0.9 : (lx_ == 0u ? 0.3 : 0.6); "
                                                     "float b_ = (fw_ > 1.0f && fw_ < 1000.0f) ? 0.9 : (fw_ == 0.0f ? 0.3 : 0.6); "
                                                     "v0 = vec4(r_, g_, b_, 1.0); "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; float cy_ = 0.7 - float(gl_InstanceIndex / 16u) * 0.32; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.07, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "state4")) {  // b485: font VS glyph-record leak: R=lookup state (0.5 hit / 0.9 miss / 0.1 range-bad), G=enc(w0/64), B=enc(w1/64)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  vec4 grec_ = vec4(0.0, 0.0, 0.0, 3.0);\n");
                                cur = glsl_dbg_chain(cur, "void main() {", "float encx_(float v){ return 0.5 + 0.5 * sign(v) * log(1.0 + abs(v)) / 11.5129; }\nvoid main() {");
                                cur = glsl_dbg_chain(cur,
                                    "      r7 = fw != 0xFFFFFFFFu ? gfast_.w[fw + 3u] : ok ? gmem_.w[uint(ga >> 2) + 3u] : 0u;\n",
                                    "      r7 = fw != 0xFFFFFFFFu ? gfast_.w[fw + 3u] : ok ? gmem_.w[uint(ga >> 2) + 3u] : 0u;\n"
                                    "      grec_ = vec4(uintBitsToFloat(r4), uintBitsToFloat(r5), uintBitsToFloat(r6), fw != 0xFFFFFFFFu ? 1.0 : (ok ? 2.0 : 0.0));\n");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ float st_ = (grec_.w == 1.0) ? 0.5 : ((grec_.w == 2.0) ? 0.9 : 0.1); "
                                                     "v0 = vec4(st_, encx_(grec_.x / 64.0), encx_(grec_.y / 64.0), 1.0); "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; float cy_ = 0.7 - float(gl_InstanceIndex / 16u) * 0.32; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.07, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "state3")) {  // b241: odd instances encode ndc/w via v0; even instances encode raw a0.xyz (sanity: gradient within marker)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n");
                                cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ float aw_ = (abs(gpw_) > 1e-6 ? gpw_ : 1e-6); float ndx_ = gpx_ / aw_; float ndy_ = gpy_ / aw_; "
                                                     "vec4 enc_ndc_ = vec4(0.5 + 0.5 * sign(ndx_) * log(1.0 + abs(ndx_)) / 11.5129, "
                                                     "0.5 + 0.5 * sign(ndy_) * log(1.0 + abs(ndy_)) / 11.5129, "
                                                     "clamp(log(1.0 + abs(gpw_)) / 11.5129, 0.0, 1.0), 1.0); "
                                                     "vec4 enc_a0_ = vec4(a0[0] + 0.5, a0[1] + 0.5, a0[2] + 0.5, 1.0); "
                                                     "v0 = ((gl_InstanceIndex & 1u) == 0u) ? enc_a0_ : enc_ndc_; "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; "
                                                     "float cy_ = 0.7 - float(gl_InstanceIndex / 16u) * 0.32; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.07, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "cap1")) {  // b242: even instances -> gcapA (r1_final, r2_cascade, r14_localx at line293); odd -> gcapB (world' x,y,z before clip at line424)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n  vec4 gcapA_ = vec4(0.0); vec4 gcapB_ = vec4(0.0);\n");
                                cur = glsl_dbg_chain(cur, "void main() {", "vec3 enc_(float v){ return vec3(0.5 + 0.5 * sign(v) * log(1.0 + abs(v)) / 11.5129); }\nvoid main() {");
                                cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                cur = glsl_dbg_chain(cur, "    r1 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(cb10[3][1])));\n",
                                                     "    r1 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(cb10[3][1])));\n    gcapA_ = vec4(uintBitsToFloat(r1), uintBitsToFloat(r2), uintBitsToFloat(r14), 1.0);\n");
                                cur = glsl_dbg_chain(cur, "    r10 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(cb8[0][0])));\n",
                                                     "    gcapB_ = vec4(uintBitsToFloat(r2), uintBitsToFloat(r3), uintBitsToFloat(r16), 1.0);\n    r10 = floatBitsToUint((uintBitsToFloat(r2) * uintBitsToFloat(cb8[0][0])));\n");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ v0 = ((gl_InstanceIndex & 1u) == 0u) ? vec4(enc_(gcapA_.x).x, enc_(gcapA_.y).y, enc_(gcapA_.z).z, 1.0) : vec4(enc_(gcapB_.x).x, enc_(gcapB_.y).y, enc_(gcapB_.z).z, 1.0); "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; float cy_ = 0.7 - float(gl_InstanceIndex / 16u) * 0.32; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.07, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "cap2")) {  // b244: linear-encoded capture. even: (r1_final/20, r2_cascade/2, r14_pre+0.5); odd: world offset from tile center ((r2-r13)/32+0.5, (r3-r6)/32+0.5, (r16-r12)/32+0.5) after line425
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n  vec4 gcapA_ = vec4(0.0); vec4 gcapB_ = vec4(0.0);\n");
                                cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                cur = glsl_dbg_chain(cur, "    r1 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(cb10[3][1])));\n",
                                                     "    r1 = floatBitsToUint((uintBitsToFloat(r1) * uintBitsToFloat(cb10[3][1])));\n    gcapA_ = vec4(uintBitsToFloat(r1), uintBitsToFloat(r2), uintBitsToFloat(r14), 1.0);\n");
                                cur = glsl_dbg_chain(cur, "    r16 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(r16), uintBitsToFloat(r12)));\n",
                                                     "    r16 = floatBitsToUint(fma(uintBitsToFloat(r9), uintBitsToFloat(r16), uintBitsToFloat(r12)));\n    gcapB_ = vec4(uintBitsToFloat(r2) - uintBitsToFloat(r13), uintBitsToFloat(r3) - uintBitsToFloat(r6), uintBitsToFloat(r16) - uintBitsToFloat(r12), 1.0);\n");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ v0 = ((gl_InstanceIndex & 1u) == 0u) ? vec4(gcapA_.x / 20.0, gcapA_.y / 2.0, gcapA_.z + 0.5, 1.0) : vec4(gcapB_.x / 32.0 + 0.5, gcapB_.y / 32.0 + 0.5, gcapB_.z / 32.0 + 0.5, 1.0); "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; float cy_ = 0.7 - float(gl_InstanceIndex / 16u) * 0.32; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.07, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "clip")) {  // b245: baseline control flow untouched; vecfix component writes; even markers show POST-collapse (gpx_,gpy_,gpw_), odd markers show PRE-collapse snapshot gpre_ taken at line1290; encode NDCxy*12+0.5 and w/500
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n  vec4 gpre_ = vec4(0.0);\n");
                                cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                cur = glsl_dbg_chain(cur, "    v9[2] = uintBitsToFloat(r18);\n  if (!p0) { break; }\n",
                                                     "    v9[2] = uintBitsToFloat(r18);\n    gpre_ = vec4(gpx_, gpy_, gpz_, gpw_);\n  if (!p0) { break; }\n");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ float aw_ = (abs(gpw_) > 1e-6 ? gpw_ : 1e-6); float pw_ = (abs(gpre_.w) > 1e-6 ? gpre_.w : 1e-6); "
                                                     "vec3 post_ = vec3(clamp(gpx_ / aw_, -2.0, 2.0) * 6.0 + 0.5, clamp(gpy_ / aw_, -2.0, 2.0) * 6.0 + 0.5, clamp(gpw_ / 500.0, 0.0, 1.0)); "
                                                     "vec3 pre_ = vec3(clamp(gpre_.x / pw_, -2.0, 2.0) * 6.0 + 0.5, clamp(gpre_.y / pw_, -2.0, 2.0) * 6.0 + 0.5, clamp(gpre_.w / 500.0, 0.0, 1.0)); "
                                                     "v0 = vec4(((gl_InstanceIndex & 1u) == 0u) ? post_ : pre_, 1.0); "
                                                     "float cx_ = float(gl_InstanceIndex % 16u) * 0.12 - 0.9; float cy_ = 0.7 - float(gl_InstanceIndex / 16u) * 0.32; "
                                                     "gl_Position = vec4(cx_ + a0[0] * 0.07, cy_ + a0[1] * 0.12, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "posn")) {
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(a0[0] * 2.0 - 1.0, a0[1] * 2.0 - 1.0, 0.0, 1.0);");
                            } else if (!strcmp(mode, "xyreg")) {  // b479: UI-quad VS (9e7b3357): rebuild gl_Position from the clip regs (r12=x,r13=y,r11=w) at the anchor
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(uintBitsToFloat(r12) + uintBitsToFloat(r11) * uintBitsToFloat(cb13[0][0]), uintBitsToFloat(r13), 0.0, 1.0);");
                            } else if (!strcmp(mode, "capv")) {  // b479: UI-quad VS: encode clip regs into v1 (use with fs:uv) over a fullscreen quad: v1=(x_ndc*.25+.5, y_ndc*.25+.5, w*.25, 1)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ float xw_ = uintBitsToFloat(r12); float yw_ = uintBitsToFloat(r13); float ww_ = uintBitsToFloat(r11); "
                                                     "float iw_ = (abs(ww_) > 1e-6 ? ww_ : 1.0); "
                                                     "v1 = vec4(clamp(xw_ / iw_ * 0.25 + 0.5, 0.0, 1.0), clamp(yw_ / iw_ * 0.25 + 0.5, 0.0, 1.0), clamp(ww_ * 0.25, 0.0, 1.0), 1.0); "
                                                     "gl_Position = vec4(a0[0] * 2.0 - 1.0, a0[1] * 2.0 - 1.0, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "capc")) {  // b479: UI-quad VS: save y_clip before r13 is clobbered; fullscreen quad carrying (x_clip, y_clip, x_final) via v1 (use with fs:uv)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gy_ = 0.0f;\n");
                                cur = glsl_dbg_chain(cur,
                                                     "    gl_Position[3] = uintBitsToFloat(r11);",
                                                     "    gl_Position[3] = uintBitsToFloat(r11);\n    gy_ = uintBitsToFloat(r13);");
                                cur = glsl_dbg_chain(cur,
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ v1 = vec4(clamp(uintBitsToFloat(r12) * 0.5 + 0.5, 0.0, 1.0), clamp(gy_ * 0.5 + 0.5, 0.0, 1.0), clamp(uintBitsToFloat(r11) * 0.5 + 0.5, 0.0, 1.0), 1.0); "
                                                     "gl_Position = vec4(a0[0] * 2.0 - 1.0, a0[1] * 2.0 - 1.0, 0.0, 1.0); }");
                            } else if (!strcmp(mode, "pos")) {  // b134: raw a0 local pos (x ±0.19, y 0..0.66, z ±0.21) straight to clip: is the vertex stream/IB itself sane?
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(a0[0] * 4.0, (a0[1] - 0.33) * 3.0, 0.0, 1.0);");
                            } else if (!strcmp(mode, "skin") || !strcmp(mode, "skin4") || !strcmp(mode, "skin2") || !strcmp(mode, "skin1") || !strcmp(mode, "skin8")) {  // b128/b134: straight-line LBS + cb3 view/proj; b136 加 skin2/skin1; b137 加 skin8 (a4,a6)+(a5,a7)
                                int ninf_ = !strcmp(mode, "skin8") ? 8 : !strcmp(mode, "skin4") ? 4 : !strcmp(mode, "skin2") ? 2 : !strcmp(mode, "skin1") ? 1 : 3;
                                static char rep[8192];
                                int rp = snprintf(rep, sizeof rep, "{ vec3 sp_ = vec3(a0[0], a0[1], a0[2]); vec3 sa_ = vec3(0.0); ");
                                for (int si = 0; si < ninf_; si++) {
                                    char wt[48], bt[24];
                                    if (ninf_ == 1) snprintf(wt, sizeof wt, "sa_ += wp_; } ");
                                    else if (si < 4) snprintf(wt, sizeof wt, "sa_ += wp_ * a4[%d]; } ", si);
                                    else snprintf(wt, sizeof wt, "sa_ += wp_ * a5[%d]; } ", si - 4);  // b137: 8 影响 = (a4,a6)+(a5,a7) 两组
                                    if (si < 4) snprintf(bt, sizeof bt, "a6[%d]", si);
                                    else snprintf(bt, sizeof bt, "floatBitsToUint(a7[%d])", si - 4);  // a7 在翻译 GLSL 里声明成 vec4(float)，不是 uvec4
                                    rp += snprintf(rep + rp, sizeof rep - (size_t)rp,
                                                   "{ uint b3_ = min(%s * 3u, 4093u); vec3 wp_ = vec3("
                                                   "uintBitsToFloat(cb6[b3_][0]) * sp_.x + uintBitsToFloat(cb6[b3_][1]) * sp_.y + uintBitsToFloat(cb6[b3_][2]) * sp_.z + uintBitsToFloat(cb6[b3_][3]), "
                                                   "uintBitsToFloat(cb6[b3_ + 1u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 1u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 1u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 1u][3]), "
                                                   "uintBitsToFloat(cb6[b3_ + 2u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 2u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 2u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 2u][3])); "
                                                   "%s", bt, wt);
                                }
                                snprintf(rep + rp, sizeof rep - (size_t)rp,
                                         "float vx_ = uintBitsToFloat(cb3[0][0]) * sa_.x + uintBitsToFloat(cb3[0][1]) * sa_.y + uintBitsToFloat(cb3[0][2]) * sa_.z + uintBitsToFloat(cb3[0][3]); "
                                         "float vy_ = uintBitsToFloat(cb3[1][0]) * sa_.x + uintBitsToFloat(cb3[1][1]) * sa_.y + uintBitsToFloat(cb3[1][2]) * sa_.z + uintBitsToFloat(cb3[1][3]); "
                                         "float vz_ = uintBitsToFloat(cb3[2][0]) * sa_.x + uintBitsToFloat(cb3[2][1]) * sa_.y + uintBitsToFloat(cb3[2][2]) * sa_.z + uintBitsToFloat(cb3[2][3]); "
                                         "gl_Position = vec4("
                                         "uintBitsToFloat(cb3[7][0]) * vx_ + uintBitsToFloat(cb3[7][1]) * vy_ + uintBitsToFloat(cb3[7][2]) * vz_ + uintBitsToFloat(cb3[7][3]), "
                                         "uintBitsToFloat(cb3[8][0]) * vx_ + uintBitsToFloat(cb3[8][1]) * vy_ + uintBitsToFloat(cb3[8][2]) * vz_ + uintBitsToFloat(cb3[8][3]), "
                                         "uintBitsToFloat(cb3[9][0]) * vx_ + uintBitsToFloat(cb3[9][1]) * vy_ + uintBitsToFloat(cb3[9][2]) * vz_ + uintBitsToFloat(cb3[9][3]), "
                                         "uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3])); }");
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;", rep);
                            } else if (!strcmp(mode, "nofma")) {  // b139: fma() -> mul+add macro (does Maleoon fma/codegen break the 4-infl loop shaders?)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "void main() {\n",
                                                     "#define fma(a,b,c) ((a)*(b)+(c))\nvoid main() {\n");
                            } else if (!strcmp(mode, "noprecise")) {  // b139: strip invariant/precise on gl_Position
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "invariant gl_Position;\n", "");
                                cur = glsl_dbg_chain(cur, "precise gl_Position;\n", "");
                            } else if (!strcmp(mode, "tailfix")) {  // b139: translated phase-A registers (r21,r20,r17) + straight-line cb3 projection (phase A wrong or only the tail?)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  vec3 tp_ = vec3(0.0);\n");
                                cur = glsl_dbg_chain(cur,
                                                     "    r3 = cb3[1][2];\n    r2 = as_u(a8[1]);",
                                                     "    tp_ = vec3(uintBitsToFloat(r21), uintBitsToFloat(r20), uintBitsToFloat(r17));\n    r3 = cb3[1][2];\n    r2 = as_u(a8[1]);");
                                cur = glsl_dbg_chain(cur,
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "{ float vx_ = uintBitsToFloat(cb3[0][0]) * tp_.x + uintBitsToFloat(cb3[0][1]) * tp_.y + uintBitsToFloat(cb3[0][2]) * tp_.z + uintBitsToFloat(cb3[0][3]); "
                                                     "float vy_ = uintBitsToFloat(cb3[1][0]) * tp_.x + uintBitsToFloat(cb3[1][1]) * tp_.y + uintBitsToFloat(cb3[1][2]) * tp_.z + uintBitsToFloat(cb3[1][3]); "
                                                     "float vz_ = uintBitsToFloat(cb3[2][0]) * tp_.x + uintBitsToFloat(cb3[2][1]) * tp_.y + uintBitsToFloat(cb3[2][2]) * tp_.z + uintBitsToFloat(cb3[2][3]); "
                                                     "gl_Position = vec4("
                                                     "uintBitsToFloat(cb3[7][0]) * vx_ + uintBitsToFloat(cb3[7][1]) * vy_ + uintBitsToFloat(cb3[7][2]) * vz_ + uintBitsToFloat(cb3[7][3]), "
                                                     "uintBitsToFloat(cb3[8][0]) * vx_ + uintBitsToFloat(cb3[8][1]) * vy_ + uintBitsToFloat(cb3[8][2]) * vz_ + uintBitsToFloat(cb3[8][3]), "
                                                     "uintBitsToFloat(cb3[9][0]) * vx_ + uintBitsToFloat(cb3[9][1]) * vy_ + uintBitsToFloat(cb3[9][2]) * vz_ + uintBitsToFloat(cb3[9][3]), "
                                                     "uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3])); }");
                            } else if (!strcmp(mode, "showview") || !strcmp(mode, "showw")) {  // b144: tp_ snapshot + view rows mapped to NDC (showview: x=vx*2, y=(vy+0.5)*2) / clip w (showw: x=vx*2, y=(w-6)*2)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  vec3 tp_ = vec3(0.0);\n");
                                cur = glsl_dbg_chain(cur,
                                                     "    r3 = cb3[1][2];\n    r2 = as_u(a8[1]);",
                                                     "    tp_ = vec3(uintBitsToFloat(r21), uintBitsToFloat(r20), uintBitsToFloat(r17));\n    r3 = cb3[1][2];\n    r2 = as_u(a8[1]);");
                                const char *tail2 = "gl_Position = vec4(vx_ * 2.0, (vy_ + 0.5) * 2.0, 0.0, 1.0); }";
                                if (!strcmp(mode, "showw")) tail2 = "gl_Position = vec4(vx_ * 2.0, (uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3]) - 6.0) * 2.0, 0.0, 1.0); }";
                                static char repv[2048];
                                snprintf(repv, sizeof repv,
                                         "{ float vx_ = uintBitsToFloat(cb3[0][0]) * tp_.x + uintBitsToFloat(cb3[0][1]) * tp_.y + uintBitsToFloat(cb3[0][2]) * tp_.z + uintBitsToFloat(cb3[0][3]); "
                                         "float vy_ = uintBitsToFloat(cb3[1][0]) * tp_.x + uintBitsToFloat(cb3[1][1]) * tp_.y + uintBitsToFloat(cb3[1][2]) * tp_.z + uintBitsToFloat(cb3[1][3]); "
                                         "float vz_ = uintBitsToFloat(cb3[2][0]) * tp_.x + uintBitsToFloat(cb3[2][1]) * tp_.y + uintBitsToFloat(cb3[2][2]) * tp_.z + uintBitsToFloat(cb3[2][3]); %s", tail2);
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;", repv);
                            } else if (!strcmp(mode, "onebone")) {  // b145: rigid transform by bone a6[0] only (weight 1) + cb3 projection: does the dynamic cb6 index work?
                                static char rep1[3072];
                                snprintf(rep1, sizeof rep1,
                                         "{ vec3 sp_ = vec3(a0[0], a0[1], a0[2]); uint b3_ = min(a6[0] * 3u, 4093u); vec3 sa_ = vec3("
                                         "uintBitsToFloat(cb6[b3_][0]) * sp_.x + uintBitsToFloat(cb6[b3_][1]) * sp_.y + uintBitsToFloat(cb6[b3_][2]) * sp_.z + uintBitsToFloat(cb6[b3_][3]), "
                                         "uintBitsToFloat(cb6[b3_ + 1u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 1u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 1u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 1u][3]), "
                                         "uintBitsToFloat(cb6[b3_ + 2u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 2u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 2u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 2u][3])); "
                                         "float vx_ = uintBitsToFloat(cb3[0][0]) * sa_.x + uintBitsToFloat(cb3[0][1]) * sa_.y + uintBitsToFloat(cb3[0][2]) * sa_.z + uintBitsToFloat(cb3[0][3]); "
                                         "float vy_ = uintBitsToFloat(cb3[1][0]) * sa_.x + uintBitsToFloat(cb3[1][1]) * sa_.y + uintBitsToFloat(cb3[1][2]) * sa_.z + uintBitsToFloat(cb3[1][3]); "
                                         "float vz_ = uintBitsToFloat(cb3[2][0]) * sa_.x + uintBitsToFloat(cb3[2][1]) * sa_.y + uintBitsToFloat(cb3[2][2]) * sa_.z + uintBitsToFloat(cb3[2][3]); "
                                         "gl_Position = vec4("
                                         "uintBitsToFloat(cb3[7][0]) * vx_ + uintBitsToFloat(cb3[7][1]) * vy_ + uintBitsToFloat(cb3[7][2]) * vz_ + uintBitsToFloat(cb3[7][3]), "
                                         "uintBitsToFloat(cb3[8][0]) * vx_ + uintBitsToFloat(cb3[8][1]) * vy_ + uintBitsToFloat(cb3[8][2]) * vz_ + uintBitsToFloat(cb3[8][3]), "
                                         "uintBitsToFloat(cb3[9][0]) * vx_ + uintBitsToFloat(cb3[9][1]) * vy_ + uintBitsToFloat(cb3[9][2]) * vz_ + uintBitsToFloat(cb3[9][3]), "
                                         "uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3])); }");
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;", rep1);
                            } else if (!strcmp(mode, "attr")) {  // b146: raw a0 only: is the fp16 position stream read as expected? (a0 x±0.92, y 0.95..1.49, z ±0.1)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(a0[0] * 1.0, (a0[1] - 1.2) * 1.6, 0.0, 1.0);");
                            } else if (!strcmp(mode, "cb3only") || !strcmp(mode, "bone1")) {  // b146: cb3only = fixed world box around (-1063,250,1832) mapped by cb3 view/proj (is cb3 sane on device?) ; bone1 = rigid bone 1 (const index) x a0 + cb3
                                static char repc[3072];
                                if (!strcmp(mode, "cb3only"))
                                    snprintf(repc, sizeof repc,
                                             "{ vec3 sa_ = vec3(-1063.0 + a0[0] * 0.8, 250.0 + (a0[1] - 1.2) * 0.8, 1832.0 + a0[2] * 0.8); "
                                             "float vx_ = uintBitsToFloat(cb3[0][0]) * sa_.x + uintBitsToFloat(cb3[0][1]) * sa_.y + uintBitsToFloat(cb3[0][2]) * sa_.z + uintBitsToFloat(cb3[0][3]); "
                                             "float vy_ = uintBitsToFloat(cb3[1][0]) * sa_.x + uintBitsToFloat(cb3[1][1]) * sa_.y + uintBitsToFloat(cb3[1][2]) * sa_.z + uintBitsToFloat(cb3[1][3]); "
                                             "float vz_ = uintBitsToFloat(cb3[2][0]) * sa_.x + uintBitsToFloat(cb3[2][1]) * sa_.y + uintBitsToFloat(cb3[2][2]) * sa_.z + uintBitsToFloat(cb3[2][3]); "
                                             "gl_Position = vec4("
                                             "uintBitsToFloat(cb3[7][0]) * vx_ + uintBitsToFloat(cb3[7][1]) * vy_ + uintBitsToFloat(cb3[7][2]) * vz_ + uintBitsToFloat(cb3[7][3]), "
                                             "uintBitsToFloat(cb3[8][0]) * vx_ + uintBitsToFloat(cb3[8][1]) * vy_ + uintBitsToFloat(cb3[8][2]) * vz_ + uintBitsToFloat(cb3[8][3]), "
                                             "uintBitsToFloat(cb3[9][0]) * vx_ + uintBitsToFloat(cb3[9][1]) * vy_ + uintBitsToFloat(cb3[9][2]) * vz_ + uintBitsToFloat(cb3[9][3]), "
                                             "uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3])); }");
                                else
                                    snprintf(repc, sizeof repc,
                                             "{ vec3 sp_ = vec3(a0[0], a0[1], a0[2]); uint b3_ = 3u; vec3 sa_ = vec3("
                                             "uintBitsToFloat(cb6[b3_][0]) * sp_.x + uintBitsToFloat(cb6[b3_][1]) * sp_.y + uintBitsToFloat(cb6[b3_][2]) * sp_.z + uintBitsToFloat(cb6[b3_][3]), "
                                             "uintBitsToFloat(cb6[b3_ + 1u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 1u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 1u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 1u][3]), "
                                             "uintBitsToFloat(cb6[b3_ + 2u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 2u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 2u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 2u][3])); "
                                             "float vx_ = uintBitsToFloat(cb3[0][0]) * sa_.x + uintBitsToFloat(cb3[0][1]) * sa_.y + uintBitsToFloat(cb3[0][2]) * sa_.z + uintBitsToFloat(cb3[0][3]); "
                                             "float vy_ = uintBitsToFloat(cb3[1][0]) * sa_.x + uintBitsToFloat(cb3[1][1]) * sa_.y + uintBitsToFloat(cb3[1][2]) * sa_.z + uintBitsToFloat(cb3[1][3]); "
                                             "float vz_ = uintBitsToFloat(cb3[2][0]) * sa_.x + uintBitsToFloat(cb3[2][1]) * sa_.y + uintBitsToFloat(cb3[2][2]) * sa_.z + uintBitsToFloat(cb3[2][3]); "
                                             "gl_Position = vec4("
                                             "uintBitsToFloat(cb3[7][0]) * vx_ + uintBitsToFloat(cb3[7][1]) * vy_ + uintBitsToFloat(cb3[7][2]) * vz_ + uintBitsToFloat(cb3[7][3]), "
                                             "uintBitsToFloat(cb3[8][0]) * vx_ + uintBitsToFloat(cb3[8][1]) * vy_ + uintBitsToFloat(cb3[8][2]) * vz_ + uintBitsToFloat(cb3[8][3]), "
                                             "uintBitsToFloat(cb3[9][0]) * vx_ + uintBitsToFloat(cb3[9][1]) * vy_ + uintBitsToFloat(cb3[9][2]) * vz_ + uintBitsToFloat(cb3[9][3]), "
                                             "uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3])); }");
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;", repc);
                            } else if (!strcmp(mode, "skin4cbr")) {  // b139: skin4 but cb6 read through the cbr() macro (the translated indexing form)
                                static char rep[8192];
                                int rp = snprintf(rep, sizeof rep, "{ vec3 sp_ = vec3(a0[0], a0[1], a0[2]); vec3 sa_ = vec3(0.0); ");
                                for (int si = 0; si < 4; si++)
                                    rp += snprintf(rep + rp, sizeof rep - (size_t)rp,
                                                   "{ uint bo_ = a6[%d] * 48u; vec3 wp_ = vec3("
                                                   "uintBitsToFloat(cbr(cb6, bo_ + 0u)) * sp_.x + uintBitsToFloat(cbr(cb6, bo_ + 4u)) * sp_.y + uintBitsToFloat(cbr(cb6, bo_ + 8u)) * sp_.z + uintBitsToFloat(cbr(cb6, bo_ + 12u)), "
                                                   "uintBitsToFloat(cbr(cb6, bo_ + 16u)) * sp_.x + uintBitsToFloat(cbr(cb6, bo_ + 20u)) * sp_.y + uintBitsToFloat(cbr(cb6, bo_ + 24u)) * sp_.z + uintBitsToFloat(cbr(cb6, bo_ + 28u)), "
                                                   "uintBitsToFloat(cbr(cb6, bo_ + 32u)) * sp_.x + uintBitsToFloat(cbr(cb6, bo_ + 36u)) * sp_.y + uintBitsToFloat(cbr(cb6, bo_ + 40u)) * sp_.z + uintBitsToFloat(cbr(cb6, bo_ + 44u))); "
                                                   "sa_ += wp_ * a4[%d]; } ", si, si);
                                snprintf(rep + rp, sizeof rep - (size_t)rp,
                                         "float vx_ = uintBitsToFloat(cb3[0][0]) * sa_.x + uintBitsToFloat(cb3[0][1]) * sa_.y + uintBitsToFloat(cb3[0][2]) * sa_.z + uintBitsToFloat(cb3[0][3]); "
                                         "float vy_ = uintBitsToFloat(cb3[1][0]) * sa_.x + uintBitsToFloat(cb3[1][1]) * sa_.y + uintBitsToFloat(cb3[1][2]) * sa_.z + uintBitsToFloat(cb3[1][3]); "
                                         "float vz_ = uintBitsToFloat(cb3[2][0]) * sa_.x + uintBitsToFloat(cb3[2][1]) * sa_.y + uintBitsToFloat(cb3[2][2]) * sa_.z + uintBitsToFloat(cb3[2][3]); "
                                         "gl_Position = vec4("
                                         "uintBitsToFloat(cb3[7][0]) * vx_ + uintBitsToFloat(cb3[7][1]) * vy_ + uintBitsToFloat(cb3[7][2]) * vz_ + uintBitsToFloat(cb3[7][3]), "
                                         "uintBitsToFloat(cb3[8][0]) * vx_ + uintBitsToFloat(cb3[8][1]) * vy_ + uintBitsToFloat(cb3[8][2]) * vz_ + uintBitsToFloat(cb3[8][3]), "
                                         "uintBitsToFloat(cb3[9][0]) * vx_ + uintBitsToFloat(cb3[9][1]) * vy_ + uintBitsToFloat(cb3[9][2]) * vz_ + uintBitsToFloat(cb3[9][3]), "
                                         "uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3])); }");
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;", rep);
                            } else if (!strcmp(mode, "pafix")) {  // b139: overwrite phase-A result (r21,r20,r17) with probe LBS, tail stays translated (is phase A or the tail wrong?)
                                static char rep[8192];
                                int rp = snprintf(rep, sizeof rep, "    pc = 120u; continue;\n  }\n  { vec3 sp_ = vec3(a0[0], a0[1], a0[2]); vec3 sa_ = vec3(0.0); ");
                                for (int si = 0; si < 4; si++)
                                    rp += snprintf(rep + rp, sizeof rep - (size_t)rp,
                                                   "{ uint b3_ = min(a6[%d] * 3u, 4093u); vec3 wp_ = vec3("
                                                   "uintBitsToFloat(cb6[b3_][0]) * sp_.x + uintBitsToFloat(cb6[b3_][1]) * sp_.y + uintBitsToFloat(cb6[b3_][2]) * sp_.z + uintBitsToFloat(cb6[b3_][3]), "
                                                   "uintBitsToFloat(cb6[b3_ + 1u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 1u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 1u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 1u][3]), "
                                                   "uintBitsToFloat(cb6[b3_ + 2u][0]) * sp_.x + uintBitsToFloat(cb6[b3_ + 2u][1]) * sp_.y + uintBitsToFloat(cb6[b3_ + 2u][2]) * sp_.z + uintBitsToFloat(cb6[b3_ + 2u][3])); "
                                                   "sa_ += wp_ * a4[%d]; } ", si, si);
                                snprintf(rep + rp, sizeof rep - (size_t)rp,
                                         "r21 = floatBitsToUint(sa_.x); r20 = floatBitsToUint(sa_.y); r17 = floatBitsToUint(sa_.z); }\n    r7 = 0x00000004u;\n    r6 = 0u;\n");
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "    pc = 120u; continue;\n  }\n    r7 = 0x00000004u;\n    r6 = 0u;\n", rep);
                            } else if (!strcmp(mode, "nouadd")) {  // b139: uaddCarry -> plain add macro (are the loop counters mis-executed on Maleoon?)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "void main() {\n",
                                                     "#define uaddCarry(a,b,c) (((c)=0u),((a)+(b)))\nvoid main() {\n");
                            } else if (!strcmp(mode, "noswitch")) {  // b141: state machine switch(pc) -> if/else-if chain (same semantics)
                                char *ns = glsl_dbg_noswitch(cur ? cur : src);
                                if (ns) { free(cur); cur = ns; }
                            } else if (!strcmp(mode, "vecfix")) {  // b142: gl_Position[k] component writes -> float gpx_..gpw_ (main scope) + one vec4 assignment at the anchor
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "  gl_Position = vec4(0, 0, 0, 1);\n",
                                                     "  gl_Position = vec4(0, 0, 0, 1);\n  float gpx_ = 0.0, gpy_ = 0.0, gpz_ = 0.0, gpw_ = 0.0;\n");
                                cur = glsl_dbg_chain(cur, "gl_Position[0] = ", "gpx_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[1] = ", "gpy_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[2] = ", "gpz_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position[3] = ", "gpw_ = ");
                                cur = glsl_dbg_chain(cur, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(gpx_, gpy_, gpz_, gpw_);\n  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;");
                            } else if (!strcmp(mode, "showpa")) {  // b142: show phase-A output (r21,r20,r17) mapped around clean-LBS world pos (-1063,250.3,1832): blob near centre if phase A is right
                                cur = glsl_dbg_chain(cur ? cur : strdup(src), "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4((uintBitsToFloat(r21) + 1063.0) * 1.5, (uintBitsToFloat(r20) - 250.3) * 4.0, 0.0, 1.0);");
                            } else if (!strcmp(mode, "skinb0")) {  // b132: fixed bone 0 * sum(weights) + cb3 view/proj (no dynamic cb6 index, no a6 read)
                                static char rep[3072];
                                snprintf(rep, sizeof rep,
                                         "{ vec3 sp_ = vec3(a0[0], a0[1], a0[2]); "
                                         "vec3 wp_ = vec3("
                                         "uintBitsToFloat(cb6[0][0]) * sp_.x + uintBitsToFloat(cb6[0][1]) * sp_.y + uintBitsToFloat(cb6[0][2]) * sp_.z + uintBitsToFloat(cb6[0][3]), "
                                         "uintBitsToFloat(cb6[1][0]) * sp_.x + uintBitsToFloat(cb6[1][1]) * sp_.y + uintBitsToFloat(cb6[1][2]) * sp_.z + uintBitsToFloat(cb6[1][3]), "
                                         "uintBitsToFloat(cb6[2][0]) * sp_.x + uintBitsToFloat(cb6[2][1]) * sp_.y + uintBitsToFloat(cb6[2][2]) * sp_.z + uintBitsToFloat(cb6[2][3])); "
                                         "float ws_ = a4[0] + a4[1] + a4[2]; vec3 sa_ = wp_ * ws_; "
                                         "float vx_ = uintBitsToFloat(cb3[0][0]) * sa_.x + uintBitsToFloat(cb3[0][1]) * sa_.y + uintBitsToFloat(cb3[0][2]) * sa_.z + uintBitsToFloat(cb3[0][3]); "
                                         "float vy_ = uintBitsToFloat(cb3[1][0]) * sa_.x + uintBitsToFloat(cb3[1][1]) * sa_.y + uintBitsToFloat(cb3[1][2]) * sa_.z + uintBitsToFloat(cb3[1][3]); "
                                         "float vz_ = uintBitsToFloat(cb3[2][0]) * sa_.x + uintBitsToFloat(cb3[2][1]) * sa_.y + uintBitsToFloat(cb3[2][2]) * sa_.z + uintBitsToFloat(cb3[2][3]); "
                                         "gl_Position = vec4("
                                         "uintBitsToFloat(cb3[7][0]) * vx_ + uintBitsToFloat(cb3[7][1]) * vy_ + uintBitsToFloat(cb3[7][2]) * vz_ + uintBitsToFloat(cb3[7][3]), "
                                         "uintBitsToFloat(cb3[8][0]) * vx_ + uintBitsToFloat(cb3[8][1]) * vy_ + uintBitsToFloat(cb3[8][2]) * vz_ + uintBitsToFloat(cb3[8][3]), "
                                         "uintBitsToFloat(cb3[9][0]) * vx_ + uintBitsToFloat(cb3[9][1]) * vy_ + uintBitsToFloat(cb3[9][2]) * vz_ + uintBitsToFloat(cb3[9][3]), "
                                         "uintBitsToFloat(cb3[10][0]) * vx_ + uintBitsToFloat(cb3[10][1]) * vy_ + uintBitsToFloat(cb3[10][2]) * vz_ + uintBitsToFloat(cb3[10][3])); }");
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;", rep);
                            } else if (!strcmp(mode, "zq255")) {  // b578: folded z -> round(z*255)*fl(1/255) = the mask-writer FS's gl_FragDepth grid
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;\n  gl_Position.z = floor(gl_Position.z * 255.0f + 0.5f) * (1.0f / 255.0f);");
                            } else if (!strcmp(mode, "zq255d")) {  // b578: same but *only* where fold line is the last thing (debug print value)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;\n  gl_Position.z = floor(gl_Position.z * 255.0f + 0.5f) / 255.0f;");
                            } else if (!strcmp(mode, "t3")) {  // cb3 alive? expect xcl 0.161+a0.x*.25, ycl 0.443+a0.y*.25
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(2.0 * uintBitsToFloat(cb3[0][3]) - 1.0 + a0[0] * 0.25, 2.0 * uintBitsToFloat(cb3[1][1]) + 0.5 + a0[1] * 0.25, 0.0, 1.0);");
                            } else if (!strcmp(mode, "t21")) {  // cb1 (cbr) alive? r21=0,0,1,1 -> xcl -0.5..0
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(float(r21) * 0.5 - 0.6 + a0[0] * 0.1, a0[1] * 0.2 - 0.5, 0.0, 1.0);");
                            } else if (!strcmp(mode, "m1")) {  // real x,y from r4/r12 after loop
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(uintBitsToFloat(r4), uintBitsToFloat(r12), 0.0, 1.0);");
                            } else if (!strcmp(mode, "m2")) {  // real x only
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(uintBitsToFloat(r4), a0[1] * 0.5 - 0.5, 0.0, 1.0);");
                            } else if (!strcmp(mode, "m3")) {  // real y only
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(a0[0] * 0.5 - 0.5, uintBitsToFloat(r12), 0.0, 1.0);");
                            } else if (!strcmp(mode, "m4")) {  // real z,w with posn xy
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(a0[0] * 2.0 - 1.0, a0[1] * 2.0 - 1.0, (uintBitsToFloat(r7) + uintBitsToFloat(r6)) * 0.5, uintBitsToFloat(r6));");
                            } else if (!strcmp(mode, "tc0")) {  // cb0[17][0] (ssbo table entry 0 lo) nonzero?  xcl 0.4..0.6 if yes, -0.8..-0.6 if zero
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4((cb0[17][0] == 0u ? -0.8 : 0.4) + a0[0] * 0.2, a0[1] * 0.2 - 0.5, 0.0, 1.0);");
                            } else if (!strcmp(mode, "tgmap")) {  // gmap[32].x (entry count) nonzero? same layout as tc0
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4((gmap[32].x == 0u ? -0.8 : 0.4) + a0[0] * 0.2, a0[1] * 0.2 - 0.5, 0.0, 1.0);");
                            } else if (!strcmp(mode, "tgmap1")) {  // gmap[0].x (entry 0 lo) nonzero?  xcl 0.4..0.6 if yes
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4((gmap[0].x == 0u ? -0.8 : 0.4) + a0[0] * 0.2, a0[1] * 0.2 - 0.5, 0.0, 1.0);");
                            } else if (!strcmp(mode, "m1mx")) {  // same as m1 but x mirrored (tests face culling)
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(-uintBitsToFloat(r4), uintBitsToFloat(r12), 0.0, 1.0);");
                            } else if (!strcmp(mode, "tg")) {  // GFast copy alive? w[1024]=16.15 -> xcl ~0.06..0.16
                                cur = glsl_dbg_chain(cur ? cur : strdup(src),
                                                     "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;",
                                                     "gl_Position = vec4(uintBitsToFloat(gfast_.w[1024]) * 0.05 - 0.75 + a0[0] * 0.1, a0[1] * 0.2 - 0.5, 0.0, 1.0);");
                            }
                        }
                    }
                }
            }
        }
        s = ep;
    }
    if (cur) LOG("[mln] glsldbg: %s key=%08x patched len=%zu p0true=%d gpx=%d\n", st, want,
                 cur ? strlen(cur) : (size_t)0,
                 (cur && strstr(cur, "p0 = true;")) ? 1 : 0,
                 (cur && strstr(cur, "gpx_")) ? 1 : 0);
    return cur;
}

// b360: pairs are individually allocated (pointer table grows by realloc): callers cache MlnShaderPair* across draws,
// so growing one contiguous realloc'ed array dangled every cached pointer (crash during save load when >256 pairs
// got compiled).  Individual objects never move.
static MlnShaderPair **g_pairs;
static uint32_t g_npairs, g_cpairs, g_nfail;
// b361: O(1) pair lookup (the old linear scan under g_lock made cache misses ~5.6 us each).
#define SHADER_PAIR_HT 8192
static uint32_t *g_pair_ht;
static uint32_t g_pair_ht_cap;  // b724: current table capacity (power of two; grows to keep load < 3/4)
static inline uint32_t shader_pair_hash(uint64_t vs_code, uint64_t fs_code, uint64_t flags, uint32_t vs_csize,
                                        uint32_t fs_csize) {
    uint64_t h = vs_code * 0x9e3779b97f4a7c15ull;
    h ^= fs_code + 0x517cc1b727220a95ull + (h << 6) + (h >> 2);
    h ^= flags * 0x100000001b3ull;
    h ^= ((uint64_t)vs_csize << 32) | fs_csize;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    return (uint32_t)h;
}
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// b477: direct Maleoon backend needs the raw SPIR-V words too (vk_module consumes/frees them).
// b680: decided by the graphics mode alone: mln mode keeps them (the direct renderer translates them), the vulkan
// backend never does (no direct-backend state there, even when LARECOMP_MLN_DIRECT_* knobs are set in the env).
static int direct_keep_spv(void) {
    static int v = -1;
    if (v < 0) v = mln_gfx_mode_direct() ? 1 : 0;
    return v;
}

// b619: Maleoon's vertex stage returns a placeholder (observed 1x1) for textureSize()/textureQueryLevels(), so the
// screen-space VS that derive their uv scale from textureSize(t0)/rscale sample the source off by a constant
// (-0.01,-0.01) -> the 800x450 depth-linearize pass reads the full-res depth 8 half-res pixels away (fog halo /
// mask-vs-object lateral shift).  Rewrite the translate.c 2D helper
//     ivec3 tsizeN(int l) { return ivec3(textureSize(tN, l), 1); }
// into a lookup in a uniform table that the direct renderer fills with the bound texture's real size per draw
// (binding 100, set 0: layout(std140) uniform DsTexSz { uvec4 texsz[16]; };).  Direct backend only (see caller).
static char *ds_vs_texsz_rewrite(const char *src, int *out_hit) {
    *out_hit = 0;
    if (!src) return NULL;
    char *cur = NULL;
    for (int i = 0; i < 16; i++) {
        char from[128], to[128];
        snprintf(from, sizeof from, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1); }", i, i);
        if (!strstr(src, from)) continue;
        snprintf(to, sizeof to, "ivec3 tsize%d(int l) { return ivec3(int(texsz[%d].x), int(texsz[%d].y), 1); }", i, i, i);
        char *nx = glsl_dbg_replace(cur ? cur : src, from, to);
        if (!nx) continue;
        free(cur);
        cur = nx;
        *out_hit = 1;
    }
    if (!cur || !*out_hit) { free(cur); return NULL; }
    // declare the table after the last #extension line (GLSL requires #extension before any other token)
    static const char decl[] = "layout(std140, set = 0, binding = 100) uniform DsTexSz { uvec4 texsz[16]; };\n";
    const char *ins = NULL;
    for (const char *p = cur; (p = strstr(p, "#extension")) != NULL;) {
        const char *q = strchr(p, '\n');
        if (!q) break;
        ins = q + 1;
        p = q + 1;
    }
    if (!ins) {
        const char *v = strstr(cur, "#version");
        if (v) { const char *q = strchr(v, '\n'); if (q) ins = q + 1; }
    }
    if (!ins) { free(cur); *out_hit = 0; return NULL; }
    size_t pre = (size_t)(ins - cur), dl = sizeof decl - 1, sl = strlen(cur);
    char *out = (char *)malloc(sl + dl + 1);
    if (!out) { free(cur); *out_hit = 0; return NULL; }
    memcpy(out, cur, pre);
    memcpy(out + pre, decl, dl);
    memcpy(out + pre + dl, ins, sl - pre + 1);
    free(cur);
    return out;
}

// b663: fragment-stage textureSize() workaround (same Maleoon placeholder query as the vertex stage).  The
// shadow-sampling defer-lighting FS clamp the shadow-array layer with
//     float(min(layer, uint(tsize2(0).z) - 1u))
// i.e. textureSize(sampler2DArrayShadow, 0).z, and other FS scale texel math with textureSize(t).xy.  If the fragment
// stage also returns the 1x1 placeholder, .z = 1 -> layer clamps to 0 for every lookup: the whole scene compares
// against shadow cascade 0 only (wrong cascade -> hard near-black cast shadows instead of the soft VK-grade shade).
// Same DsTexSz table trick as the VS: FS binding 228 (NVN binding 100 mirrored into the +128 FS binding space).
static char *ds_fs_texsz_rewrite(const char *src, int *out_hit) {
    *out_hit = 0;
    if (!src) return NULL;
    char *cur = NULL;
    for (int i = 0; i < 16; i++) {
        char from[128], to[160];
        snprintf(from, sizeof from, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1); }", i, i);
        snprintf(to, sizeof to, "ivec3 tsize%d(int l) { return ivec3(int(texsz[%d].x), int(texsz[%d].y), 1); }", i, i, i);
        if (strstr(cur ? cur : src, from)) {
            char *nx = glsl_dbg_replace(cur ? cur : src, from, to);
            if (nx) { free(cur); cur = nx; *out_hit = 1; }
        }
        snprintf(from, sizeof from, "ivec3 tsize%d(int l) { return textureSize(t%d, l); }", i, i);
        snprintf(to, sizeof to, "ivec3 tsize%d(int l) { return ivec3(int(texsz[%d].x), int(texsz[%d].y), int(texsz[%d].z)); }", i, i, i, i);
        if (strstr(cur ? cur : src, from)) {
            char *nx = glsl_dbg_replace(cur ? cur : src, from, to);
            if (nx) { free(cur); cur = nx; *out_hit = 1; }
        }
    }
    if (!cur || !*out_hit) { free(cur); *out_hit = 0; return NULL; }
    static const char decl[] = "layout(std140, set = 0, binding = 228) uniform DsTexSzF { uvec4 texsz[16]; };\n";
    const char *ins = NULL;
    for (const char *p = cur; (p = strstr(p, "#extension")) != NULL;) {
        const char *q = strchr(p, '\n');
        if (!q) break;
        ins = q + 1;
        p = q + 1;
    }
    if (!ins) {
        const char *v = strstr(cur, "#version");
        if (v) { const char *q = strchr(v, '\n'); if (q) ins = q + 1; }
    }
    if (!ins) { free(cur); *out_hit = 0; return NULL; }
    size_t pre = (size_t)(ins - cur), dl = sizeof decl - 1, sl = strlen(cur);
    char *out = (char *)malloc(sl + dl + 1);
    if (!out) { free(cur); *out_hit = 0; return NULL; }
    memcpy(out, cur, pre);
    memcpy(out + pre, decl, dl);
    memcpy(out + pre + dl, ins, sl - pre + 1);
    free(cur);
    return out;
}

static int compile_stage(uint64_t code, uint32_t max_size, uint32_t csize, int stage, uint32_t vs_out_mask,
                         uint64_t flags, uint64_t *out_mod, uint32_t *out_outmask, uint32_t *out_attrmask,
                         uint32_t *out_cbufmask, uint32_t *out_cbuf_size, uint32_t *out_ntex, MlnShaderBind *binds,
                         int *nbinds, MlnShaderTexSrc *texsrc, uint8_t *out_gmemf, uint32_t **out_spv,
                         uint32_t *out_spv_n, int *out_texsz) {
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
    {
        static int msets = -1;
        if (msets < 0) { const char *e = getenv("LARECOMP_MLN_MERGE_SETS"); msets = !(e && *e && strcmp(e, "0") == 0); }
        maxwell_merge_sets = msets != 0;  // b286: VS+FS in one descriptor set (FS bindings +128)
    }
    // b147: the rest of the NVN-path translator mode (exec.c translate_program, OHOS). Until now the MLN path translated
    // with the translate.c defaults (switch(pc) state machine, dynamic stacks, bitwise half, safe minmax); the第八期
    // 8-2 GLSL dump diff showed the NVN golden shaders are the structured form (if/for, static stacks, native half,
    // #define fmin min, CBP/cbw6). LARECOMP_MLN_NVTRANS=0 restores the old defaults for A/B.
    // maxwell_cb_window stays off: MLN has no CBP binding (binding 23) yet.
    {
        static int nvtrans = -1;
        if (nvtrans < 0) { const char *e = getenv("LARECOMP_MLN_NVTRANS"); nvtrans = !(e && *e && atoi(e) == 0); }
        maxwell_brx_window = nvtrans != 0;
        maxwell_static_stacks = nvtrans != 0;
        maxwell_structured = nvtrans != 0;
        maxwell_struct_skips = nvtrans != 0;
        maxwell_no_switch = false;
        maxwell_no_local_struct = false;
        maxwell_native_half = nvtrans != 0;
        maxwell_fast_minmax = nvtrans != 0;
        maxwell_cb_window = false;
    }
    // b176: legacy's compute_program_ex translates compute with maxwell_translate (= maxwell_translate_bounded with
    // const_size 0, exec.c:9038): no BRX jump-table resolution against the inline constant bank (cbuf 1).  Graphics
    // keeps passing csize (and its brx_table behavior).  LARECOMP_MLN_CS_CB1=1 restores the old compute behavior.
    size_t tr_cb1 = csize;
    if (stage == STAGE_COMPUTE) {
        const char *e = getenv("LARECOMP_MLN_CS_CB1");
        tr_cb1 = (e && *e && atoi(e)) ? csize : 0;
    }
    ShaderInfo *si = maxwell_translate_bounded((const uint8_t *)(uintptr_t)code, max_size, tr_cb1, stage, &k);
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
    const char *sfx = stage == STAGE_VERTEX ? "vs" : stage == STAGE_FRAGMENT ? "fs" : "cs";  // b174: compute dumps too
    mln_save_glsl(si->msl, code, sfx);
    char *dbg_src = glsl_dbg_patch(si->msl, stage, code);  // b99: LARECOMP_MLN_GLSLDBG
    // b562: deferred-lighting fullscreen passes rely on depth EQUAL between a z written as gl_FragDepth by a
    // depth-copy FS (exact L/255) and a layer VS whose z goes through the translator's (z+w)*0.5
    // folding, which lands 1 ulp low.  Maleoon compares in float32 (a 24-bit unorm buffer would round both to
    // the same integer), so EQUAL fails for every non-zero layer id.  Pre-quantise gl_Position.z to the 24-bit
    // unorm grid (and variants) to see which rounding the hardware's compare agrees with.
    if (stage == STAGE_VERTEX) {
        static int zq = -1;
        if (zq < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_ZQ"); zq = (e && *e) ? atoi(e) : 0; }
        if (zq) {
            const char *tail = "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;";
            char rep[512];
            const char *qexpr;
            switch (zq) {
                case 2: qexpr = "floor(gl_Position.z * 16777215.0 + 0.5) * (1.0 / 16777215.0)"; break;
                case 3: qexpr = "floor(gl_Position.z * 255.0 + 0.5) / 255.0"; break;
                case 4: qexpr = "floor(gl_Position.z * 255.0 + 0.5) * (1.0 / 255.0)"; break;
                case 5: qexpr = "(floor(gl_Position.z * 16777215.0 + 0.5) + 0.25) / 16777215.0"; break;
                default: qexpr = "floor(gl_Position.z * 16777215.0 + 0.5) / 16777215.0"; break;
            }
            snprintf(rep, sizeof rep, "%s gl_Position.z = %s;", tail, qexpr);
            char *nx = glsl_dbg_replace(dbg_src ? dbg_src : si->msl, tail, rep);
            if (nx) { free(dbg_src); dbg_src = nx; }
            LOG("[mln] zq stage=%d code=%llx mode=%d hit=%d\n", stage, (unsigned long long)code, zq, nx != NULL);
        }
    }
    // b619: vertex-stage textureSize() workaround (Maleoon VS returns a 1x1 placeholder for the query).  Direct only.
    // b663: same rewrite for the fragment stage (shadow-array layer clamp / texel sizing rely on textureSize).
    int texsz_hit = 0;
    if (stage == STAGE_VERTEX && out_texsz) {
        static int tszfix = -1;
        if (tszfix < 0) {
            const char *e = getenv("LARECOMP_MLN_DIRECT_TSZFIX");
            if (e && *e) tszfix = atoi(e) != 0;
            else tszfix = mlnDirectShadowEnabled() ? 1 : 0;
        }
        if (tszfix) {
            char *rw = ds_vs_texsz_rewrite(dbg_src ? dbg_src : si->msl, &texsz_hit);
            if (rw) {
                LOG("[mln] vs tszfix code=%llx hit=%d\n", (unsigned long long)code, texsz_hit);
                free(dbg_src);
                dbg_src = rw;
            }
        }
    } else if (stage == STAGE_FRAGMENT && out_texsz) {
        static int tszfix_fs = -1;
        if (tszfix_fs < 0) {
            const char *e = getenv("LARECOMP_MLN_DIRECT_TSZFIX_FS");
            if (e && *e) tszfix_fs = atoi(e) != 0;
            else tszfix_fs = mlnDirectShadowEnabled() ? 1 : 0;
        }
        if (tszfix_fs) {
            char *rw = ds_fs_texsz_rewrite(dbg_src ? dbg_src : si->msl, &texsz_hit);
            if (rw) {
                LOG("[mln] fs tszfix code=%llx hit=%d\n", (unsigned long long)code, texsz_hit);
                free(dbg_src);
                dbg_src = rw;
            } else {
                texsz_hit = 0;
            }
        }
    }
    uint32_t *spv = vk_glsl_to_spirv_ex(dbg_src ? dbg_src : si->msl, stage, sfx, &nwords, &hash);
    if ((!spv || !nwords) && texsz_hit) {
        LOG("[mln] %s tszfix spirv failed, retry unpatched code=%llx\n", stage == STAGE_FRAGMENT ? "fs" : "vs",
            (unsigned long long)code);
        texsz_hit = 0;
        free(dbg_src);
        dbg_src = NULL;
        spv = vk_glsl_to_spirv_ex(si->msl, stage, sfx, &nwords, &hash);
    }
    free(dbg_src);
    if (out_texsz) *out_texsz = texsz_hit;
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
            LOG("[mln] %s code=%llx: %d textures, %u bindless (handle read from a cbuf)\n", sfx, (unsigned long long)code, nt,
                nbindless);
    }
    if (out_spv) *out_spv = NULL;
    if (out_spv_n) *out_spv_n = 0;
    if (out_spv && direct_keep_spv()) {
        uint32_t *cp = (uint32_t *)malloc((size_t)nwords * sizeof(uint32_t));
        if (cp) {
            memcpy(cp, spv, (size_t)nwords * sizeof(uint32_t));
            *out_spv = cp;
            if (out_spv_n) *out_spv_n = nwords;
        }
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
    if (!g_pair_ht) { g_pair_ht = (uint32_t *)calloc(SHADER_PAIR_HT, sizeof *g_pair_ht); if (g_pair_ht) g_pair_ht_cap = SHADER_PAIR_HT; }
    // b724: grow the table instead of freezing it at 3/4 full.  The old code stopped inserting new pairs once
    // g_npairs >= 6144: those pairs then missed on every lookup (no linear-scan fallback under g_pair_ht) -> each draw
    // recompiled its shader pair + allocated a new one; the direct pipe cache followed it up to its 8192 cap and the
    // renderer dropped every draw afterwards (720p handheld run 16:10 2027-01-02: 1000 ms frames, frozen picture).
    if (g_pair_ht && (g_npairs + 1) * 4u >= g_pair_ht_cap * 3u) {
        uint32_t ncap = g_pair_ht_cap * 2u;
        uint32_t *n = (uint32_t *)calloc(ncap, sizeof *n);
        if (n) {
            free(g_pair_ht); g_pair_ht = n; g_pair_ht_cap = ncap;
            for (uint32_t i = 0; i < g_npairs; i++) {
                MlnShaderPair *q = g_pairs[i];
                uint32_t sl = shader_pair_hash(q->vs_code, q->fs_code, q->flags, q->vs_csize, q->fs_csize) & (ncap - 1u);
                while (g_pair_ht[sl]) sl = (sl + 1u) & (ncap - 1u);
                g_pair_ht[sl] = i + 1u;
            }
            LOG("[mln] shader pair table -> %u slots (pairs=%u)\n", ncap, g_npairs);
        }
    }
    if (g_pair_ht) {
        uint32_t slot = shader_pair_hash(vs_code, fs_code, flags, vs_csize, fs_csize) & (g_pair_ht_cap - 1u);
        for (uint32_t n = 0; n < g_pair_ht_cap; n++) {
            uint32_t e = g_pair_ht[slot];
            if (!e) break;
            uint32_t i = e - 1;
            if (g_pairs[i]->vs_code == vs_code && g_pairs[i]->fs_code == fs_code &&
                g_pairs[i]->flags == flags && g_pairs[i]->vs_csize == vs_csize &&
                g_pairs[i]->fs_csize == fs_csize) {
                pthread_mutex_unlock(&g_lock);
                return g_pairs[i];
            }
            slot = (slot + 1u) & (g_pair_ht_cap - 1u);
        }
    } else {
        for (uint32_t i = 0; i < g_npairs; i++) {
            if (g_pairs[i]->vs_code == vs_code && g_pairs[i]->fs_code == fs_code && g_pairs[i]->flags == flags &&
                g_pairs[i]->vs_csize == vs_csize && g_pairs[i]->fs_csize == fs_csize) {
                pthread_mutex_unlock(&g_lock);
                return g_pairs[i];
            }
        }
    }
    if (g_npairs == g_cpairs) {
        uint32_t cap = g_cpairs ? g_cpairs * 2 : 256;
        MlnShaderPair **n = (MlnShaderPair **)realloc(g_pairs, (size_t)cap * sizeof *n);
        if (!n) { g_nfail++; pthread_mutex_unlock(&g_lock); return NULL; }
        g_pairs = n; g_cpairs = cap;
    }
    MlnShaderPair *p = (MlnShaderPair *)calloc(1, sizeof *p);
    if (!p) { g_nfail++; pthread_mutex_unlock(&g_lock); return NULL; }
    g_pairs[g_npairs] = p;
    memset(p, 0, sizeof *p);
    p->vs_code = vs_code; p->fs_code = fs_code; p->flags = flags; p->vs_csize = vs_csize; p->fs_csize = fs_csize;
    p->vs_const_addr = vs_const_addr; p->vs_const_size = vs_const_size;
    p->fs_const_addr = fs_const_addr; p->fs_const_size = fs_const_size;
    int vsz_fix = 0;
    int okv = compile_stage(vs_code, vs_max, vs_csize, STAGE_VERTEX, 0, flags, &p->vs_mod, &p->vs_out_mask, &p->vs_attr_mask,
                            &p->vs_cbuf_mask, p->vs_cbuf_size, &p->vs_ntex, p->vs_binds, &p->vs_nbinds, p->vs_tex, &p->vs_gmemf,
                            &p->vs_spv, &p->vs_spv_n, &vsz_fix);
    p->vs_texsz_fix = (uint8_t)(vsz_fix ? 1 : 0);
    uint32_t fs_attr_mask = 0;
    int fsz_fix = 0;
    int okf = okv && compile_stage(fs_code, fs_max, fs_csize, STAGE_FRAGMENT, p->vs_out_mask, flags, &p->fs_mod, &p->fs_out_mask,
                                   &fs_attr_mask, &p->fs_cbuf_mask, p->fs_cbuf_size, &p->fs_ntex, p->fs_binds, &p->fs_nbinds,
                                   p->fs_tex, &p->fs_gmemf, &p->fs_spv, &p->fs_spv_n, &fsz_fix);
    p->fs_texsz_fix = (uint8_t)(fsz_fix ? 1 : 0);
    {
        static uint32_t nlog;
        if (nlog++ < 24)
            LOG("[mln] shader pair #%u vs=%llx(%u) fs=%llx(%u) flags=%llx ok=%d/%d binds=%d/%d gmem=%x/%x\n", nlog,
                (unsigned long long)vs_code, vs_csize, (unsigned long long)fs_code, fs_csize, (unsigned long long)flags, okv, okf,
                p->vs_nbinds, p->fs_nbinds, p->vs_gmemf, p->fs_gmemf);
    }
    // (the fragment's attr_mask is not kept: only the binding reflection and the masks the pipeline needs are)
    // b292: pre-merge VS+FS descriptor binds per set once (vk_desc_bind_inner used to rebuild/dedupe this every draw)
    p->desc_n = 0;
    for (uint32_t set = 0; set < 4; set++) {
        p->desc_off[set] = p->desc_n;
        for (int stg = 0; stg < 2; stg++) {
            const MlnShaderBind *sb = stg ? p->fs_binds : p->vs_binds;
            int nb = stg ? p->fs_nbinds : p->vs_nbinds;
            for (int i = 0; i < nb && p->desc_n < MLN_SHADER_MAX_BINDS * 2; i++) {
                if ((int)sb[i].set != (int)set) continue;
                int dup = 0;
                for (uint32_t j = p->desc_off[set]; j < p->desc_n; j++)
                    if (p->desc_b[j].binding == sb[i].binding) { dup = 1; break; }
                if (dup) continue;
                p->desc_b[p->desc_n] = sb[i];
                p->desc_stg[p->desc_n] = (uint8_t)stg;
                p->desc_n++;
            }
        }
        p->desc_cnt[set] = (uint16_t)(p->desc_n - p->desc_off[set]);
    }
    // b381: turn the game UBO slots (3..17) into VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC up to the device's
    // maxDescriptorSetUniformBuffersDynamic limit (same cap legacy exec.c applies).  b377 converted every slot in both
    // stages unconditionally (up to 30 dynamic bindings per set), exceeding the limit -> corrupted UBO reads.
    {
        uint32_t lim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic;
        if (lim > 64) lim = 64;
        if (getenv("LARECOMP_NO_DYN_UBO")) lim = 0;
        // b389: opt-in until the shared-pool path has content-safe snapshots (address-only dedupe is unsafe: UBO
        // bytes at one address are rewritten in place during a submission).
        { const char *ue = getenv("LARECOMP_MLN_UBOPOOL"); if (!ue || !*ue || atoi(ue) == 0) lim = 0; }
        uint32_t used = 0, minb = 3;
        { const char *mb = getenv("LARECOMP_MLN_DYN_MINB"); if (mb && *mb) { int v = atoi(mb); if (v >= 3 && v < 18) minb = (uint32_t)v; } }
        for (uint32_t b = minb; b < 18 && used < lim; b++) {
            for (uint32_t j = 0; j < p->desc_n && used < lim; j++) {
                if (p->desc_b[j].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) continue;
                if ((p->desc_b[j].binding & 127u) != b) continue;
                p->desc_b[j].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                for (uint32_t k = 0; k < p->vs_nbinds; k++)
                    if (p->vs_binds[k].set == p->desc_b[j].set && p->vs_binds[k].binding == p->desc_b[j].binding)
                        p->vs_binds[k].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                for (uint32_t k = 0; k < p->fs_nbinds; k++)
                    if (p->fs_binds[k].set == p->desc_b[j].set && p->fs_binds[k].binding == p->desc_b[j].binding)
                        p->fs_binds[k].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                used++;
            }
        }
        static uint32_t dlog;
        if (dlog++ < 8)
            LOG("[mln] dynubo limit=%u used=%u desc=%u (vs=%u fs=%u)\n", lim, used, p->desc_n, p->vs_nbinds, p->fs_nbinds);
    }
    if (okv && okf && p->vs_spv && p->fs_spv) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_VALIDATE");
        if (e && *e && atoi(e) != 0)
            mlnDirectValidatePair(p, p->vs_spv, p->vs_spv_n, p->fs_spv, p->fs_spv_n);
    }
    p->state = (okv && okf) ? 1 : 2;
    if (p->state != 1) g_nfail++;
    if (g_pair_ht) {
        uint32_t slot = shader_pair_hash(vs_code, fs_code, flags, vs_csize, fs_csize) & (g_pair_ht_cap - 1u);
        while (g_pair_ht[slot]) slot = (slot + 1u) & (g_pair_ht_cap - 1u);
        g_pair_ht[slot] = g_npairs + 1u;
    }
    g_npairs++;
    pthread_mutex_unlock(&g_lock);
    return p;
}

uint32_t mlnShaderPairCount(void) { return g_npairs; }
uint32_t mlnShaderFailCount(void) { return g_nfail; }

// b174: compute programs (stage slot 5).  The control block's workgroup size arrives already read (shim
// prog_set_shaders); everything else goes through the same compile_stage (GLSL "cs" -> SPIR-V compute module,
// reflection of set 0 bindings: cbufs 0..17, GMap 20 / GFast 21 / GMem 17, textures 32+i).
static MlnShaderCompute *g_cs;
static uint32_t g_ncs, g_ccs, g_ncsfail;

const MlnShaderCompute *mlnShaderCompute(uint64_t code, uint32_t max_size, uint32_t csize, uint64_t const_addr,
                                         uint32_t const_size, const uint32_t local[3]) {
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; i < g_ncs; i++)
        if (g_cs[i].code == code && g_cs[i].csize == csize) {
            pthread_mutex_unlock(&g_lock);
            return &g_cs[i];
        }
    if (g_ncs == g_ccs) {
        uint32_t cap = g_ccs ? g_ccs * 2 : 64;
        MlnShaderCompute *n = (MlnShaderCompute *)realloc(g_cs, (size_t)cap * sizeof(MlnShaderCompute));
        if (!n) { g_ncsfail++; pthread_mutex_unlock(&g_lock); return NULL; }
        g_cs = n;
        g_ccs = cap;
    }
    MlnShaderCompute *p = &g_cs[g_ncs];
    memset(p, 0, sizeof *p);
    p->code = code;
    p->csize = csize;
    p->idx = g_ncs + 1;
    p->const_addr = const_addr;
    p->const_size = const_size;
    for (int q = 0; q < 3; q++) p->local[q] = (local && local[q]) ? local[q] : 1;
    uint32_t out_mask = 0, attr_mask = 0, cbuf_mask = 0;
    int nb = 0;
    int ok = compile_stage(code, max_size ? max_size : 0x10000u, csize, STAGE_COMPUTE, 0, 0, &p->mod, &out_mask,
                           &attr_mask, &cbuf_mask, p->cbuf_size, &p->ntex, p->binds, &nb, p->tex, &p->gmemf,
                           &p->spv, &p->spv_n, NULL);
    p->nbinds = nb;
    p->cbuf_mask = cbuf_mask;
    p->state = ok ? 1 : 2;
    if (!ok) g_ncsfail++;
    {
        static uint32_t nlog;
        if (nlog++ < 32)
            LOG("[mln] shader cs #%u code=%llx csize=%u const=%llx+%u local=%ux%ux%u ok=%d binds=%d ntex=%u gmem=%x\n", nlog,
                (unsigned long long)code, csize, (unsigned long long)const_addr, const_size, p->local[0], p->local[1],
                p->local[2], ok, nb, p->ntex, p->gmemf);
    }
    g_ncs++;
    pthread_mutex_unlock(&g_lock);
    return p;
}
uint32_t mlnShaderComputeCount(void) { return g_ncs; }
uint32_t mlnShaderComputeFailCount(void) { return g_ncsfail; }