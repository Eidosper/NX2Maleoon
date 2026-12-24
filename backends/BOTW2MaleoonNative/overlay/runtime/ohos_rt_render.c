// RT-P1 (Maxwell capture -> BLAS/TLAS) and RT-P2a (XEG VisibleMask RTAO -> scene composite) for OHOS.
// Default OFF.  Everything is gated behind ohos_rt_effective(); with ray tracing off this file creates no
// Vulkan objects and records nothing.  First version is experimental: persistent per-mesh BLAS cache, per-frame
// TLAS, half-resolution R8G8 AO mask multiplied into the RS_SCENE image just before the UI samples it.
#if defined(__OHOS__)
#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <volk.h>
#include "rt.h"
#include "vk.h"
#include "ohos_rt.h"
#include "ohos_rt_render.h"

#define RT_TAG "[rt] "
#define RT_LOG(...) do { fprintf(stderr, RT_TAG __VA_ARGS__); fflush(stderr); } while (0)

extern uint64_t renderer_present_count(void);

#ifndef VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
#error "volk/headers must expose VK_KHR_acceleration_structure"
#endif

// ---- XEG VisibleMask ABI (kept local so this file does not include xengine headers next to volk) ----
typedef void *OhosXegRTVisibleMask;
typedef struct OhosXegRTShadowAOCreateInfo {
    int sType;  // XEG_STRUCTURE_TYPE_RT_SHADOWAO_CREATE_INFO = 0
    const void *pNext;
    VkExtent2D rtInputGbufferSize;
    VkExtent2D rtShadowAOSize;
    bool enableRTShadow;
    bool enableRTAO;
    int traversalMode;  // 0 default, 1 performances
    int denoiseMode;    // 0 none, 1 quality, 2 balanced, 3 performances
    bool aoOnlyInShadow;
    bool reverseZ;
} OhosXegRTShadowAOCreateInfo;

typedef struct OhosXegRTShadowParameters {
    float rayTMax, rayTMin;
    float sunDirection[3];
    float raySourceAngleInDegree;
    uint32_t shadowCullMask;
    float shadowCullDistance;
    uint32_t rayPerPixel;
} OhosXegRTShadowParameters;

typedef struct OhosXegRTAOParameters {
    float rayTMax, rayTMin;
    float aoIntensity;
    float aoNormalBias;
    uint32_t aoCullMask;
    float aoCullDistance;
    uint32_t rayPerPixel;
} OhosXegRTAOParameters;

typedef struct OhosXegRTShadowAODenoiserParameters {
    float temporalBlendFactor;
    float positionConstantDistance;
    uint32_t spatialDenoiseTimes;
    float ghostingAlpha;
    float spatialNormalWeight;
    uint32_t spatialMaxKernelStep;
} OhosXegRTShadowAODenoiserParameters;

typedef struct OhosXegRTShadowAODescription {
    int sType;  // XEG_STRUCTURE_TYPE_RT_SHADOWAO_DESCRIPTION = 1
    const void *pNext;
    VkImageView inputDepthImage;
    VkImageView inputNormalImage;
    VkImageView inputMotionVectorImage;
    VkImageView outputShadowAOImage;
    VkAccelerationStructureKHR accelerationStructure;
    bool isAsInTranslatedSpace;
    float translatedViewMatrix[16];
    float viewMatrix[16];
    float projectionMatrix[16];
    float worldCameraOrigin[3];
    bool ndcFlipY;
    const OhosXegRTShadowParameters *pRtShadowParameters;
    const OhosXegRTAOParameters *pRtAOParameters;
    const OhosXegRTShadowAODenoiserParameters *pRtShadowAODenoiserParameters;
} OhosXegRTShadowAODescription;

typedef VkResult(VKAPI_PTR *PFN_OhosXegCreateRTVisibleMask)(VkDevice, const void *, OhosXegRTVisibleMask *);
typedef VkResult(VKAPI_PTR *PFN_OhosXegCmdRenderRTVisibleMask)(VkCommandBuffer, OhosXegRTVisibleMask, const void *);
typedef void(VKAPI_PTR *PFN_OhosXegDestroyRTVisibleMask)(OhosXegRTVisibleMask);

// ---- XEG RTReflection ABI (xeg_vulkan_rt_reflection.h; local so volk stays isolated here) ----
typedef void *OhosXegRTReflection;
typedef struct OhosXegRTReflectionCreateInfo {
    int sType;  // XEG_STRUCTURE_TYPE_RT_REFLECTION_CREATE_INFO = 2
    const void *pNext;
    VkExtent2D renderSize;
    bool enableFastTrace;
} OhosXegRTReflectionCreateInfo;
typedef struct OhosXegRTReflectionDescription {
    int sType;  // XEG_STRUCTURE_TYPE_RT_REFLECTION_DESCRIPTION = 3
    const void *pNext;
    VkImageView inputRayOriginImage;
    VkImageView inputRayDirectionImage;
    VkImageView outputReflectionInfoImage;
    VkAccelerationStructureKHR accelerationStructure;
    float rayMin, rayMax;
    uint32_t reflectionCullMask;  // upper 24 bits rayFlags, lower 8 bits cullMask
} OhosXegRTReflectionDescription;
typedef VkResult(VKAPI_PTR *PFN_OhosXegCreateRTReflection)(VkDevice, const void *, OhosXegRTReflection *);
typedef VkResult(VKAPI_PTR *PFN_OhosXegCmdRenderRTReflection)(VkCommandBuffer, OhosXegRTReflection, const void *);
typedef void(VKAPI_PTR *PFN_OhosXegDestroyRTReflection)(OhosXegRTReflection);

// ---- tunables (ini / env read in ohos_rt.c; these are fixed memory budget knobs) ----
#define RT_CAP_MAX_MESHES 2048u
#define RT_CAP_HASH_SIZE 8192u
#define RT_CAP_MAX_VERTS_PER_MESH (1u << 18)  // 262144 verts = 4 MiB slot
#define RT_CAP_MAX_INSTANCES 2048u
#define RT_CAP_INDEX_POOL_BYTES (16ull << 20)

// One persistent XEG VisibleMask instance + its input/output images per G-buffer resolution.  BOTW alternates
// scene passes / dynamic resolution can change sizes; recreating the XEG object every pass was both slow and
// tore down the denoiser's temporal history.
typedef struct RtSlot {
    bool used;
    uint32_t in_w, in_h, out_w, out_h;
    VkFormat depth_fmt, normal_fmt;
    VkImage depth_copy, normal_copy, ao_img;
    VmaAllocation depth_alloc, normal_alloc, ao_alloc;
    VkImageView depth_view, normal_view, ao_view;
    OhosXegRTVisibleMask xeg;
    uint64_t mask_frame;
    uint64_t last_use;

    // RT-P3 reflection resources (lazy, only allocated when rt_reflection_strength > 0)
    VkFormat mat_fmt;
    uint32_t mat_w, mat_h;
    VkImage mat_copy;
    VmaAllocation mat_alloc;
    VkImageView mat_view;
    bool refl_ready;
    uint32_t refl_w, refl_h;
    VkImage refl_origin_img, refl_dir_img, refl_hit_img, refl_color_img;
    VmaAllocation refl_origin_alloc, refl_dir_alloc, refl_hit_alloc, refl_color_alloc;
    VkImageView refl_origin_view, refl_dir_view, refl_hit_view, refl_color_view;
    OhosXegRTReflection xeg_refl;
    bool xeg_refl_failed;
    uint64_t refl_frame;
} RtSlot;

typedef struct {
    bool init_attempted, active, xeg_loaded, xeg_failed;
    bool in_scene, vp_valid;
    uint64_t pass_id, mask_frame;
    float vp_rows[16];
    int vp_flip_y, vp_flip_x, vp_depth_minus_one;
    bool have_matrix;
    float clip_to_rt_col[16];   // column-major for GLSL (T(-origin) * inv(M))
    float proj_rel_col[16];     // column-major: M * T(origin)
    float inv_proj_rel_col[16]; // column-major inverse of proj_rel_col (reflection ray-gen / resolve)
    float cam_rel[3];           // camera center in captured/translated space

    VkBuffer cap_buf;
    VmaAllocation cap_alloc;
    VkDeviceAddress cap_addr;
    VkDeviceSize cap_size;
    uint64_t cap_used_slots;  // vec4 slots used

    VkBuffer idx_pool;
    VmaAllocation idx_pool_alloc;
    uint8_t *idx_pool_ptr;
    VkDeviceSize idx_pool_used;
    VkDeviceAddress idx_pool_addr;

    VkBuffer inst_buf;
    VmaAllocation inst_alloc;
    uint8_t *inst_ptr;
    VkDeviceAddress inst_addr;

    VkAccelerationStructureKHR tlas;
    VkBuffer tlas_buf;
    VmaAllocation tlas_alloc;
    VkDeviceAddress tlas_addr;
    VkDeviceAddress tlas_scratch_addr;
    VkBuffer tlas_scratch_buf;
    VmaAllocation tlas_scratch_alloc;

    PFN_OhosXegCreateRTVisibleMask xeg_create;
    PFN_OhosXegCmdRenderRTVisibleMask xeg_cmd;
    PFN_OhosXegDestroyRTVisibleMask xeg_destroy;
    bool xeg_cmd_failed_logged;

    PFN_OhosXegCreateRTReflection xeg_refl_create;
    PFN_OhosXegCmdRenderRTReflection xeg_refl_cmd;
    PFN_OhosXegDestroyRTReflection xeg_refl_destroy;
    bool xeg_refl_loaded, xeg_refl_failed;
    bool refl_pipe_tried, refl_pipe_ok;
    VkDescriptorSetLayout refl_gen_set_layout, refl_res_set_layout;
    VkPipelineLayout refl_gen_layout, refl_res_layout;
    VkPipeline refl_gen_pipe, refl_res_pipe;
    uint64_t refl_frames, refl_failed_logged;

    uint32_t frame_count, skipped_draws, capped_draws;
    uint32_t stats_frame_meshes, stats_frame_verts;
    uint64_t stats_bytes_as;
    char status[128];
} RtState;

typedef struct RtMesh {
    uint64_t key;
    bool used, indexed, built;
    uint32_t ivcount, icount, itype;
    uint32_t last_pass;
    uint32_t last_frame;
    VkAccelerationStructureKHR blas;
    VkBuffer blas_buf;
    VmaAllocation blas_alloc;
    VkBuffer scratch_buf;
    VmaAllocation scratch_alloc;
    VkDeviceAddress blas_addr;
    VkDeviceAddress v_addr;
    VkDeviceAddress ib_addr;
    uint64_t bytes;
} RtMesh;

