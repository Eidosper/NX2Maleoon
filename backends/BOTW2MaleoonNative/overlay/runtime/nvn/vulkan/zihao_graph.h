// zihao_graph.h - Zihao (the purple-hair brush), the second backend for BOTW: the frame graph.
//
// Zihao's goals: short term it takes over the parts of the frame that can be done better than the first backend
// (exec.c), starting with the G-buffer pass -> opaque deferred lighting pass as subpasses of ONE render pass,
// the later subpass reading the earlier subpass's colour attachments as input attachments (subpassLoad) at the
// same pixel (doc-botw: the Zihao backend document, and the BOTWRecomp Tile-Native feasibility report of
// 2026-12-22). Long term it replaces the first backend.
//
// This file is the bookkeeping and the judge, not the executor: plain C, no Vulkan and no runtime headers.
//   - recording: the executor (a hook in exec.c first, Zihao itself later) reports one frame as passes: the pass's
//     attachments (ZihaoPassDesc), what its draws and clears write (zihao_pass_draw / zihao_pass_write), what textures the
//     pass reads and how (zihao_pass_read: ZIHAO_READ_FETCH / SAMPLED / VERTEX / COPY), and out-of-pass accesses
//     (zihao_frame_copy / zihao_frame_access: copies, blits, snapshots, dispatches).
//   - analysis:  zihao_frame_end() walks the passes and groups consecutive ones that could be subpasses of one render
//     pass: SURE (all rules hold), MAYBE (a caveat: sRGB input attachment, an attachment written twice, MSAA, a
//     different depth attachment), the rest are not candidates. Every group comes with its tile-memory bytes per
//     pixel, the KB that is at 16x16 / 32x32 / 64x64 tiles, and the store traffic that would go away when the
//     group's attachments are never read again after it (storeOp = DONT_CARE).
//   - reports:   zihao_report_text() for a log, zihao_report_csv() for the evidence CSVs in doc-botw.
//
// Nothing calls this module yet: it is written ahead of the hook and compiles into the runtime unchanged.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZIHAO_MAX_COLOR 8      // colour attachments of one subpass (and of one pass)
#define ZIHAO_MAX_SUBPASS 8    // most subpasses one merged group takes
#define ZIHAO_ATT_DEPTH 8      // slot number of depth / stencil in written masks and slot arguments
#define ZIHAO_DEPTH_BIT (1u << ZIHAO_ATT_DEPTH)

// ---- attachment formats (the executor maps VkFormat to these; only what a render target is seen as here) ----
typedef enum {
    ZIHAO_FMT_UNKNOWN = 0,
    ZIHAO_FMT_R8,          // 1 B/px
    ZIHAO_FMT_R8G8,        // 2
    ZIHAO_FMT_RGBA8,       // 4
    ZIHAO_FMT_RGBA8_SRGB,  // 4, sRGB
    ZIHAO_FMT_R11G11B10,   // 4, B10G11R11_UFLOAT_PACK32 / A2B10G10R10 (32-bit packed)
    ZIHAO_FMT_R16F,        // 2
    ZIHAO_FMT_RG16F,       // 4
    ZIHAO_FMT_R32F,        // 4
    ZIHAO_FMT_RGBA16F,     // 8
    ZIHAO_FMT_RGBA16,      // 8
    ZIHAO_FMT_RGBA32F,     // 16
    ZIHAO_FMT_D16,         // 2, depth
    ZIHAO_FMT_D32F,        // 4, depth
    ZIHAO_FMT_D24S8,       // 4, depth + stencil
    ZIHAO_FMT_D32FS8,      // 8, depth + stencil as drivers allocate it (the spec's 4 + 1 padded)
    ZIHAO_FMT_R32,         // 4, R32_UINT / SINT (R32_SFLOAT is ZIHAO_FMT_R32F)
    ZIHAO_FMT_RG32F,       // 8, R32G32_SFLOAT / UINT / SINT
    ZIHAO_FMT_R16,         // 2, R16_UNORM / SNORM / UINT / SINT
    ZIHAO_FMT_RG16,        // 4, R16G16_UNORM / SNORM / UINT / SINT
    ZIHAO_FMT_PACK16,      // 2, R4G4B4A4 / R5G6B5 / R5G5B5A1
    ZIHAO_FMT_X8D24,       // 4, depth only: VK_FORMAT_X8_D24_UNORM_PACK32 (Maleoon turns NVN depth16 into this)
    ZIHAO_FMT_S8,          // 1, stencil only (VK_FORMAT_S8_UINT)
    ZIHAO_FMT_COUNT
} ZihaoFmt;

