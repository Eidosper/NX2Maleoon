// Pass debugger shared by both backends (legacy NVN exec.c and MLN mln_vk.c); see passdbg.c and tools/pass_debugger.py.
// Off unless a dump is requested (LARECOMP_PASSDUMP or the passdump_req file) or a control list (skipfs / attctl /
// drawctl) is present, so the hot path of a normal run costs nothing but a couple of cached checks.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// One render-target attachment as the dump lists it (c0..c7 / depth).
typedef struct PassdbgAtt {
    const void *tex;  // texture object (its address is the attachment's ser number)
    int w, h;
    uint32_t fmt;     // backend format enum (NVN format for both NVN and MLN, as the texture carries it)
    uint32_t vk;      // Vulkan format value
} PassdbgAtt;

// Per-draw geometry as the draw is submitted: the viewport (x, y, w, h; the guest state, before any backend-side
// scaling), the scissor the draw runs with, and the size of the render target it draws into. Lets an NVN/MLN passdump
// diff show draws whose viewport / target size differ (a layer drawn at the wrong size).
typedef struct PassdbgGeom {
    float vp_x, vp_y, vp_w, vp_h;
    int32_t sc_x, sc_y, sc_w, sc_h;
    uint32_t tgt_w, tgt_h;
} PassdbgGeom;

// fs/vs key: FNV-1a of the shader's code bytes at code_addr+0x30 (0x200 bytes) - the same hash exec.c uses for
// LARECOMP_SKIP_FSHASH, so the NVN and MLN paths give the same key for the same shader and the tool's fs prefixes work
// on both.
uint64_t passdbg_key(uint64_t code_addr);

// True when something needs the caller to look at this draw: a dump is being recorded, or skipfs/attctl has entries.
bool passdbg_watch(void);
bool passdbg_armed(void);
bool passdbg_pass_open(void);
bool passdbg_skip_fs(uint64_t fs_key);
uint32_t passdbg_att_mask(uint64_t fs_key);

void passdbg_pass_begin(int ncolor, const PassdbgAtt *col, const PassdbgAtt *depth);
void passdbg_pass_end(void);
void passdbg_draw(uint64_t vs_key, uint64_t fs_key, uint32_t blend, uint32_t cmask, uint32_t count, const PassdbgGeom *geom);

// Called after a frame is presented: cur_frame = frames presented so far (renderer_present_count()).
// flush writes passdump/f<frame>/index.txt for the armed frame; arm_check arms an upcoming frame on request.
void passdbg_frame_flush(uint64_t frame);
void passdbg_frame_arm_check(uint64_t cur_frame);

// b94: the armed frame's dump directory (<data root>/android/passdump/f<frame>, created on demand; NULL when no frame
// is armed).  The MLN backend writes its per-pass colour-target images (p<pass id>.png) there, next to index.txt.
const char *passdbg_dump_dir(char *buf, size_t n);
// The pass id of the pass currently open (its ordinal in the armed frame; -1 outside a pass / not armed).
int passdbg_cur_id(void);

#ifdef __cplusplus
}
#endif