static RtState g;
static float g_sun_dir[3] = {0.3f, -1.0f, 0.2f};  // directional light travel direction (world axes, y down)
static bool g_sun_valid;
static int g_sun_logged;
#define RT_SLOTS 2
static RtSlot g_slots[RT_SLOTS];
static RtSlot *g_slot;  // slot of the last finished RTAO pass (AO mask source)
static uint64_t g_slot_seq;
static RtMesh *g_meshes;
static uint32_t g_nmesh;
static int32_t *g_hash;  // mesh index + 1
static uint32_t *g_frame_meshes;
static uint32_t g_nframe;
static bool g_draw_active;
static uint32_t g_draw_mesh;
// Single-RT-per-frame accumulation.  BOTW's main G-buffer is drawn in many RS_SCENE render passes per presented
// frame; the old code copied the G-buffer and built BLAS/TLAS + called XEG on every pass (10+ times a frame).
static uint64_t g_frame_id;
static bool g_frame_started, g_frame_pending, g_mask_prepared;
static void *g_pend_depth, *g_pend_normal, *g_pend_mat;
static int g_pend_df, g_pend_nf, g_pend_mf;
static uint32_t g_pend_dw, g_pend_dh, g_pend_nw, g_pend_nh, g_pend_mw, g_pend_mh;
static uint32_t g_passes_this_frame, g_passes_logged;
static RtSlot *g_refl_slot;  // slot whose reflection ray-gen + XEG trace ran this frame
static uint64_t g_refl_prepared_frame, g_refl_resolved_frame;

// ------------------------------------------------------------------ matrix (row-major doubles)
static void mat_mul(const double a[16], const double b[16], double o[16]) {
    double t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            double s = 0;
            for (int k = 0; k < 4; k++) s += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = s;
        }
    memcpy(o, t, sizeof t);
}
static bool mat_inv(const double m[16], double o[16]) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            a[r][c] = m[r * 4 + c];
            a[r][c + 4] = r == c ? 1.0 : 0.0;
        }
    for (int col = 0; col < 4; col++) {
        int piv = col;
        for (int r = col + 1; r < 4; r++)
            if (fabs(a[r][col]) > fabs(a[piv][col])) piv = r;
        if (fabs(a[piv][col]) < 1e-20) return false;
        if (piv != col)
            for (int c = 0; c < 8; c++) { double t = a[col][c]; a[col][c] = a[piv][c]; a[piv][c] = t; }
        double d = a[col][col];
        for (int c = 0; c < 8; c++) a[col][c] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == col) continue;
            double f = a[r][col];
            if (f == 0) continue;
            for (int c = 0; c < 8; c++) a[r][c] -= f * a[col][c];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[r * 4 + c] = a[r][c + 4];
    return true;
}
static double det3(double a, double b, double c, double d, double e, double f, double g, double h, double i) {
    return a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
}
// Camera centre (homogeneous) of a 4x4 projective matrix: null vector of rows x=0, y=0, w=0.
static void camera_center(const double p[16], double c[4]) {
    double rows[3][4];
    memcpy(rows[0], p + 0, 4 * sizeof(double));
    memcpy(rows[1], p + 4, 4 * sizeof(double));
    memcpy(rows[2], p + 12, 4 * sizeof(double));
    for (int col = 0; col < 4; col++) {
        double m[3][3];
        int cc = 0;
        for (int j = 0; j < 4; j++) {
            if (j == col) continue;
            for (int r = 0; r < 3; r++) m[r][cc] = rows[r][j];
            cc++;
        }
        double d = det3(m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[2][0], m[2][1], m[2][2]);
        c[col] = (col & 1) ? -d : d;
    }
}
static void mat_to_col(const double m[16], float out[16]) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[c * 4 + r] = (float)m[r * 4 + c];
}

// Recompute clip_to_rt and projection from the captured VP rows + current epilogue flags.
// We translate the world so that the camera centre is at the origin (classic camera-relative rendering):
//   local = world - C,  clip = M * world = (M * T(C)) * local,  C is the right-null vector of VP (rows 0,1,3).
//   clip_to_rt = T(-C) * inv(M),  proj_rel = M * T(C),  cam_rel = (0,0,0).
static void update_matrices(void) {
    if (!g.vp_valid) return;
    double vp[16];
    for (int i = 0; i < 16; i++) vp[i] = g.vp_rows[i];
    static int um_fail_logged, um_ok_logged;
    double cc[4];
    camera_center(vp, cc);
    if (fabs(cc[3]) < 1e-12) {
        if (um_fail_logged++ < 3) RT_LOG("camera center cc.w=%.3g (vp row3 %.4g %.4g %.4g %.4g)\n", cc[3], vp[12], vp[13], vp[14], vp[15]);
        g.have_matrix = false;
        return;
    }
    double C[3] = {cc[0] / cc[3], cc[1] / cc[3], cc[2] / cc[3]};
    for (int i = 0; i < 3; i++)
        if (!isfinite(C[i]) || fabs(C[i]) > 1e8) {
            if (um_fail_logged++ < 3) RT_LOG("camera center bad: %.3g %.3g %.3g (cc %.3g %.3g %.3g %.3g)\n", C[0], C[1], C[2], cc[0], cc[1], cc[2], cc[3]);
            g.have_matrix = false;
            return;
        }
    // Effective vertex transform M = Td * Sflip * VP (same order as the translate.c epilogue: y flip, x flip, z remap).
    double S[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (g.vp_flip_y) S[5] = -1.0;
    if (g.vp_flip_x) S[0] = -1.0;
    if (g.vp_depth_minus_one) {
        // z' = (z + w) / 2, w' = w: row 2 = (0,0,0.5,0) + row 3 * 0.5 = (0,0,0.5,0.5)
        double Td[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0.5, 0.5, 0, 0, 0, 1};
        double S2[16];
        mat_mul(Td, S, S2);
        memcpy(S, S2, sizeof S);
    }
    double M[16], invM[16];
    mat_mul(S, vp, M);
    if (!mat_inv(M, invM)) {
        if (um_fail_logged++ < 3) RT_LOG("matrix singular: camera=(%.1f %.1f %.1f) flips=%d%d d1=%d\n", C[0], C[1], C[2],
                                         g.vp_flip_y, g.vp_flip_x, g.vp_depth_minus_one);
        g.have_matrix = false;
        return;
    }
    // clip_to_rt = T(-C) * invM: subtract C*w from the world xyz rows (w row unchanged).
    double c2r[16];
    memcpy(c2r, invM, sizeof c2r);
    for (int c = 0; c < 4; c++)
        c2r[12 + c] = invM[12 + c] - C[0] * invM[c] - C[1] * invM[4 + c] - C[2] * invM[8 + c];
    mat_to_col(c2r, g.clip_to_rt_col);
    // proj_rel = M * T(C): column 3 = M * (C,1)
    double prel[16];
    memcpy(prel, M, sizeof prel);
    for (int r = 0; r < 4; r++)
        prel[r * 4 + 3] = M[r * 4] * C[0] + M[r * 4 + 1] * C[1] + M[r * 4 + 2] * C[2] + M[r * 4 + 3];
    mat_to_col(prel, g.proj_rel_col);
    double invprel[16];
    if (mat_inv(prel, invprel)) mat_to_col(invprel, g.inv_proj_rel_col);
    g.cam_rel[0] = g.cam_rel[1] = g.cam_rel[2] = 0.0f;
    g.have_matrix = true;
    if (um_ok_logged++ < 2)
        RT_LOG("rt matrix ready: camera=(%.1f %.1f %.1f) flips=%d%d d1=%d\n", C[0], C[1], C[2], g.vp_flip_y, g.vp_flip_x,
               g.vp_depth_minus_one);
}

// ------------------------------------------------------------------ resources
static bool buf_new(VkDeviceSize size, VkBufferUsageFlags usage, bool host, VkBuffer *buf, VmaAllocation *alloc,
                    void **mapped) {
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo ai = {0};
    if (host) {
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    } else {
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }
    VmaAllocationInfo info;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, buf, alloc, &info) != VK_SUCCESS) return false;
    if (mapped) *mapped = info.pMappedData;
    return true;
}

static VkDeviceAddress buf_addr(VkBuffer b) {
    VkBufferDeviceAddressInfo i = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b};
    return vkGetBufferDeviceAddress(g_vk.dev, &i);
}

static bool tex_new(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                    VkImage *img, VmaAllocation *alloc, VkImageView *view, VkCommandBuffer cb) {
    if (w == 0 || h == 0) return false;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, img, alloc, NULL) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {aspect, 0, 1, 0, 1}};
    if (vkCreateImageView(g_vk.dev, &vi, NULL, view) != VK_SUCCESS) return false;
    if (cb) vk_image_init_layout(cb, *img, aspect);
    return true;
}

static void tex_free(VkImage *img, VmaAllocation *alloc, VkImageView *view) {
    if (*view) vkDestroyImageView(g_vk.dev, *view, NULL);
    if (*img) vmaDestroyImage(g_vk.vma, *img, *alloc);
    *view = VK_NULL_HANDLE, *img = VK_NULL_HANDLE, *alloc = VK_NULL_HANDLE;
}