uint8_t zihao_fmt_bpp(ZihaoFmt f);         // bytes per pixel (0: unknown)
bool zihao_fmt_srgb(ZihaoFmt f);           // an sRGB colour format
bool zihao_fmt_depth(ZihaoFmt f);          // depth / stencil
const char *zihao_fmt_name(ZihaoFmt f);    // "RGBA8", "D32F", ... or "?"

// ---- pass description ----
typedef enum { ZIHAO_LOAD_LOAD = 0, ZIHAO_LOAD_CLEAR = 1, ZIHAO_LOAD_DONT_CARE = 2 } ZihaoLoadOp;
typedef enum { ZIHAO_STORE_STORE = 0, ZIHAO_STORE_DONT_CARE = 1 } ZihaoStoreOp;

typedef struct ZihaoAtt {
    uint64_t res;    // resource id (opaque to Zihao, 0: slot empty)
    uint8_t fmt;     // ZihaoFmt
    uint8_t load;    // ZihaoLoadOp
    uint8_t store;   // ZihaoStoreOp
    uint32_t vkfmt;  // the Vulkan format the recorder saw (0: not recorded). The executor builds its render pass
                     // attachments from this; only fmt (the ZihaoFmt class) is compared by the merge rules.
    // clear value of the pass's load operation, recorded for the executor's merged render pass: colour slots use
    // clear_color, the depth / stencil attachment clear_depth / clear_stencil. Zero unless load == ZIHAO_LOAD_CLEAR.
    float clear_color[4];
    float clear_depth;
    uint32_t clear_stencil;
} ZihaoAtt;

// res: how the recorder numbers what a pass binds (Zihao only compares and counts the numbers):
//   - one id per image VIEW a pass can be attached to: the Vulkan image identity together with the view's layer base,
//     layer count, mip base, mip count, view format and view type. The same image through another layer / mip / view
//     format is another res; the same view across the passes of a frame must get the same id (hash those fields into
//     an opaque 64-bit id; a bare NvnTexture pointer is NOT enough).
//   - one image bound to several colour slots of a pass (BOTW's G-buffer binds albedo / normals twice): the recorder
//     follows the first backend's begin_pass(): the slot the draws write stays bound, the inactive duplicate slots are
//     recorded with res = 0 (slot order kept), and zihao_pass_draw() sets only the active slot's bit. A descriptor
//     that still holds the same res in two slots is counted once (distinct images), marks its group MAYBE
//     (ZIHAO_WHY_DUP_SLOT) and its plan not executable (ZIHAO_GAP_DUP_SLOT).
//   - the same res with two different formats / kinds across the passes of a group is never silently unified: the
//     group becomes MAYBE (ZIHAO_WHY_FMT) and zihao_plan_build() refuses it.

typedef enum {
    ZIHAO_VIEW_FULL = 0,   // covers the whole attachment: (0, 0, width, height)
    ZIHAO_VIEW_RECT = 1,   // the rect below (pixels)
    ZIHAO_VIEW_MIXED = 2,  // the pass's draws do not agree on one rectangle
} ZihaoViewKind;

typedef struct ZihaoRect {
    int32_t x, y, w, h;  // pixels
} ZihaoRect;

typedef struct ZihaoPassDesc {
    uint32_t width, height;   // pixels
    uint8_t samples;          // 1: no MSAA
    uint8_t ncolor;           // 0..ZIHAO_MAX_COLOR: colour slots described
    ZihaoAtt color[ZIHAO_MAX_COLOR];
    ZihaoAtt depth;              // res == 0: no depth / stencil
    // viewport / scissor of the pass's draws. Zero-initialised = FULL (covers the attachment): a caller that does not
    // track them promises full rectangles. subpassLoad() reads the same pixel, so zihao_can_join() refuses to merge
    // passes whose effective rectangles (FULL -> 0,0,w,h) differ or are MIXED (ZIHAO_WHY_VIEW).
    uint8_t view_kind;           // ZihaoViewKind
    uint8_t scissor_kind;        // ZihaoViewKind
    ZihaoRect view;              // valid when view_kind == ZIHAO_VIEW_RECT
    ZihaoRect scissor;           // valid when scissor_kind == ZIHAO_VIEW_RECT
} ZihaoPassDesc;