static bool xeg_load(void) {
    if (g.xeg_loaded) return g.xeg_create && g.xeg_cmd && g.xeg_destroy;
    g.xeg_loaded = true;
    void *lib = dlopen("libxengine.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { RT_LOG("XEG dlopen failed: %s\n", dlerror()); return false; }
    g.xeg_create = (PFN_OhosXegCreateRTVisibleMask)dlsym(lib, "HMS_XEG_CreateRTVisibleMask");
    g.xeg_cmd = (PFN_OhosXegCmdRenderRTVisibleMask)dlsym(lib, "HMS_XEG_CmdRenderRTVisibleMask");
    g.xeg_destroy = (PFN_OhosXegDestroyRTVisibleMask)dlsym(lib, "HMS_XEG_DestroyRTVisibleMask");
    if (!g.xeg_create || !g.xeg_cmd || !g.xeg_destroy) {
        RT_LOG("XEG VisibleMask symbols missing (create=%p cmd=%p destroy=%p)\n", (void *)g.xeg_create,
               (void *)g.xeg_cmd, (void *)g.xeg_destroy);
        g.xeg_create = NULL, g.xeg_cmd = NULL, g.xeg_destroy = NULL;
        return false;
    }
    g.xeg_refl_create = (PFN_OhosXegCreateRTReflection)dlsym(lib, "HMS_XEG_CreateRTReflection");
    g.xeg_refl_cmd = (PFN_OhosXegCmdRenderRTReflection)dlsym(lib, "HMS_XEG_CmdRenderRTReflection");
    g.xeg_refl_destroy = (PFN_OhosXegDestroyRTReflection)dlsym(lib, "HMS_XEG_DestroyRTReflection");
    g.xeg_refl_loaded = g.xeg_refl_create && g.xeg_refl_cmd && g.xeg_refl_destroy;
    RT_LOG("XEG RTReflection symbols: create=%p cmd=%p destroy=%p (loaded=%d)\n", (void *)g.xeg_refl_create,
           (void *)g.xeg_refl_cmd, (void *)g.xeg_refl_destroy, (int)g.xeg_refl_loaded);
    if (!g.xeg_refl_loaded) g.xeg_refl_create = NULL, g.xeg_refl_cmd = NULL, g.xeg_refl_destroy = NULL;
    return true;
}

static bool rt_init(void) {
    if (g.init_attempted) return g.active;
    g.init_attempted = true;
    if (ohos_rt_mode_requested() != OHOS_RT_MODE_AO || !ohos_rt_hw_supported()) return false;
    if (!xeg_load()) {
        ohos_rt_set_effective(false, "failed: XEG VisibleMask API missing");
        return false;
    }
    g.cap_size = 64ull << 20;
    VkBufferUsageFlags cap_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                   VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    if (!buf_new(g.cap_size, cap_usage, false, &g.cap_buf, &g.cap_alloc, NULL)) {
        g.cap_size = 32ull << 20;
        if (!buf_new(g.cap_size, cap_usage, false, &g.cap_buf, &g.cap_alloc, NULL)) {
            ohos_rt_set_effective(false, "failed: capture vertex buffer allocation");
            return false;
        }
    }
    g.cap_addr = buf_addr(g.cap_buf);
    VkBufferUsageFlags ip_usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                  VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    void *ip_map = NULL;
    if (!buf_new(RT_CAP_INDEX_POOL_BYTES, ip_usage, true, &g.idx_pool, &g.idx_pool_alloc, &ip_map) || !ip_map) {
        ohos_rt_set_effective(false, "failed: index pool allocation");
        return false;
    }
    g.idx_pool_ptr = (uint8_t *)ip_map;
    g.idx_pool_addr = buf_addr(g.idx_pool);
    VkBufferUsageFlags inst_usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    void *inst_map = NULL;
    if (!buf_new((VkDeviceSize)RT_CAP_MAX_INSTANCES * sizeof(VkAccelerationStructureInstanceKHR), inst_usage, true,
                 &g.inst_buf, &g.inst_alloc, &inst_map) || !inst_map) {
        ohos_rt_set_effective(false, "failed: TLAS instance buffer allocation");
        return false;
    }
    g.inst_ptr = (uint8_t *)inst_map;
    g.inst_addr = buf_addr(g.inst_buf);

    g_meshes = (RtMesh *)calloc(RT_CAP_MAX_MESHES, sizeof(RtMesh));
    g_hash = (int32_t *)calloc(RT_CAP_HASH_SIZE, sizeof(int32_t));
    g_frame_meshes = (uint32_t *)calloc(RT_CAP_MAX_MESHES, sizeof(uint32_t));
    if (!g_meshes || !g_hash || !g_frame_meshes) {
        ohos_rt_set_effective(false, "failed: host mesh table allocation");
        return false;
    }
    g.active = true;
    snprintf(g.status, sizeof g.status, "%s", ohos_rt_shadow_strength() > 0 ? "rtao+rt-shadow active" : "rtao active");
    ohos_rt_set_effective(true, g.status);
    RT_LOG("initialized: capture=%.0f MiB (addr lo %llx), index pool=%.0f MiB, max meshes=%u\n",
           (double)g.cap_size / (1024.0 * 1024.0), (unsigned long long)(g.cap_addr & 0xffffffffull),
           (double)RT_CAP_INDEX_POOL_BYTES / (1024.0 * 1024.0), RT_CAP_MAX_MESHES);
    return true;
}

static void rt_fail(const char *what) {
    snprintf(g.status, sizeof g.status, "failed: %s", what);
    ohos_rt_set_effective(false, g.status);
    g.active = false;
    RT_LOG("%s; RT disabled for this session\n", g.status);
}

// ------------------------------------------------------------------ RT-P3 reflection pipelines (water/wet prototype)
typedef struct RtReflPush {
    float m[16];       // column-major inverse(proj_rel) for ray-gen, proj_rel for resolve
    float params[4];   // ray-gen: (in_w, in_h, water_material, wetness 0..1); resolve: (refl_w, refl_h, 0, 0)
    uint32_t mask[8];  // G-buffer material ID bitmask (IDs 0..255): water = full, rt_wet_materials = wetness scale
} RtReflPush;

static const char *const kReflGenSrc =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(binding = 0) uniform sampler2D t_depth;\n"
    "layout(binding = 1) uniform sampler2D t_normal;\n"
    "layout(binding = 2) uniform sampler2D t_mat;\n"
    "layout(binding = 3, rgba32f) uniform writeonly image2D out_origin;\n"
    "layout(binding = 4, rgba16f) uniform writeonly image2D out_dir;\n"
    "layout(push_constant) uniform P { mat4 inv_proj; vec4 params; uint mask[8]; } pc;\n"
    "void main() {\n"
    "  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);\n"
    "  ivec2 osz = imageSize(out_origin);\n"
    "  if (gid.x >= osz.x || gid.y >= osz.y) return;\n"
    "  ivec2 isz = textureSize(t_depth, 0);\n"
    "  ivec2 base = min(gid * 4 + ivec2(2), isz - 1);\n"
    "  vec4 org = vec4(0.0);\n"
    "  vec4 dir = vec4(0.0);\n"
    "  float d = texelFetch(t_depth, base, 0).r;\n"
    "  float mv = texelFetch(t_mat, base, 0).r;\n"
    "  int mat = int(floor(mv * 255.0 + 0.5));\n"
    "  uint m = uint(clamp(mat, 0, 255));\n"
    "  bool selected = ((pc.mask[m >> 5u] >> (m & 31u)) & 1u) != 0u;\n"
    "  if (d > 0.0 && d < 0.99999 && selected) {\n"
    "    float coverage = (mat == int(pc.params.z + 0.5)) ? 1.0 : clamp(pc.params.w, 0.0, 1.0);\n"
    "    vec3 n = texelFetch(t_normal, base, 0).rgb * 2.0 - 1.0;\n"
    "    if (coverage > 0.001 && length(n) > 0.001) {\n"
    "      n = normalize(n);\n"
    "      if (n.y < 0.0) n = -n;\n"
    "      vec2 uv = (vec2(base) + 0.5) / vec2(isz);\n"
    "      vec4 clip = vec4(uv * 2.0 - 1.0, d, 1.0);\n"
    "      vec4 lp = pc.inv_proj * clip;\n"
    "      if (abs(lp.w) > 1e-6) {\n"
    "        vec3 p = lp.xyz / lp.w;\n"
    "        vec3 v = normalize(p);\n"
    "        vec3 r = reflect(v, n);\n"
    "        if (r.y < 0.02) r.y = 0.02;\n"
    "        r = normalize(r);\n"
    "        org = vec4(p + n * 0.05, coverage);\n"
    "        dir = vec4(r, 0.0);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  imageStore(out_origin, gid, org);\n"
    "  imageStore(out_dir, gid, dir);\n"
    "}\n";

static const char *const kReflResolveSrc =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(binding = 0) uniform sampler2D t_scene;\n"
    "layout(binding = 1) uniform usampler2D t_hit;\n"
    "layout(binding = 2) uniform sampler2D t_origin;\n"
    "layout(binding = 3) uniform sampler2D t_dir;\n"
    "layout(binding = 4, rgba16f) uniform writeonly image2D out_color;\n"
    "layout(push_constant) uniform P { mat4 proj_rel; vec4 params; uint mask[8]; } pc;\n"
    "void main() {\n"
    "  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);\n"
    "  ivec2 osz = imageSize(out_color);\n"
    "  if (gid.x >= osz.x || gid.y >= osz.y) return;\n"
    "  vec4 org = texelFetch(t_origin, gid, 0);\n"
    "  float cov = clamp(org.a, 0.0, 1.0);\n"
    "  if (cov <= 0.0001) { imageStore(out_color, gid, vec4(0.0)); return; }\n"
    "  vec2 self_uv = (vec2(gid) + 0.5) / vec2(osz);\n"
    "  vec3 fallback = texture(t_scene, self_uv).rgb;\n"
    "  uvec4 h = texelFetch(t_hit, gid, 0);\n"
    "  uint miss = h.x & 1u;\n"
    "  float hitT = uintBitsToFloat(h.w);\n"
    "  vec3 dir = texelFetch(t_dir, gid, 0).xyz;\n"
    "  if (miss != 0u || !(hitT > 0.0) || hitT > 120.0) { imageStore(out_color, gid, vec4(fallback, cov)); return; }\n"
    "  vec3 hp = org.xyz + dir * hitT;\n"
    "  vec4 clip = pc.proj_rel * vec4(hp, 1.0);\n"
    "  if (!(clip.w > 1e-5)) { imageStore(out_color, gid, vec4(fallback, cov)); return; }\n"
    "  vec2 uv = clip.xy / clip.w * 0.5 + 0.5;\n"
    "  if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) { imageStore(out_color, gid, vec4(fallback, cov)); return; }\n"
    "  vec3 c = texture(t_scene, uv).rgb;\n"
    "  imageStore(out_color, gid, vec4(c, cov));\n"
    "}\n";

static bool mat_fmt_supported(VkFormat f) {
    return f == VK_FORMAT_R8_UNORM || f == VK_FORMAT_R8G8_UNORM || f == VK_FORMAT_R8G8B8A8_UNORM;
}

static VkDescriptorSetLayout refl_make_set_layout(int ntex, int nstorage) {
    VkDescriptorSetLayoutBinding b[8];
    int n = 0;
    for (int i = 0; i < ntex; i++)
        b[n++] = (VkDescriptorSetLayoutBinding){(uint32_t)i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                                VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    for (int i = 0; i < nstorage; i++)
        b[n++] = (VkDescriptorSetLayoutBinding){(uint32_t)(ntex + i), VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                                VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = (uint32_t)n, .pBindings = b};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &dsl) != VK_SUCCESS) return VK_NULL_HANDLE;
    return dsl;
}

static VkPipelineLayout refl_make_pipeline_layout(VkDescriptorSetLayout dsl) {
    VkPushConstantRange r = {VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof(RtReflPush)};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
    VkPipelineLayout pl = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
    return pl;
}

static VkPipeline refl_make_pipeline(const char *src, VkPipelineLayout layout, const char *name) {
    VkShaderModule mod = vk_compile_glsl(src, STAGE_COMPUTE, name);
    if (!mod) { RT_LOG("reflection compute shader %s failed to compile\n", name); return VK_NULL_HANDLE; }
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = "main"},
                                      .layout = layout};
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &p);
    vkDestroyShaderModule(g_vk.dev, mod, NULL);
    if (r != VK_SUCCESS) { RT_LOG("reflection compute pipeline %s failed: %d\n", name, (int)r); return VK_NULL_HANDLE; }
    return p;
}

static bool refl_pipelines_init(void) {
    if (g.refl_pipe_tried) return g.refl_pipe_ok;
    g.refl_pipe_tried = true;
    g.refl_gen_set_layout = refl_make_set_layout(3, 2);  // depth, normal, material -> origin, direction
    g.refl_res_set_layout = refl_make_set_layout(4, 1);  // scene, hit, origin, direction -> color
    if (!g.refl_gen_set_layout || !g.refl_res_set_layout) goto fail;
    g.refl_gen_layout = refl_make_pipeline_layout(g.refl_gen_set_layout);
    g.refl_res_layout = refl_make_pipeline_layout(g.refl_res_set_layout);
    if (!g.refl_gen_layout || !g.refl_res_layout) goto fail;
    g.refl_gen_pipe = refl_make_pipeline(kReflGenSrc, g.refl_gen_layout, "rt_reflect_gen.comp");
    g.refl_res_pipe = refl_make_pipeline(kReflResolveSrc, g.refl_res_layout, "rt_reflect_resolve.comp");
    if (!g.refl_gen_pipe || !g.refl_res_pipe) goto fail;
    g.refl_pipe_ok = true;
    RT_LOG("reflection compute pipelines ready (ray-gen + resolve)\n");
    return true;
fail:
    RT_LOG("reflection compute pipeline init failed; reflection disabled for this session\n");
    g.refl_pipe_ok = false;
    return false;
}

static bool slot_ensure_mat(RtSlot *s, uint32_t w, uint32_t h, VkFormat fmt, VkCommandBuffer cb) {
    if (s->mat_view && s->mat_fmt == fmt && s->mat_w == w && s->mat_h == h) return true;
    if (s->mat_view) { tex_free(&s->mat_copy, &s->mat_alloc, &s->mat_view); s->mat_fmt = VK_FORMAT_UNDEFINED; }
    if (!tex_new(fmt, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                 &s->mat_copy, &s->mat_alloc, &s->mat_view, cb))
        return false;
    s->mat_fmt = fmt, s->mat_w = w, s->mat_h = h;
    return true;
}

static bool slot_ensure_refl(RtSlot *s, VkCommandBuffer cb) {
    if (s->refl_ready) return true;
    if (s->xeg_refl_failed || !g.xeg_refl_create || !g.xeg_refl_cmd || !g.xeg_refl_destroy) return false;
    uint32_t ow = s->out_w ? s->out_w : 1, oh = s->out_h ? s->out_h : 1;
    VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!tex_new(VK_FORMAT_R32G32B32A32_SFLOAT, ow, oh, u, VK_IMAGE_ASPECT_COLOR_BIT,
                 &s->refl_origin_img, &s->refl_origin_alloc, &s->refl_origin_view, cb) ||
        !tex_new(VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, u, VK_IMAGE_ASPECT_COLOR_BIT,
                 &s->refl_dir_img, &s->refl_dir_alloc, &s->refl_dir_view, cb) ||
        !tex_new(VK_FORMAT_R32G32B32A32_UINT, ow, oh, u, VK_IMAGE_ASPECT_COLOR_BIT,
                 &s->refl_hit_img, &s->refl_hit_alloc, &s->refl_hit_view, cb) ||
        !tex_new(VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, u, VK_IMAGE_ASPECT_COLOR_BIT,
                 &s->refl_color_img, &s->refl_color_alloc, &s->refl_color_view, cb)) {
        RT_LOG("reflection image allocation failed (%ux%u)\n", ow, oh);
        s->xeg_refl_failed = true;
        return false;
    }
    OhosXegRTReflectionCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = 2;  // XEG_STRUCTURE_TYPE_RT_REFLECTION_CREATE_INFO
    ci.renderSize = (VkExtent2D){ow, oh};
    ci.enableFastTrace = true;
    VkResult r = g.xeg_refl_create(g_vk.dev, &ci, &s->xeg_refl);
    if (r != VK_SUCCESS || !s->xeg_refl) {
        RT_LOG("HMS_XEG_CreateRTReflection(%ux%u) failed: %d\n", ow, oh, (int)r);
        s->xeg_refl = NULL;
        s->xeg_refl_failed = true;
        tex_free(&s->refl_origin_img, &s->refl_origin_alloc, &s->refl_origin_view);
        tex_free(&s->refl_dir_img, &s->refl_dir_alloc, &s->refl_dir_view);
        tex_free(&s->refl_hit_img, &s->refl_hit_alloc, &s->refl_hit_view);
        tex_free(&s->refl_color_img, &s->refl_color_alloc, &s->refl_color_view);
        return false;
    }
    s->refl_w = ow, s->refl_h = oh;
    s->refl_ready = true;
    RT_LOG("XEG RTReflection slot ready: %ux%u (origin RGBA32F, dir RGBA16F, hit RGBA32UI, color RGBA16F, fastTrace=1)\n", ow, oh);
    return true;
}

// ------------------------------------------------------------------ mesh / BLAS
static uint32_t hash_key(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ull;
    k ^= k >> 33;
    return (uint32_t)k;
}

static int32_t mesh_lookup(uint64_t key) {
    uint32_t h = hash_key(key) & (RT_CAP_HASH_SIZE - 1);
    for (uint32_t i = 0; i < RT_CAP_HASH_SIZE; i++) {
        int32_t v = g_hash[(h + i) & (RT_CAP_HASH_SIZE - 1)];
        if (!v) return -1;
        if (g_meshes[v - 1].key == key) return v - 1;
    }
    return -1;
}
static void mesh_hash_insert(uint32_t idx) {
    uint32_t h = hash_key(g_meshes[idx].key) & (RT_CAP_HASH_SIZE - 1);
    while (g_hash[h]) h = (h + 1) & (RT_CAP_HASH_SIZE - 1);
    g_hash[h] = (int32_t)idx + 1;
}

// Allocate persistent BLAS + scratch for a mesh (first sighting).  Actual build recording is batched in
// ohos_rt_render_ao_mask_prepare so hundreds of meshes are submitted in one vkCmdBuildAccelerationStructuresKHR call.
static bool mesh_create_blas(RtMesh *m) {
    VkAccelerationStructureGeometryKHR geom = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                                               .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR};
    geom.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    geom.geometry.triangles.vertexData.deviceAddress = m->v_addr;
    geom.geometry.triangles.vertexStride = 16;
    geom.geometry.triangles.maxVertex = m->ivcount - 1;
    if (m->indexed) {
        geom.geometry.triangles.indexType = m->itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        geom.geometry.triangles.indexData.deviceAddress = m->ib_addr;
    } else {
        geom.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
        geom.geometry.triangles.indexData.deviceAddress = 0;
    }
    geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    VkAccelerationStructureBuildGeometryInfoKHR bgi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
                 VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1,
        .pGeometries = &geom};
    uint32_t prim = m->indexed ? m->icount / 3 : m->ivcount / 3;
    if (prim == 0) return false;
    VkAccelerationStructureBuildSizesInfoKHR sz = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(g_vk.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, &prim, &sz);
    if (!sz.accelerationStructureSize || !sz.buildScratchSize) return false;
    VkBufferUsageFlags as_usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (!buf_new(sz.accelerationStructureSize, as_usage, false, &m->blas_buf, &m->blas_alloc, NULL)) return false;
    VkAccelerationStructureCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
                                               .buffer = m->blas_buf, .size = sz.accelerationStructureSize,
                                               .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR};
    if (vkCreateAccelerationStructureKHR(g_vk.dev, &ci, NULL, &m->blas) != VK_SUCCESS) return false;
    VkAccelerationStructureDeviceAddressInfoKHR ai = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, .accelerationStructure = m->blas};
    m->blas_addr = vkGetAccelerationStructureDeviceAddressKHR(g_vk.dev, &ai);
    if (!buf_new(sz.buildScratchSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false,
                 &m->scratch_buf, &m->scratch_alloc, NULL))
        return false;
    g.stats_bytes_as += sz.accelerationStructureSize + sz.buildScratchSize + (uint64_t)sizeof(RtMesh);
    m->bytes = sz.accelerationStructureSize + sz.buildScratchSize;
    return true;
}

static bool mesh_fill_build(RtMesh *m, VkAccelerationStructureGeometryKHR *geom,
                            VkAccelerationStructureBuildGeometryInfoKHR *bgi,
                            VkAccelerationStructureBuildRangeInfoKHR *range) {
    uint32_t prim = m->indexed ? m->icount / 3 : m->ivcount / 3;
    if (prim == 0) return false;
    *geom = (VkAccelerationStructureGeometryKHR){.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                                                 .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR};
    geom->geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    geom->geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    geom->geometry.triangles.vertexData.deviceAddress = m->v_addr;
    geom->geometry.triangles.vertexStride = 16;
    geom->geometry.triangles.maxVertex = m->ivcount - 1;
    if (m->indexed) {
        geom->geometry.triangles.indexType = m->itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        geom->geometry.triangles.indexData.deviceAddress = m->ib_addr;
    } else {
        geom->geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
        geom->geometry.triangles.indexData.deviceAddress = 0;
    }
    geom->flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    VkBufferDeviceAddressInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = m->scratch_buf};
    bool upd = m->built;
    *bgi = (VkAccelerationStructureBuildGeometryInfoKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
                 VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
        .mode = upd ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1,
        .pGeometries = geom,
        .dstAccelerationStructure = m->blas,
        .srcAccelerationStructure = upd ? m->blas : VK_NULL_HANDLE,
        .scratchData.deviceAddress = vkGetBufferDeviceAddress(g_vk.dev, &bi)};
    *range = (VkAccelerationStructureBuildRangeInfoKHR){.primitiveCount = prim};
    return true;
}

static void blas_batch_flush(VkCommandBuffer cb, uint32_t *n, VkAccelerationStructureBuildGeometryInfoKHR *bgis,
                             const VkAccelerationStructureBuildRangeInfoKHR **pranges) {
    if (!*n) return;
    vkCmdBuildAccelerationStructuresKHR(cb, *n, bgis, pranges);
    *n = 0;
}

// ------------------------------------------------------------------ public: scene lifecycle
static void reset_pass(void) {
    g.in_scene = true;
    g.pass_id++;
    g_draw_active = false;
    update_matrices();
    uint64_t fid = renderer_present_count();
    if (!g_frame_started || fid != g_frame_id) {
        if (g_frame_started && g_passes_logged < 6) {
            RT_LOG("frame %llu: %u main G-buffer passes (%u meshes accumulated), will run RT once at composite\n",
                   (unsigned long long)g_frame_id, g_passes_this_frame, g_nframe);
            g_passes_logged++;
        }
        g_frame_started = true;
        g_frame_id = fid;
        g_frame_pending = false;
        g_mask_prepared = false;
        g_passes_this_frame = 0;
        g_nframe = 0;
        g.stats_frame_verts = 0;
        g.skipped_draws = 0;
        g.capped_draws = 0;
        ohos_rt_set_mask_ready(false);
    }
    g_passes_this_frame++;
}