// How a pass reads a texture (the executor classifies: it alone knows the stage, the view and the sampler state):
typedef enum {
    // fragment-stage 2D read of one of this pass's own colour targets, meant as a read of the same pixel: a
    // subpass input attachment read (subpassLoad) once zihao_glsl_input_att() accepts the shader variant
    ZIHAO_READ_FETCH = 1,
    ZIHAO_READ_SAMPLED = 2,  // sampled read (sampler, any coordinate): needs the whole image
    ZIHAO_READ_VERTEX = 3,   // sampled in the vertex stage: never an input attachment
    ZIHAO_READ_COPY = 4,     // copy, blit, snapshot, storage: needs the whole image, never tile-local
} ZihaoReadKind;

// ---- results ----
typedef enum { ZIHAO_MERGE_NO = 0, ZIHAO_MERGE_MAYBE = 1, ZIHAO_MERGE_SURE = 2 } ZihaoMerge;

// ZIHAO_WHY_*: why a group is only MAYBE (bits in ZihaoGroup.why), or why the pass after a group was refused
// (bits in ZihaoGroup.stop - what stopped the chain there).
enum {
    ZIHAO_WHY_SHAPE = 1u << 0,       // different size or sample count
    ZIHAO_WHY_SAMPLED = 1u << 1,     // a read of a group-written attachment is a sampled / copy read (not subpassLoad)
    ZIHAO_WHY_VERTEX = 1u << 2,      // a read of a group-written attachment happens in the vertex stage
    ZIHAO_WHY_DEPTH_READ = 1u << 3,  // depth / stencil of the group is read by the pass
    ZIHAO_WHY_DEPTH_BOTH = 1u << 4,  // two subpasses would write depth / stencil (only one may)
    ZIHAO_WHY_MANY_COLOR = 1u << 5,  // later subpass has more than 4 colour attachments, or the group > 8 colour images
    ZIHAO_WHY_SRGB = 1u << 6,        // an sRGB attachment is read as an input attachment (Maleoon: needs a device probe)
    ZIHAO_WHY_MSAA = 1u << 7,        // multisampled attachments
    ZIHAO_WHY_EXTERNAL = 1u << 8,    // an out-of-pass access touched a group attachment between the passes
    ZIHAO_WHY_REWRITE = 1u << 9,     // the pass writes an attachment an earlier subpass of the group already wrote
    ZIHAO_WHY_DEPTH_DIFF = 1u << 10, // the pass has a depth attachment that is not the group's
    ZIHAO_WHY_LIMIT = 1u << 11,      // ZIHAO_MAX_SUBPASS reached
    ZIHAO_WHY_EMPTY = 1u << 12,      // the pass has no attachment at all
    ZIHAO_WHY_FEEDBACK = 1u << 13,   // a pass reads its own colour attachment (same-subpass feedback: only the feedback
                                     // path of exec.c does that today; the merged plan leaves it to the probe)
    ZIHAO_WHY_DUP_SLOT = 1u << 14,   // a pass binds one image to several colour slots (the recorder should have zeroed
                                     // the inactive slots like begin_pass does; counts as one image, not executable)
    ZIHAO_WHY_FMT = 1u << 15,        // the same res with two formats / kinds (colour vs depth) across the group
    ZIHAO_WHY_VIEW = 1u << 16,       // viewport / scissor differ between passes, or MIXED inside a pass
    ZIHAO_WHY_RBW = 1u << 17,        // read before write: an earlier pass read an image a later subpass adds as an
                                     // attachment (a same-pixel FETCH of an already-written colour is the only allowed one)
    ZIHAO_WHY_UNCLOSED = 1u << 18,   // a pass was never ended (zihao_pass_begin of the next pass / frame_end closed it)
};

typedef struct ZihaoGroup {
    int first, count;           // passes [first, first + count), count >= 2
    uint8_t verdict;            // ZihaoMerge
    uint32_t why;               // ZIHAO_WHY_* that make it MAYBE (0: SURE)
    uint32_t stop;              // ZIHAO_WHY_* that refused the next pass (0: end of frame)
    uint32_t width, height;
    uint32_t bpp;               // bytes per pixel of tile memory the merged render pass holds
    uint16_t ncolor_images;     // distinct colour images in the group
    uint8_t n_depth;            // distinct depth / stencil images in the group (0, 1, or more when DEPTH_DIFF)
    uint32_t tile_kb[3];        // bpp * 16x16 / 32x32 / 64x64 pixels, KB rounded up
    uint32_t store_save_px;     // B/px of written attachments no later pass loads or reads: storeOp DONT_CARE
    uint8_t n_store_save;       // how many attachments that is
    uint64_t store_save_bytes;  // store_save_px * width * height
} ZihaoGroup;