bool ohos_rt_render_scene_begin(void) {
    if (!ohos_rt_requested()) return false;
    if (ohos_rt_mode_requested() != OHOS_RT_MODE_AO) return false;
    if (!g.active) {
        if (!g.init_attempted) {
            if (!ohos_rt_hw_supported()) return false;
            if (!rt_init()) return false;
            g.have_matrix = false;
        } else {
            return false;
        }
    }
    reset_pass();
    return g.active;
}

bool ohos_rt_render_capture_active(void) { return g.active && g.in_scene; }
bool ohos_rt_render_capture_wanted(void) { return g.active && g.in_scene && g.vp_valid && g.have_matrix; }

void ohos_rt_render_capture_vp(const float *u, uint32_t size, int flip_y, int flip_x, int depth_minus_one) {
    if (!ohos_rt_requested()) return;
    static int vp_rej_logged;
    static int vp_ok_dbg;
    if (!u || size != 320) {
        static int vp64_logged;
        if (u && size == 64 && vp64_logged++ < 2)
            RT_LOG("vp64: [%.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g] flips=%d%d d1=%d\n",
                   u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15],
                   flip_y, flip_x, depth_minus_one);
        else if (u && vp_rej_logged++ < 3) RT_LOG("vp rejected: size=%u (want 320)\n", size);
        return;
    }
    if (vp_ok_dbg++ < 1)
        RT_LOG("vp320 hdr: [%.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g] [%.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g]\n",
               u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15],
               u[16], u[17], u[18], u[19], u[20], u[21], u[22], u[23], u[24], u[25], u[26], u[27], u[28], u[29], u[30], u[31]);
    // same scene UBO check as ohos_fg_capture_vp (u[12..15] = 0,0,0,1, u[30] = -1, u[31] = 0)
    if (u[12] != 0 || u[13] != 0 || u[14] != 0 || u[15] != 1 || u[30] != -1 || u[31] != 0) {
        if (vp_rej_logged++ < 3) RT_LOG("vp rejected: u[12..15]=%.1f,%.1f,%.1f,%.1f u[30..31]=%.2f,%.2f\n",
                                       u[12], u[13], u[14], u[15], u[30], u[31]);
        return;
    }
    memcpy(g.vp_rows, u + 32, sizeof g.vp_rows);
    g.vp_flip_y = flip_y;
    g.vp_flip_x = flip_x;
    g.vp_depth_minus_one = depth_minus_one;
    g.vp_valid = true;
    update_matrices();
}

// The game renders the sun shadow cascades into a depth-only RS_SHADOW target with the light camera's VP in the same
// scene UBO (u+32..47, row-major rows).  For an orthographic light camera, row 2's linear part is the world -> view z
// axis (the light camera's backward direction), so the light travel direction is minus that row.  We only need the
// direction: it is translation invariant, so it stays valid for the camera-relative geometry captured for RT.
void ohos_rt_render_capture_shadow_vp(const float *u, uint32_t size, int width, int height) {
    if (!ohos_rt_requested()) return;
    static int bad_logged;
    static int src_logged;
    // The sun cascades are square depth targets (BOTW 1.9.0: 896x896, 3 layers). Other depth-only passes (screen
    // depth copies, character prepasses) are not the sun's light camera and would corrupt the direction if captured.
    if (width < 512 || height < 512 || width != height) {
        if (src_logged++ < 4) RT_LOG("shadow vp skipped: target %dx%d (not a square shadow cascade)\n", width, height);
        return;
    }
    if (!u || size < 48 * 4) {
        if (bad_logged++ < 3) RT_LOG("shadow vp rejected: u=%p size=%u target=%dx%d\n", (const void *)u, size, width, height);
        return;
    }
    const float *vp = u + 32;
    float x = vp[8], y = vp[9], z = vp[10];
    float len = sqrtf(x * x + y * y + z * z);
    if (!(len > 0.2f && len < 2.0f) || !isfinite(len)) {
        if (bad_logged++ < 3)
            RT_LOG("shadow vp rejected: row2=(%.3g %.3g %.3g) len=%.3g (u0..3 %.3g %.3g %.3g %.3g)\n", x, y, z, len,
                   u[0], u[1], u[2], u[3]);
        return;
    }
    float d[3] = {-x / len, -y / len, -z / len};
    if (d[1] > 0.0f) d[0] = -d[0], d[1] = -d[1], d[2] = -d[2];  // sun rays travel downwards in the game's y-up world
    bool changed = fabsf(d[0] - g_sun_dir[0]) + fabsf(d[1] - g_sun_dir[1]) + fabsf(d[2] - g_sun_dir[2]) > 0.02f;
    memcpy(g_sun_dir, d, sizeof g_sun_dir);
    g_sun_valid = true;
    if (g_sun_logged++ < 2 || (changed && g_sun_logged % 600 == 0))
        RT_LOG("sun direction from shadow VP: (%.3f %.3f %.3f) row2=(%.3f %.3f %.3f) target=%dx%d size=%u\n", d[0],
               d[1], d[2], x, y, z, width, height, size);
}

// Allocate/reuse a mesh.  Returns mesh index or -1 (skipped: budget / bad geometry).
static int32_t mesh_get_or_create(uint64_t key, bool indexed, int itype, const void *indices, uint32_t icount,
                                  uint32_t vbase, uint32_t vcount_hint, uint32_t *out_slots) {
    (void)vbase;
    int32_t idx = mesh_lookup(key);
    if (idx >= 0 && g_meshes[idx].used) {
        RtMesh *m = &g_meshes[idx];
        if (m->indexed == indexed && (!indexed || m->itype == (uint32_t)itype)) {
            *out_slots = m->ivcount;
            return idx;
        }
    }
    if (g_nmesh >= RT_CAP_MAX_MESHES) return -1;
    uint32_t ivcount = vcount_hint, icount_stored = 0, itype_stored = 0;
    uint64_t ib_off = 0;
    if (indexed) {
        if (itype != 1 && itype != 2) return -1;
        size_t isz = itype == 1 ? 2 : 4;
        if (!indices || icount < 3) return -1;
        uint32_t maxi = 0;
        if (itype == 1) {
            const uint16_t *s = (const uint16_t *)indices;
            for (uint32_t i = 0; i < icount; i++) if (s[i] > maxi) maxi = s[i];
        } else {
            const uint32_t *s = (const uint32_t *)indices;
            for (uint32_t i = 0; i < icount; i++) if (s[i] > maxi) maxi = s[i];
        }
        if (maxi == 0xFFFFu && itype == 1) return -1;  // primitive restart index unsupported in capture
        ivcount = maxi + 1;
        if (ivcount == 0 || ivcount > RT_CAP_MAX_VERTS_PER_MESH) return -1;
        uint64_t bytes = (uint64_t)icount * isz;
        uint64_t off = (g.idx_pool_used + 3) & ~3ull;
        if (off + bytes > RT_CAP_INDEX_POOL_BYTES) return -1;
        memcpy(g.idx_pool_ptr + off, indices, (size_t)bytes);
        vmaFlushAllocation(g_vk.vma, g.idx_pool_alloc, off, bytes);
        ib_off = off;
        g.idx_pool_used = off + bytes;
        icount_stored = icount;
        itype_stored = (uint32_t)itype;
    } else {
        if (ivcount < 3) return -1;
        if (ivcount > RT_CAP_MAX_VERTS_PER_MESH) return -1;
    }
    if (g.cap_used_slots + ivcount > g.cap_size / 16) return -1;  // capture buffer full: refuse new meshes
    RtMesh *m = &g_meshes[g_nmesh];
    memset(m, 0, sizeof *m);
    m->key = key;
    m->used = true;
    m->indexed = indexed;
    m->ivcount = ivcount;
    m->icount = icount_stored;
    m->itype = itype_stored;
    m->v_addr = g.cap_addr + g.cap_used_slots * 16;
    m->ib_addr = indexed ? g.idx_pool_addr + ib_off : 0;
    *out_slots = ivcount;
    g.cap_used_slots += ivcount;
    idx = (int32_t)g_nmesh++;
    mesh_hash_insert((uint32_t)idx);
    return idx;
}

// Create the BLAS lazily at scene end (needs a command buffer).  Record the mesh index now.
bool ohos_rt_render_draw_begin(uint64_t mesh_key, bool indexed, int index_type, const void *indices, uint32_t index_count,
                               uint32_t vertex_base, uint32_t vertex_count_or_zero, OhosRtCapParam *param) {
    g_draw_active = false;
    if (!g.active || !ohos_rt_requested() || !g.in_scene || !g.have_matrix || !param) return false;
    if (index_count < 3) return false;
    uint32_t slots = 0;
    int32_t mi = mesh_get_or_create(mesh_key, indexed, index_type, indices, index_count, vertex_base,
                                    vertex_count_or_zero, &slots);
    if (mi < 0) { g.skipped_draws++; return false; }
    RtMesh *m = &g_meshes[mi];
    if (m->last_frame != (uint32_t)g_frame_id) {
        m->last_frame = (uint32_t)g_frame_id;
        if (g_nframe < RT_CAP_MAX_MESHES) g_frame_meshes[g_nframe++] = (uint32_t)mi;
    }
    memcpy(param->clip_to_rt, g.clip_to_rt_col, sizeof param->clip_to_rt);
    param->meta[0] = (uint32_t)((m->v_addr - g.cap_addr) / 16);
    param->meta[1] = vertex_base;  // gl_VertexIndex - vertex_base = dense slot inside this mesh
    param->meta[2] = m->ivcount;
    param->meta[3] = 1;
    g_draw_active = true;
    g_draw_mesh = (uint32_t)mi;
    return true;
}
void ohos_rt_render_draw_abort(void) { g_draw_active = false; }

bool ohos_rt_render_cap_buffer_info(void *outBuf, uint64_t *outOff, uint64_t *outRange) {
    if (!g.active || !g.cap_buf) return false;
    if (outBuf) *(VkBuffer *)outBuf = g.cap_buf;
    if (outOff) *outOff = 0;
    if (outRange) *outRange = g.cap_size;
    return true;
}

// ------------------------------------------------------------------ end of G-buffer pass: copy G-buffer, build AS, run XEG
static void slot_free(RtSlot *s) {
    if (!s->used) return;
    if (s->xeg_refl && g.xeg_refl_destroy) g.xeg_refl_destroy(s->xeg_refl);
    tex_free(&s->refl_origin_img, &s->refl_origin_alloc, &s->refl_origin_view);
    tex_free(&s->refl_dir_img, &s->refl_dir_alloc, &s->refl_dir_view);
    tex_free(&s->refl_hit_img, &s->refl_hit_alloc, &s->refl_hit_view);
    tex_free(&s->refl_color_img, &s->refl_color_alloc, &s->refl_color_view);
    tex_free(&s->mat_copy, &s->mat_alloc, &s->mat_view);
    if (g_refl_slot == s) g_refl_slot = NULL;
    if (s->xeg && g.xeg_destroy) g.xeg_destroy(s->xeg);
    tex_free(&s->ao_img, &s->ao_alloc, &s->ao_view);
    tex_free(&s->depth_copy, &s->depth_alloc, &s->depth_view);
    tex_free(&s->normal_copy, &s->normal_alloc, &s->normal_view);
    memset(s, 0, sizeof *s);
}

// Returns the persistent XEG VisibleMask slot for this G-buffer resolution/formats, creating it once.
static RtSlot *slot_get(uint32_t w, uint32_t h, VkFormat df, VkFormat nf, VkCommandBuffer cb) {
    uint32_t ow = w / 4 ? w / 4 : 1, oh = h / 4 ? h / 4 : 1;
    for (int i = 0; i < RT_SLOTS; i++) {
        RtSlot *s = &g_slots[i];
        if (s->used && s->in_w == w && s->in_h == h && s->depth_fmt == df && s->normal_fmt == nf) {
            s->last_use = ++g_slot_seq;
            return s;
        }
    }
    RtSlot *s = NULL;
    for (int i = 0; i < RT_SLOTS; i++) if (!g_slots[i].used) { s = &g_slots[i]; break; }
    if (!s) {
        s = &g_slots[0];
        for (int i = 1; i < RT_SLOTS; i++) if (g_slots[i].last_use < s->last_use) s = &g_slots[i];
        if (g_slot == s) g_slot = NULL;
        slot_free(s);
    }
    memset(s, 0, sizeof *s);
    if (!tex_new(df, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_DEPTH_BIT,
                 &s->depth_copy, &s->depth_alloc, &s->depth_view, cb)) {
        RT_LOG("RTAO depth copy allocation failed (%ux%u fmt=%d)\n", w, h, (int)df);
        return NULL;
    }
    if (!tex_new(nf, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                 &s->normal_copy, &s->normal_alloc, &s->normal_view, cb)) {
        RT_LOG("RTAO normal copy allocation failed (%ux%u fmt=%d)\n", w, h, (int)nf);
        tex_free(&s->depth_copy, &s->depth_alloc, &s->depth_view);
        return NULL;
    }
    if (!tex_new(VK_FORMAT_R8G8_UNORM, ow, oh,
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                 VK_IMAGE_ASPECT_COLOR_BIT, &s->ao_img, &s->ao_alloc, &s->ao_view, cb)) {
        RT_LOG("RTAO output image allocation failed (%ux%u R8G8_UNORM)\n", ow, oh);
        tex_free(&s->normal_copy, &s->normal_alloc, &s->normal_view);
        tex_free(&s->depth_copy, &s->depth_alloc, &s->depth_view);
        return NULL;
    }
    OhosXegRTShadowAOCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = 0;  // XEG_STRUCTURE_TYPE_RT_SHADOWAO_CREATE_INFO
    ci.rtInputGbufferSize = (VkExtent2D){w, h};
    ci.rtShadowAOSize = (VkExtent2D){ow, oh};
    ci.enableRTShadow = ohos_rt_shadow_strength() > 0;
    ci.enableRTAO = true;
    ci.traversalMode = 1;  // performances
    ci.denoiseMode = 3;    // performances (was balanced; 1/4-res + PERFORMANCES for mobile frame budget)
    ci.aoOnlyInShadow = false;
    ci.reverseZ = false;
    VkResult r = g.xeg_create(g_vk.dev, &ci, &s->xeg);
    if (r != VK_SUCCESS || !s->xeg) {
        RT_LOG("HMS_XEG_CreateRTVisibleMask(%ux%u -> %ux%u) failed: %d\n", w, h, ow, oh, (int)r);
        s->xeg = NULL;
        tex_free(&s->ao_img, &s->ao_alloc, &s->ao_view);
        tex_free(&s->normal_copy, &s->normal_alloc, &s->normal_view);
        tex_free(&s->depth_copy, &s->depth_alloc, &s->depth_view);
        return NULL;
    }
    s->used = true;
    s->in_w = w, s->in_h = h, s->out_w = ow, s->out_h = oh;
    s->depth_fmt = df, s->normal_fmt = nf;
    s->mask_frame = 0;
    s->last_use = ++g_slot_seq;
    RT_LOG("XEG VisibleMask slot ready: %ux%u gbuffer (dfmt=%d nfmt=%d) -> %ux%u R8G8 shadow+AO mask (shadow=%d ao=1, denoise=performances, traversal=performances)\n",
           w, h, (int)df, (int)nf, ow, oh, (int)ci.enableRTShadow);
    return s;
}

static void barrier_as_read(VkCommandBuffer cb) {
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                          .srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                          .dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         1, &mb, 0, NULL, 0, NULL);
}

void ohos_rt_render_scene_end(void *cb_arg, void *depthImage, int depthFmt, uint32_t dw, uint32_t dh, uint32_t dsamples,
                              void *normalImage, int normalFmt, uint32_t nw, uint32_t nh,
                              void *materialImage, int materialFmt, uint32_t mw, uint32_t mh) {
    (void)cb_arg;
    bool was = g.in_scene;
    g.in_scene = false;
    static uint32_t end_calls;
    uint32_t end_no = ++end_calls;
    bool dbg = end_no <= 4 || (end_no % 300) == 0;
    if (dbg)
        RT_LOG("scene_end #%u: active=%d was=%d d=%p n=%p mat=%p ds=%u dw=%ux%u nw=%ux%u mw=%ux%u dfmt=%d nfmt=%d mfmt=%d nframe=%u vp=%d mat=%d\n",
               end_no, (int)g.active, (int)was, depthImage, normalImage, materialImage, dsamples, dw, dh, nw, nh, mw, mh,
               depthFmt, normalFmt, materialFmt, g_nframe, (int)g.vp_valid, (int)g.have_matrix);
    if (!g.active || !ohos_rt_requested() || !was) { g_draw_active = false; return; }
    if (!depthImage || !normalImage || dsamples != 1 || dw == 0 || dh == 0) {
        if (dbg) RT_LOG("scene_end skipped: bad args\n");
        return;
    }
    if (nw != dw || nh != dh) { g.capped_draws++; g.skipped_draws++; if (dbg) RT_LOG("scene_end skipped: size mismatch\n"); return; }
    if (g_nframe == 0) { if (dbg) RT_LOG("scene_end skipped: no capture draws\n"); return; }
    // Defer all GPU work (depth/normal copy, BLAS/TLAS build, XEG VisibleMask) until the scene composite draw;
    // BOTW issues many main G-buffer passes per frame, each with a subset of geometry.
    g_frame_pending = true;
    g_pend_depth = depthImage;
    g_pend_normal = normalImage;
    g_pend_mat = materialImage;
    g_pend_df = depthFmt;
    g_pend_nf = normalFmt;
    g_pend_mf = materialFmt;
    g_pend_dw = dw, g_pend_dh = dh, g_pend_nw = nw, g_pend_nh = nh, g_pend_mw = mw, g_pend_mh = mh;
}