typedef struct ZihaoGraph ZihaoGraph;
typedef void (*ZihaoWriteFn)(void *ctx, const char *s, size_t n);

#define ZIHAO_CSV_HEADER "frame,group,first,count,verdict,why,stop,width,height,bpp,tile16_kb,tile32_kb,tile64_kb,ncolor_images,n_depth,store_save_px,n_store_save,store_save_bytes\n"

// ---- graph ----
ZihaoGraph *zihao_graph_new(void);
void zihao_graph_free(ZihaoGraph *g);

// ---- recording: one frame at a time; zihao_frame_begin() drops the previous frame's records ----
void zihao_frame_begin(ZihaoGraph *g, uint64_t frame_no);
int zihao_pass_begin(ZihaoGraph *g, const ZihaoPassDesc *d);                // -> pass index, -1 on error
void zihao_pass_write(ZihaoGraph *g, int pass, uint32_t mask);           // attachments written outside draws (clear, copy)
void zihao_pass_draw(ZihaoGraph *g, int pass, uint32_t written, uint64_t prog);  // bit k: colour slot k, ZIHAO_DEPTH_BIT
void zihao_pass_read(ZihaoGraph *g, int pass, uint64_t res, ZihaoReadKind kind, uint8_t slot);
void zihao_pass_end(ZihaoGraph *g, int pass);

// out-of-pass accesses (copies, blits, dispatches, snapshots), in call order between passes
void zihao_frame_copy(ZihaoGraph *g, uint64_t src, uint64_t dst);
void zihao_frame_access(ZihaoGraph *g, uint64_t res, bool write);

// ---- analysis (after the frame's last pass_end; results stay until the next zihao_frame_begin) ----
void zihao_frame_end(ZihaoGraph *g);

int zihao_pass_count(const ZihaoGraph *g);
const ZihaoPassDesc *zihao_pass_desc(const ZihaoGraph *g, int i);
uint32_t zihao_pass_written(const ZihaoGraph *g, int i);      // draws or clears (zihao_pass_write / zihao_pass_draw)
uint32_t zihao_pass_clear_written(const ZihaoGraph *g, int i);  // what zihao_pass_write reported only (clears)
uint32_t zihao_pass_draws(const ZihaoGraph *g, int i);
uint64_t zihao_frame_no(const ZihaoGraph *g);

// what pass i reads, in recording order: res, kind (ZihaoReadKind) and the shader's texture slot
typedef struct ZihaoReadInfo {
    uint64_t res;
    uint8_t kind;
    uint8_t slot;
} ZihaoReadInfo;
int zihao_pass_read_count(const ZihaoGraph *g, int i);
bool zihao_pass_read_at(const ZihaoGraph *g, int i, int k, ZihaoReadInfo *out);
// passes that were never ended: zihao_pass_begin() of a following pass or zihao_frame_end() closed them, flagged
// ZIHAO_WHY_UNCLOSED; they never join or anchor a group (their extent is unknown)
int zihao_unclosed_count(const ZihaoGraph *g);

int zihao_group_count(const ZihaoGraph *g);
const ZihaoGroup *zihao_group(const ZihaoGraph *g, int i);
// res is written by the group and nothing after the group loads, reads or touches it: its storeOp may be DONT_CARE
// after the merged render pass (the per-attachment form of ZihaoGroup.store_save_*)
bool zihao_group_discardable(const ZihaoGraph *g, int group, uint64_t res);

const char *zihao_verdict_name(ZihaoMerge v);   // "NO" / "MAYBE" / "SURE"
// "shape|sampled|..." for a ZIHAO_WHY_* mask ("" for 0); returns the length written
size_t zihao_why_text(uint32_t bits, char *buf, size_t len);

// reports: text for the log, CSV rows for evidence (header: ZIHAO_CSV_HEADER)
void zihao_report_text(const ZihaoGraph *g, ZihaoWriteFn fn, void *ctx);
void zihao_report_csv(const ZihaoGraph *g, ZihaoWriteFn fn, void *ctx);

#ifdef __cplusplus
}
#endif