void *ohos_rt_render_ao_mask_prepare(void *cb_arg) {
    VkCommandBuffer cb = (VkCommandBuffer)cb_arg;
    if (!g.active || !ohos_rt_requested() || !cb) return NULL;
    if (!g_frame_started || renderer_present_count() != g_frame_id) return NULL;
    RtSlot *ready = g_slot;
    if (g_mask_prepared)
        return (ready && ready->used && ready->xeg && ready->ao_view && ohos_rt_mask_ready()) ? (void *)ready->ao_view : NULL;
    if (!g_frame_pending || !g_pend_depth || !g_pend_normal || g_nframe == 0) return NULL;
    void *depthImage = g_pend_depth, *normalImage = g_pend_normal;
    int depthFmt = g_pend_df, normalFmt = g_pend_nf;
    uint32_t dw = g_pend_dw, dh = g_pend_dh, nw = g_pend_nw, nh = g_pend_nh;
    VkFormat df = (VkFormat)depthFmt, nf = (VkFormat)normalFmt;
    g_frame_pending = false;
    g_refl_slot = NULL;
    g_refl_prepared_frame = 0;
    g_refl_resolved_frame = 0;

    static int mat_logged;
    if (!mat_logged && g_pend_mat) {
        RT_LOG("G-buffer material target: %p fmt=%d %ux%u supported=%d (water_mat=%d)\n", g_pend_mat, g_pend_mf,
               g_pend_mw, g_pend_mh, (int)mat_fmt_supported((VkFormat)g_pend_mf), ohos_rt_water_material());
        mat_logged = 1;
    }
    bool refl_on = ohos_rt_reflection_strength() > 0 && ohos_rt_xeg_reflection() && g.xeg_refl_loaded && !g.xeg_refl_failed;
    if (refl_on) {
        if (!g_pend_mat || !mat_fmt_supported((VkFormat)g_pend_mf) || g_pend_mw != dw || g_pend_mh != dh) {
            if (g.refl_failed_logged++ < 2)
                RT_LOG("reflection skipped: material target missing/unsupported (mat=%p fmt=%d %ux%u, depth %ux%u)\n",
                       g_pend_mat, g_pend_mf, g_pend_mw, g_pend_mh, dw, dh);
            refl_on = false;
        } else if (!refl_pipelines_init()) {
            refl_on = false;
        }
    }

    // 1) copy depth + normal (+ material when reflection is enabled) into this resolution's persistent sampled images
    RtSlot *sl = slot_get(dw, dh, df, nf, cb);
    if (!sl) { g.skipped_draws++; return NULL; }
    if (refl_on && !slot_ensure_mat(sl, dw, dh, (VkFormat)g_pend_mf, cb)) {
        RT_LOG("reflection skipped: material copy allocation failed\n");
        refl_on = false;
    }
    vk_full_barrier(cb);
    VkImageCopy dc = {.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                      .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .extent = {dw, dh, 1}};
    vkCmdCopyImage(cb, (VkImage)depthImage, VK_IMAGE_LAYOUT_GENERAL, sl->depth_copy, VK_IMAGE_LAYOUT_GENERAL, 1, &dc);
    VkImageCopy nc = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {dw, dh, 1}};
    vkCmdCopyImage(cb, (VkImage)normalImage, VK_IMAGE_LAYOUT_GENERAL, sl->normal_copy, VK_IMAGE_LAYOUT_GENERAL, 1, &nc);
    if (refl_on) {
        VkImageCopy mc = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {dw, dh, 1}};
        vkCmdCopyImage(cb, (VkImage)g_pend_mat, VK_IMAGE_LAYOUT_GENERAL, sl->mat_copy, VK_IMAGE_LAYOUT_GENERAL, 1, &mc);
    }

    // 2) build/refit BLASes for every mesh captured across this frame's main G-buffer passes.
    // Batched in chunks so ~800 meshes cost a handful of vkCmdBuildAccelerationStructuresKHR calls per frame.
    vk_full_barrier(cb);  // capture SSBO writes from scene draws -> AS build reads
    enum { RT_BLAS_BATCH = 128 };
    VkAccelerationStructureGeometryKHR geoms[RT_BLAS_BATCH];
    VkAccelerationStructureBuildGeometryInfoKHR bgis[RT_BLAS_BATCH];
    VkAccelerationStructureBuildRangeInfoKHR ranges[RT_BLAS_BATCH];
    const VkAccelerationStructureBuildRangeInfoKHR *pranges[RT_BLAS_BATCH];
    uint32_t batch = 0, built = 0, updated = 0;
    for (uint32_t i = 0; i < g_nframe; i++) {
        RtMesh *m = &g_meshes[g_frame_meshes[i]];
        bool upd = m->built;
        if (!upd) {
            if (!mesh_create_blas(m)) { g.skipped_draws++; continue; }
        } else if (!m->scratch_buf || !m->blas) {
            g.skipped_draws++;
            continue;
        }
        if (!mesh_fill_build(m, &geoms[batch], &bgis[batch], &ranges[batch])) { g.skipped_draws++; continue; }
        pranges[batch] = &ranges[batch];
        batch++;
        if (upd) updated++; else { built++; m->built = true; }
        if (batch == RT_BLAS_BATCH) blas_batch_flush(cb, &batch, bgis, pranges);
    }
    blas_batch_flush(cb, &batch, bgis, pranges);
    if (!built && !updated) return NULL;
    barrier_as_read(cb);

    // 3) TLAS: one instance per unique mesh captured this frame, identity transform (vertices already translated space)
    VkAccelerationStructureInstanceKHR *inst = (VkAccelerationStructureInstanceKHR *)g.inst_ptr;
    uint32_t ninst = 0;
    for (uint32_t i = 0; i < g_nframe && ninst < RT_CAP_MAX_INSTANCES; i++) {
        RtMesh *m = &g_meshes[g_frame_meshes[i]];
        if (!m->built || !m->blas_addr) continue;
        VkAccelerationStructureInstanceKHR in;
        memset(&in, 0, sizeof in);
        in.transform.matrix[0][0] = 1.0f, in.transform.matrix[1][1] = 1.0f, in.transform.matrix[2][2] = 1.0f;
        in.instanceCustomIndex = ninst & 0xFFFFFFu;
        in.mask = 0xFF;
        in.instanceShaderBindingTableRecordOffset = 0;
        in.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        in.accelerationStructureReference = m->blas_addr;
        inst[ninst++] = in;
    }
    if (!ninst) return NULL;
    vmaFlushAllocation(g_vk.vma, g.inst_alloc, 0, (VkDeviceSize)ninst * sizeof(VkAccelerationStructureInstanceKHR));
    if (!g.tlas) {
        VkAccelerationStructureGeometryKHR tgeom = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                                                    .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR};
        tgeom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        tgeom.geometry.instances.arrayOfPointers = VK_FALSE;
        tgeom.geometry.instances.data.deviceAddress = g.inst_addr;
        VkAccelerationStructureBuildGeometryInfoKHR bgi = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
            .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
            .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .geometryCount = 1, .pGeometries = &tgeom};
        uint32_t maxn = RT_CAP_MAX_INSTANCES;
        VkAccelerationStructureBuildSizesInfoKHR sz = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vkGetAccelerationStructureBuildSizesKHR(g_vk.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, &maxn, &sz);
        if (!sz.accelerationStructureSize) { rt_fail("TLAS build size"); return NULL; }
        VkBufferUsageFlags as_usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        if (!buf_new(sz.accelerationStructureSize, as_usage, false, &g.tlas_buf, &g.tlas_alloc, NULL) ||
            !buf_new(sz.buildScratchSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false,
                     &g.tlas_scratch_buf, &g.tlas_scratch_alloc, NULL)) {
            rt_fail("TLAS allocation");
            return NULL;
        }
        VkAccelerationStructureCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
                                                   .buffer = g.tlas_buf, .size = sz.accelerationStructureSize,
                                                   .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR};
        if (vkCreateAccelerationStructureKHR(g_vk.dev, &ci, NULL, &g.tlas) != VK_SUCCESS) { rt_fail("TLAS create"); return NULL; }
        VkAccelerationStructureDeviceAddressInfoKHR ai = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, .accelerationStructure = g.tlas};
        g.tlas_addr = vkGetAccelerationStructureDeviceAddressKHR(g_vk.dev, &ai);
        g.tlas_scratch_addr = buf_addr(g.tlas_scratch_buf);
        g.stats_bytes_as += sz.accelerationStructureSize + sz.buildScratchSize;
        RT_LOG("TLAS created: %u instances capacity, %.2f MiB\n", RT_CAP_MAX_INSTANCES,
               (double)sz.accelerationStructureSize / (1024.0 * 1024.0));
    }
    {
        VkAccelerationStructureGeometryKHR tgeom = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
                                                    .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR};
        tgeom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        tgeom.geometry.instances.arrayOfPointers = VK_FALSE;
        tgeom.geometry.instances.data.deviceAddress = g.inst_addr;
        VkAccelerationStructureBuildGeometryInfoKHR bgi = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
            .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
            .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .geometryCount = 1, .pGeometries = &tgeom,
            .dstAccelerationStructure = g.tlas,
            .scratchData.deviceAddress = g.tlas_scratch_addr};
        VkAccelerationStructureBuildRangeInfoKHR range = {.primitiveCount = ninst};
        const VkAccelerationStructureBuildRangeInfoKHR *pr = &range;
        if (g.frame_count == 0) RT_LOG("TLAS build begin: ninst=%u tlas=%p scratch=0x%llx inst=0x%llx first_blas=0x%llx\n",
                                       ninst, (void *)g.tlas, (unsigned long long)g.tlas_scratch_addr,
                                       (unsigned long long)g.inst_addr, (unsigned long long)inst[0].accelerationStructureReference);
        vkCmdBuildAccelerationStructuresKHR(cb, 1, &bgi, &pr);
        if (g.frame_count == 0) RT_LOG("TLAS build recorded\n");
    }
    barrier_as_read(cb);

    // 4) XEG VisibleMask RT Shadow + RTAO (output R8G8: R = shadow visibility, G = AO visibility)
    OhosXegRTAOParameters ao;
    memset(&ao, 0, sizeof ao);
    ao.rayTMax = 2.0f, ao.rayTMin = 0.05f;
    ao.aoIntensity = 1.0f;
    ao.aoNormalBias = 1.0f;
    ao.aoCullMask = 0x5FF;
    ao.aoCullDistance = 120.0f;
    ao.rayPerPixel = 1;
    OhosXegRTShadowAODenoiserParameters dn;
    memset(&dn, 0, sizeof dn);
    dn.temporalBlendFactor = ohos_rt_temporal_blend();
    dn.positionConstantDistance = 1.0f;
    dn.spatialDenoiseTimes = 1;
    dn.ghostingAlpha = 0.0f;
    dn.spatialNormalWeight = 1.0f;
    dn.spatialMaxKernelStep = 0;
    OhosXegRTShadowParameters sh;
    memset(&sh, 0, sizeof sh);
    sh.rayTMax = ohos_rt_shadow_tmax(), sh.rayTMin = 0.1f;
    if (g_sun_valid) {
        sh.sunDirection[0] = g_sun_dir[0], sh.sunDirection[1] = g_sun_dir[1], sh.sunDirection[2] = g_sun_dir[2];
    } else {
        sh.sunDirection[0] = 0.3f / 1.063f, sh.sunDirection[1] = -1.0f / 1.063f, sh.sunDirection[2] = 0.2f / 1.063f;
    }
    sh.raySourceAngleInDegree = 0.53f;
    sh.shadowCullMask = 0x5FF;
    sh.shadowCullDistance = ohos_rt_shadow_cull();
    sh.rayPerPixel = 1;
    if (g.frame_count == 0)
        RT_LOG("RT Shadow params: enabled=%d sunDir=(%.3f %.3f %.3f) source=%s TMax=%.0f cull=%.0f angle=%.2fdeg temporal=%.2f\n",
               (int)(ohos_rt_shadow_strength() > 0), sh.sunDirection[0], sh.sunDirection[1], sh.sunDirection[2],
               g_sun_valid ? "shadow-pass-VP" : "fallback", (double)sh.rayTMax, (double)sh.shadowCullDistance,
               (double)sh.raySourceAngleInDegree, (double)dn.temporalBlendFactor);
    OhosXegRTShadowAODescription desc;
    memset(&desc, 0, sizeof desc);
    desc.sType = 1;  // XEG_STRUCTURE_TYPE_RT_SHADOWAO_DESCRIPTION
    desc.inputDepthImage = sl->depth_view;
    desc.inputNormalImage = sl->normal_view;
    desc.inputMotionVectorImage = VK_NULL_HANDLE;
    desc.outputShadowAOImage = sl->ao_view;
    desc.accelerationStructure = g.tlas;
    desc.isAsInTranslatedSpace = false;
    for (int i = 0; i < 4; i++) desc.viewMatrix[i * 4 + i] = 1.0f;
    memcpy(desc.projectionMatrix, g.proj_rel_col, sizeof desc.projectionMatrix);
    memcpy(desc.worldCameraOrigin, g.cam_rel, sizeof desc.worldCameraOrigin);
    desc.ndcFlipY = false;
    desc.pRtShadowParameters = &sh;
    desc.pRtAOParameters = &ao;
    desc.pRtShadowAODenoiserParameters = &dn;
    if (g.frame_count == 0) RT_LOG("XEG cmd begin: fn=%p handle=%p depth=%p normal=%p ao=%p tlas=%p proj[0]=%.3f\n",
                                   (void *)g.xeg_cmd, sl->xeg, (void *)sl->depth_view, (void *)sl->normal_view, (void *)sl->ao_view,
                                   (void *)g.tlas, (double)desc.projectionMatrix[0]);
    VkResult xr = g.xeg_cmd(cb, sl->xeg, &desc);
    if (g.frame_count == 0) RT_LOG("XEG cmd recorded: r=%d\n", (int)xr);
    if (xr != VK_SUCCESS) {
        if (!g.xeg_cmd_failed_logged++) RT_LOG("HMS_XEG_CmdRenderRTVisibleMask failed: %d\n", (int)xr);
        return NULL;
    }
    vk_full_barrier(cb);
    sl->mask_frame = g_frame_id;
    g_slot = sl;
    g.mask_frame = g_frame_id;
    g_mask_prepared = true;
    ohos_rt_set_mask_ready(true);
    g.frame_count++;
    g.stats_frame_meshes = ninst;
    g.stats_frame_verts = 0;
    if (g.frame_count <= 3 || (g.frame_count % 120) == 0)
        RT_LOG("frame %u: %u instances (%u built, %u refit), %u meshes / %u passes, AS %.1f MiB, capture %.1f/%.0f MiB, xeg=%d\n",
               g.frame_count, ninst, built, updated, g_nframe, g_passes_this_frame,
               (double)g.stats_bytes_as / (1024.0 * 1024.0), (double)(g.cap_used_slots * 16) / (1024.0 * 1024.0),
               (double)g.cap_size / (1024.0 * 1024.0), (int)xr);

    // 5) RT-P3 reflection prototype: ray-gen compute (water material mask -> world-space reflected rays),
    //    XEG RTReflection hit-info pass; color resolve happens later once the lit scene view is known.
    if (refl_on && slot_ensure_refl(sl, cb)) {
        VkDescriptorSet ds = vk_alloc_set(g.refl_gen_set_layout);
        VkDescriptorImageInfo ii[5] = {
            {vk_default_sampler(false), sl->depth_view, VK_IMAGE_LAYOUT_GENERAL},
            {vk_default_sampler(false), sl->normal_view, VK_IMAGE_LAYOUT_GENERAL},
            {vk_default_sampler(false), sl->mat_view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, sl->refl_origin_view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, sl->refl_dir_view, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet w[5];
        for (int i = 0; i < 5; i++)
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds,
                                          .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                          .descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                                  : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                          .pImageInfo = &ii[i]};
        vkUpdateDescriptorSets(g_vk.dev, 5, w, 0, NULL);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.refl_gen_pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.refl_gen_layout, 0, 1, &ds, 0, NULL);
        RtReflPush pc;
        memset(&pc, 0, sizeof pc);
        memcpy(pc.m, g.inv_proj_rel_col, sizeof pc.m);
        pc.params[0] = (float)dw, pc.params[1] = (float)dh, pc.params[2] = (float)ohos_rt_water_material(),
        pc.params[3] = (float)ohos_rt_wetness() / 100.0f;
        ohos_rt_reflection_mask(pc.mask);
        vkCmdPushConstants(cb, g.refl_gen_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof pc, &pc);
        vkCmdDispatch(cb, (sl->refl_w + 7) / 8, (sl->refl_h + 7) / 8, 1);
        vk_full_barrier(cb);
        OhosXegRTReflectionDescription rd;
        memset(&rd, 0, sizeof rd);
        rd.sType = 3;  // XEG_STRUCTURE_TYPE_RT_REFLECTION_DESCRIPTION
        rd.inputRayOriginImage = sl->refl_origin_view;
        rd.inputRayDirectionImage = sl->refl_dir_view;
        rd.outputReflectionInfoImage = sl->refl_hit_view;
        rd.accelerationStructure = g.tlas;
        rd.rayMin = 0.05f;
        rd.rayMax = 80.0f;
        rd.reflectionCullMask = 0xFFu;  // rayFlags = 0, cullMask = 0xFF
        VkResult rr = g.xeg_refl_cmd(cb, sl->xeg_refl, &rd);
        if (rr == VK_SUCCESS) {
            vk_full_barrier(cb);
            sl->refl_frame = g_frame_id;
            g_refl_slot = sl;
            g_refl_prepared_frame = g_frame_id;
            g.refl_frames++;
            if (g.refl_frames <= 3 || (g.refl_frames % 120) == 0)
                RT_LOG("reflection frame %llu: %ux%u rays (water_mat=%d, wet_ids=%d, wetness=%d%%), XEG RTReflection ok\n",
                       (unsigned long long)g.refl_frames, sl->refl_w, sl->refl_h, ohos_rt_water_material(),
                       ohos_rt_wet_material_count(), ohos_rt_wetness());
        } else if (g.refl_failed_logged++ < 3) {
            RT_LOG("HMS_XEG_CmdRenderRTReflection failed: %d\n", (int)rr);
        }
    }
    return (void *)sl->ao_view;
}

// ------------------------------------------------------------------ composite hook
bool ohos_rt_render_reflection_wanted(void) {
    return ohos_rt_requested() && g.active && ohos_rt_reflection_strength() > 0 && ohos_rt_xeg_reflection() && g.xeg_refl_loaded &&
           !g.xeg_refl_failed;
}
float ohos_rt_render_reflection_strength(void) { return (float)ohos_rt_reflection_strength() / 100.0f; }

void *ohos_rt_render_reflection_resolve(void *cb_arg, void *sceneView) {
    VkCommandBuffer cb = (VkCommandBuffer)cb_arg;
    RtSlot *sl = g_refl_slot;
    if (!g.active || !ohos_rt_requested() || !cb || !sceneView || !sl || !sl->refl_ready || !g.refl_pipe_ok) return NULL;
    if (!g_frame_started || renderer_present_count() != g_frame_id) return NULL;
    if (g_refl_prepared_frame != g_frame_id) return NULL;
    if (g_refl_resolved_frame == g_frame_id) return (void *)sl->refl_color_view;
    VkDescriptorSet ds = vk_alloc_set(g.refl_res_set_layout);
    VkDescriptorImageInfo ii[5] = {
        {vk_default_sampler(true), (VkImageView)sceneView, VK_IMAGE_LAYOUT_GENERAL},
        {vk_default_sampler(false), sl->refl_hit_view, VK_IMAGE_LAYOUT_GENERAL},
        {vk_default_sampler(false), sl->refl_origin_view, VK_IMAGE_LAYOUT_GENERAL},
        {vk_default_sampler(false), sl->refl_dir_view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, sl->refl_color_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet w[5];
    for (int i = 0; i < 5; i++)
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds,
                                      .dstBinding = (uint32_t)i, .descriptorCount = 1,
                                      .descriptorType = i < 4 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                      .pImageInfo = &ii[i]};
    vkUpdateDescriptorSets(g_vk.dev, 5, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.refl_res_pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.refl_res_layout, 0, 1, &ds, 0, NULL);
    RtReflPush pc;
    memset(&pc, 0, sizeof pc);
    memcpy(pc.m, g.proj_rel_col, sizeof pc.m);
    pc.params[0] = (float)sl->refl_w, pc.params[1] = (float)sl->refl_h, pc.params[2] = 0.0f, pc.params[3] = 0.0f;
    vkCmdPushConstants(cb, g.refl_res_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof pc, &pc);
    vkCmdDispatch(cb, (sl->refl_w + 7) / 8, (sl->refl_h + 7) / 8, 1);
    vk_full_barrier(cb);
    g_refl_resolved_frame = g_frame_id;
    return (void *)sl->refl_color_view;
}

bool ohos_rt_render_ao_mask_available(void) {
    if (!ohos_rt_requested() || !g.active || !g_frame_started || renderer_present_count() != g_frame_id) return false;
    if (g_mask_prepared) return ohos_rt_mask_ready();
    return g_frame_pending && g_nframe > 0 && g_pend_depth && g_pend_normal;
}
void *ohos_rt_render_ao_mask_view(void) {
    RtSlot *sl = g_slot;
    if (!ohos_rt_requested() || !g.active || !sl || !sl->used || !sl->xeg || !sl->ao_view) return NULL;
    if (!g_frame_started || renderer_present_count() != g_frame_id) return NULL;
    if (sl->mask_frame != g_frame_id) return NULL;
    if (!ohos_rt_mask_ready()) return NULL;
    return (void *)sl->ao_view;
}
float ohos_rt_render_ao_strength(void) { return (float)ohos_rt_ao_strength() / 100.0f; }
float ohos_rt_render_shadow_strength(void) { return (float)ohos_rt_shadow_strength() / 100.0f; }

void ohos_rt_render_stats(uint32_t *meshes, uint32_t *frame_meshes, uint32_t *frame_verts, uint64_t *bytes_blas,
                          char *status, uint32_t status_cap) {
    if (meshes) *meshes = g_nmesh;
    if (frame_meshes) *frame_meshes = g.stats_frame_meshes;
    if (frame_verts) *frame_verts = g.stats_frame_verts;
    if (bytes_blas) *bytes_blas = g.stats_bytes_as;
    if (status && status_cap) snprintf(status, status_cap, "%s", g.status[0] ? g.status : "off");
}
const char *ohos_rt_render_overlay_short(void) {
    if (!g.active || !ohos_rt_requested()) return "";
    RtSlot *sl = g_slot;
    bool sh = ohos_rt_shadow_strength() > 0;
    if (sl && sl->xeg && ohos_rt_mask_ready()) return sh ? "RT-AO+SH" : "RT-AO";
    return sh ? "RT-AO+SH(wait)" : "RT-AO(wait)";
}

#else  // !__OHOS__
#include "ohos_rt_render.h"
bool ohos_rt_render_scene_begin(void) { return false; }
void ohos_rt_render_scene_end(void *a, void *b, int c, uint32_t d, uint32_t e, uint32_t f, void *g, int h, uint32_t i, uint32_t j,
                              void *k, int l, uint32_t m, uint32_t n) {
    (void)a,(void)b,(void)c,(void)d,(void)e,(void)f,(void)g,(void)h,(void)i,(void)j,(void)k,(void)l,(void)m,(void)n;
}
bool ohos_rt_render_capture_active(void) { return false; }
void ohos_rt_render_capture_vp(const float *u, uint32_t size, int fy, int fx, int dm) { (void)u;(void)size;(void)fy;(void)fx;(void)dm; }
void ohos_rt_render_capture_shadow_vp(const float *u, uint32_t size, int w, int h) { (void)u;(void)size;(void)w;(void)h; }
bool ohos_rt_render_capture_wanted(void) { return false; }
bool ohos_rt_render_draw_begin(uint64_t k, bool i, int t, const void *p, uint32_t c, uint32_t vb, uint32_t vc, OhosRtCapParam *o) {
    (void)k,(void)i,(void)t,(void)p,(void)c,(void)vb,(void)vc,(void)o; return false;
}
void ohos_rt_render_draw_abort(void) {}
bool ohos_rt_render_cap_buffer_info(void *o, uint64_t *f, uint64_t *r) { (void)o,(void)f,(void)r; return false; }
bool ohos_rt_render_reflection_wanted(void) { return false; }
void *ohos_rt_render_reflection_resolve(void *cb, void *sv) { (void)cb, (void)sv; return NULL; }
float ohos_rt_render_reflection_strength(void) { return 0.0f; }
bool ohos_rt_render_ao_mask_available(void) { return false; }
void *ohos_rt_render_ao_mask_prepare(void *cb) { (void)cb; return NULL; }
void *ohos_rt_render_ao_mask_view(void) { return NULL; }
float ohos_rt_render_ao_strength(void) { return 0.0f; }
float ohos_rt_render_shadow_strength(void) { return 0.0f; }
void ohos_rt_render_stats(uint32_t *a, uint32_t *b, uint32_t *c, uint64_t *d, char *s, uint32_t n) {
    (void)a,(void)b,(void)c,(void)d; if (s && n) s[0] = 0;
}
const char *ohos_rt_render_overlay_short(void) { return ""; }
#endif