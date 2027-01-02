#include "mln_maleoon.h"
#include "mln_direct_shadow.h"
#include "ubotex_spv.h"
#include "../vulkan/passdbg.h"  // b552: skipfs/onlyfs control list (<data root>/android/skipfs) for the direct renderer too

#include <maleoon/maleoon.h>
#include <dlfcn.h>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <sched.h>
#include <time.h>
#include <math.h>
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

// Resolve the full Mln entry-point table the same way the b448-b455 probes did: libmaleoon only exports
// MlnGetDeviceProcAddr; device-level symbols come from GPA(device).
typedef struct MlnDirectApi {
#define MLV_MLN_SYMBOL(name, group) PFN_Mln##name name;
#include "MLVMlnSymbols.def"
#undef MLV_MLN_SYMBOL
} MlnDirectApi;

static MlnDirectApi g_api;
static void *g_lib;
static int g_load_state;  // 0 untried, 1 ok, -1 failed

static int direct_api_load(void) {
    if (g_load_state) return g_load_state > 0;
    g_load_state = -1;
    const char *cands[] = {"libmaleoon.so", "libmaleoon_v300.so", "/system/lib64/libmaleoon.so",
                           "/system/lib64/libmaleoon_v300.so", "/vendor/lib64/libmaleoon.so", nullptr};
    for (int i = 0; cands[i]; i++) {
        g_lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (g_lib) break;
    }
    if (!g_lib) return 0;
    memset(&g_api, 0, sizeof g_api);
    g_api.GetDeviceProcAddr = (PFN_MlnGetDeviceProcAddr)dlsym(g_lib, "MlnGetDeviceProcAddr");
    if (!g_api.GetDeviceProcAddr) return 0;
    g_api.CreateDevice = (PFN_MlnCreateDevice)g_api.GetDeviceProcAddr(nullptr, "MlnCreateDevice");
    if (!g_api.CreateDevice) return 0;
    g_load_state = 1;
    return 1;
}

static void direct_api_bind_device(MlnDevice dev) {
#define MLV_MLN_SYMBOL(name, group) \
    if (!g_api.name) g_api.name = (PFN_Mln##name)g_api.GetDeviceProcAddr(dev, "Mln" #name);
#include "MLVMlnSymbols.def"
#undef MLV_MLN_SYMBOL
}

extern "C" int mlnDirectAvailable(void) { return direct_api_load(); }

// b520: record the last direct-shadow driver step for the crash report ("last vkdbg: ...")
extern "C" void mlnVkSetLastDbg(const char *);
#define DS_STEP(...) do { char _dsb[224]; snprintf(_dsb, sizeof _dsb, __VA_ARGS__); mlnVkSetLastDbg(_dsb); } while (0)

namespace {

struct D {
    MlnDevice dev = nullptr;
    MlnQueue queue = nullptr;
    MlnProgramCache cache = nullptr;
    MlnGpuMemoryProperties memprops{};
    MlnGpuProperties props{};
};

static void dlog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[mln] direct: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    fflush(stderr);
    va_end(ap);
}

static int create_ctx(D *d) {
    if (!direct_api_load()) return 0;
    MlnQueueDescriptor qd{};
    qd.priority = MLN_QUEUE_PRIORITY_MEDIUM;
    MlnDeviceDescriptor dd{};
    dd.queueDescriptorCount = 1;
    dd.queueDescriptors = &qd;
    d->dev = g_api.CreateDevice(&dd);
    if (!d->dev) return 0;
    direct_api_bind_device(d->dev);
    d->queue = g_api.GetDeviceQueue(d->dev, 0);
    if (!d->queue) return 0;
    MlnProgramCacheDescriptor pcd{};
    d->cache = g_api.CreateProgramCache(d->dev, &pcd);
    if (!d->cache) return 0;
    g_api.GetGpuProperties(d->dev, &d->props);
    g_api.GetGpuMemoryProperties(d->dev, &d->memprops);
    dlog("ctx device=%p queue=%p driver=0x%08x memTypes=%u", (void *)d->dev, (void *)d->queue,
         d->props.driverVersion, d->memprops.memoryTypeCount);
    for (uint32_t mi = 0; mi < d->memprops.memoryTypeCount; mi++)  // b728: memory type table (vis=2 coh=4 cached=8 devlocal=1)
        dlog("memtype[%u] flags=0x%x heap=%u", mi, d->memprops.memoryTypes[mi].propertyFlags, (unsigned)d->memprops.memoryTypes[mi].heapIndex);
    // b717: native ray tracing capability probe (for the reflective-material RT plan; log-only, no behavior change).
    {
        MlnGpuFeatures feat{};
        if (g_api.GetGpuFeatures && g_api.GetGpuFeatures(d->dev, &feat) == MLN_STATUS_SUCCESS)
            dlog("rt feat: accelerationStructure=%d rayQuery=%d callable(raygen/compute/frag)=%d/%d/%d",
                 (int)feat.accelerationStructure, (int)feat.rayQuery, (int)feat.callableInRaygen,
                 (int)feat.callableInCompute, (int)feat.callableInFragment);
        else dlog("rt feat: MlnGetGpuFeatures unavailable");
        MlnRayTracingCapabilities caps{};
        if (g_api.GetRayTracingCapabilities && g_api.GetRayTracingCapabilities(d->dev, &caps) == MLN_STATUS_SUCCESS)
            dlog("rt caps: geo=%llu inst=%llu prim=%llu asPerStage=%u asPerSet=%u scratchAlign=%u callables=%u rtWG=%ux%ux%u",
                 (unsigned long long)caps.maxGeometriesPerStructure, (unsigned long long)caps.maxInstancesPerStructure,
                 (unsigned long long)caps.maxPrimitivesPerGeometry, caps.maxAccelerationStructuresPerStage,
                 caps.maxAccelerationStructuresPerBindingSet, caps.minScratchOffsetAlignment, caps.maxCallablesPerProgram,
                 caps.maxComputeRaytracingWorkGroupsX, caps.maxComputeRaytracingWorkGroupsY,
                 caps.maxComputeRaytracingWorkGroupsZ);
        else dlog("rt caps: MlnGetRayTracingCapabilities unavailable");
        dlog("rt syms: asOG=%d asDG=%d buildSizes=%d createAS=%d asAddr=%d checkCompat=%d", g_api.CreateAccelerationStructureObjectGroup != nullptr,
             g_api.CreateAccelerationStructureDataGraph != nullptr, g_api.GetAccelerationStructureBuildSizes != nullptr,
             g_api.CreateAccelerationStructure != nullptr, g_api.GetAccelerationStructureDeviceAddress != nullptr,
             g_api.CheckAccelerationStructureCompatibility != nullptr);
    }
    return 1;
}

static void destroy_ctx(D *d) {
    if (!d->dev) return;
    if (g_api.QueueWaitIdle && d->queue) g_api.QueueWaitIdle(d->queue);
    if (d->cache && g_api.DestroyProgramCache) g_api.DestroyProgramCache(d->dev, d->cache);
    if (g_api.DestroyDevice) g_api.DestroyDevice(d->dev);
    memset(d, 0, sizeof *d);
}

static uint32_t pick_mem_type(const D *d, uint32_t bits, bool want_host) {
    uint32_t best = 0xffffffffu;
    for (uint32_t i = 0; i < d->memprops.memoryTypeCount; i++) {
        uint32_t f = d->memprops.memoryTypes[i].propertyFlags;
        if (!(bits & (1u << i))) continue;
        if (want_host) {
            if ((f & MLN_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & MLN_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                return i;
        } else {
            if (f & MLN_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) return i;
        }
        if (best == 0xffffffffu) best = i;
    }
    return best;
}

static MlnDeviceMemory alloc_resource_mem(const D *d, MlnResource res, bool host, MlnDeviceSize *out_size) {
    MlnResourceMemoryRequirementsDescriptor rrd{};
    MlnMemoryRequirements mr{};
    rrd.resource = res;
    g_api.GetResourceMemoryRequirements(d->dev, &rrd, &mr);
    if (out_size) *out_size = mr.size;
    uint32_t mt = pick_mem_type(d, mr.memoryTypeBits, host);
    if (mt == 0xffffffffu) return nullptr;
    MlnMemoryAllocateDescriptor mad{};
    mad.allocationSize = mr.size;
    mad.memoryTypeIndex = mt;
    mad.dedicatedResource = res;
    MlnDeviceMemory mem = g_api.AllocateMemory(d->dev, &mad);
    if (!mem) return nullptr;
    MlnBindResourceMemoryDescriptor bmd{};
    bmd.resource = res;
    bmd.memory = mem;
    bmd.offset = 0;
    g_api.BindResourceMemory(d->dev, &bmd);
    return mem;
}

// b726: readback buffers are read by the CPU right after the GPU wrote them, so prefer HOST_CACHED memory (type 0xb =
// DEVICE_LOCAL|HOST_VISIBLE|HOST_CACHED on this GPU) instead of the uncached coherent type pick_mem_type() returns:
// uncached CPU reads measured ~1.1 GB/s (7.5 ms for one 1080p frame).  Non-coherent: callers invalidate before reading.
static MlnDeviceMemory alloc_resource_mem_cached(const D *d, MlnResource res, MlnDeviceSize *out_size) {
    MlnResourceMemoryRequirementsDescriptor rrd{};
    MlnMemoryRequirements mr{};
    rrd.resource = res;
    g_api.GetResourceMemoryRequirements(d->dev, &rrd, &mr);
    if (out_size) *out_size = mr.size;
    uint32_t mt = 0xffffffffu;
    for (uint32_t i = 0; i < d->memprops.memoryTypeCount; i++) {
        uint32_t f = d->memprops.memoryTypes[i].propertyFlags;
        if (!(mr.memoryTypeBits & (1u << i))) continue;
        if ((f & (MLN_MEMORY_PROPERTY_HOST_VISIBLE_BIT | MLN_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
            (MLN_MEMORY_PROPERTY_HOST_VISIBLE_BIT | MLN_MEMORY_PROPERTY_HOST_CACHED_BIT)) { mt = i; break; }
    }
    if (mt == 0xffffffffu) return alloc_resource_mem(d, res, true, out_size);
    static int logged;
    if (!logged) { logged = 1; fprintf(stderr, "[mln] direct: readback mem: cached type %u\n", mt); fflush(stderr); }
    MlnMemoryAllocateDescriptor mad{};
    mad.allocationSize = mr.size;
    mad.memoryTypeIndex = mt;
    MlnDeviceMemory mem = g_api.AllocateMemory(d->dev, &mad);
    if (!mem) return nullptr;
    MlnBindResourceMemoryDescriptor bmd{};
    bmd.resource = res;
    bmd.memory = mem;
    bmd.offset = 0;
    g_api.BindResourceMemory(d->dev, &bmd);
    return mem;
}

static MlnResource make_buffer(const D *d, MlnDeviceSize size, uint32_t usage, bool host, MlnDeviceMemory *mem,
                               void **map, MlnDeviceSize *alloc_size) {
    MlnBufferDescriptor bd{};
    bd.size = size;
    bd.usage = usage;
    MlnResource r = g_api.CreateBufferResource(d->dev, &bd);
    if (!r) return nullptr;
    *mem = alloc_resource_mem(d, r, host, alloc_size);
    if (!*mem) return nullptr;
    if (map) {
        *map = nullptr;
        MlnMemoryMapDescriptor mm{};
        mm.memory = *mem;
        mm.offset = 0;
        mm.size = size;
        g_api.MapMemory(d->dev, &mm, map);
    }
    return r;
}

static void flush_mem(const D *d, MlnDeviceMemory mem, MlnDeviceSize off, MlnDeviceSize size) {
    MlnMappedMemoryRangeDescriptor fr{};
    fr.memory = mem;
    fr.offset = off;
    fr.size = size;
    g_api.FlushMappedMemoryRanges(d->dev, 1, &fr);
}

static MlnResource make_image2d(const D *d, uint32_t w, uint32_t h, MlnFormat fmt, uint32_t usage, MlnDeviceMemory *mem,
                                MlnResourceView *view) {
    MlnImageDescriptor id{};
    id.imageType = MLN_IMAGE_TYPE_2D;
    id.format = fmt;
    id.size.width = w;
    id.size.height = h;
    id.size.depth = 1;
    id.mipLevels = 1;
    id.arrayLayers = 1;
    id.samples = MLN_SAMPLE_COUNT_1_BIT;
    id.tiling = MLN_IMAGE_TILING_OPTIMAL;
    id.usage = usage;
    id.initialLayout = MLN_IMAGE_LAYOUT_UNDEFINED;
    MlnResource img = g_api.CreateImageResource(d->dev, &id);
    if (!img) return nullptr;
    *mem = alloc_resource_mem(d, img, false, nullptr);
    if (!*mem) return nullptr;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = fmt;
    ivd.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.levelCount = 1;
    ivd.subresourceRange.layerCount = 1;
    *view = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!*view) return nullptr;
    return img;
}

static MlnObjectGroup make_barrier_og(const D *d, MlnResource img, MlnImageLayout oldL, MlnImageLayout newL,
                                      MlnProgramStageFlags srcStage, MlnProgramStageFlags dstStage,
                                      MlnAccessFlags srcAccess, MlnAccessFlags dstAccess,
                                      uint32_t levelCount = 1, MlnImageAspectFlags aspect = MLN_IMAGE_ASPECT_COLOR_BIT) {
    MlnImageMemoryBarrier imb{};
    imb.srcStageMask = srcStage;
    imb.srcAccessMask = srcAccess;
    imb.dstStageMask = dstStage;
    imb.dstAccessMask = dstAccess;
    imb.oldLayout = oldL;
    imb.newLayout = newL;
    imb.imageResource = img;
    imb.subresourceRange.aspectMask = aspect;
    imb.subresourceRange.levelCount = levelCount ? levelCount : 1;
    imb.subresourceRange.layerCount = 1;
    MlnBarrierObjectGroupDescriptor bogd{};
    bogd.imageMemoryBarrierCount = 1;
    bogd.imageMemoryBarriers = &imb;
    return g_api.CreateBarrierObjectGroup(d->dev, &bogd);
}

static void ds_tex_flush(void);  // b715: drain deferred texture uploads (defined with the upload staging code)
static uint64_t ds_now_ns(void);  // b725: forward decl (defined below) for the submit/present breakdown timers

// b725: submit_objects breakdown (ms accumulators + call count), printed from the CPUTIME line for present/dp analysis
static uint64_t g_so_t_create, g_so_t_qs, g_so_t_wt, g_so_t_des, g_so_n;

static int submit_objects(const D *d, MlnObjectGroup *ogs, uint32_t n, bool transfer, uint64_t pass_id) {
    uint64_t sT0 = ds_now_ns();
    ds_tex_flush();  // b715: pixels of textures created since the last scope boundary must be on the GPU before this submit
    MlnDataGraph dg = nullptr;
    if (transfer) {
        MlnTransferDataGraphDescriptor tgd{};
        tgd.objectGroupCount = n;
        tgd.objectGroups = ogs;
        dg = g_api.CreateTransferDataGraph(d->dev, &tgd);
    }
    if (!dg) return 0;
    MlnPassNodeDescriptor pn{};
    pn.passId = pass_id;
    MlnSchedulingGraphDescriptor sgd{};
    sgd.passNodeCount = 1;
    sgd.passNodes = &pn;
    MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d->dev, &sgd);
    if (!sg) {
        g_api.DestroyDataGraph(d->dev, dg);
        return 0;
    }
    uint64_t sT1 = ds_now_ns();
    MlnDataGraphSubmitDescriptor dgs{};
    dgs.dataGraph = dg;
    dgs.passId = pass_id;
    MlnSchedulingGraphSubmitDescriptor sgs{};
    sgs.schedulingGraph = sg;
    sgs.dataGraphCount = 1;
    sgs.dataGraphs = &dgs;
    MlnSubmitDescriptor sd{};
    sd.schedulingGraphCount = 1;
    sd.schedulingGraphs = &sgs;
    MlnStatus st = g_api.QueueSubmit(d->queue, &sd);
    uint64_t sT2 = ds_now_ns();
    MlnStatus wt = g_api.QueueWaitIdle(d->queue);
    uint64_t sT3 = ds_now_ns();
    g_api.DestroySchedulingGraph(d->dev, sg);
    g_api.DestroyDataGraph(d->dev, dg);
    uint64_t sT4 = ds_now_ns();
    g_so_t_create += sT1 - sT0; g_so_t_qs += sT2 - sT1; g_so_t_wt += sT3 - sT2; g_so_t_des += sT4 - sT3; g_so_n++;
    if (st != MLN_STATUS_SUCCESS || wt != MLN_STATUS_SUCCESS) {
        dlog("submit(pass=%llu transfer=%d) st=%d wait=%d", (unsigned long long)pass_id, transfer ? 1 : 0, (int)st,
             (int)wt);
        return 0;
    }
    return 1;
}

static int run_smoke(void) {
    D d{};
    if (!create_ctx(&d)) {
        dlog("ctx create failed");
        return -1;
    }
    int ok = 0;
    const uint32_t W = 64, H = 64;
    MlnResource img = nullptr, tile_img = nullptr, vb = nullptr, ubo = nullptr, tex_buf = nullptr, rb = nullptr;
    MlnResourceView img_view = nullptr, tile_view = nullptr;
    MlnDeviceMemory img_mem = nullptr, tile_mem = nullptr, vb_mem = nullptr, ubo_mem = nullptr, tex_buf_mem = nullptr,
                    rb_mem = nullptr;
    MlnRenderTarget rt = nullptr;
    MlnProgramInterface pi = nullptr;
    MlnProgram prog = nullptr;
    MlnBindingLayout layout = nullptr;
    MlnBindingSet bs = nullptr;
    MlnSampler sampler = nullptr;
    MlnObjectGroup gog = nullptr;
    void *vb_map = nullptr, *ubo_map = nullptr, *tex_map = nullptr, *rb_map = nullptr;
    MlnDeviceSize vb_alloc = 0, ubo_alloc = 0, tex_alloc = 0, rb_alloc = 0;

    // ---- color target 64x64 RGBA8 ----
    img = make_image2d(&d, W, H, MLN_FORMAT_R8G8B8A8_UNORM,
                       MLN_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | MLN_IMAGE_USAGE_TRANSFER_SRC_BIT, &img_mem, &img_view);
    dlog("step: target image=%p view=%p mem=%p", (void *)img, (void *)img_view, (void *)img_mem);
    if (!img || !img_view) goto done;
    {
        MlnAttachmentDescriptor att{};
        att.imageResourceView = img_view;
        att.imageLayout = MLN_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = MLN_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = MLN_ATTACHMENT_STORE_OP_STORE;
        att.clearValue.color.f[0] = 0.05f;
        att.clearValue.color.f[1] = 0.10f;
        att.clearValue.color.f[2] = 0.15f;
        att.clearValue.color.f[3] = 1.0f;
        MlnRenderTargetDescriptor rtd{};
        rtd.renderArea.size.width = W;
        rtd.renderArea.size.height = H;
        rtd.layerCount = 1;
        rtd.colorCount = 1;
        rtd.colors = &att;
        rt = g_api.CreateRenderTarget(d.dev, &rtd);
        dlog("step: render target=%p", (void *)rt);
        if (!rt) goto done;
    }

    // ---- vertex buffer: pos.xy + uv.xy, 3 vertices ----
    {
        static const float verts[3 * 4] = {
            -0.8f, -0.8f, 0.0f, 1.0f,
             0.8f, -0.8f, 1.0f, 1.0f,
             0.0f,  0.8f, 0.5f, 0.0f,
        };
        const MlnDeviceSize vb_size = sizeof verts;
        vb = make_buffer(&d, vb_size, MLN_BUFFER_USAGE_VERTEX_BUFFER_BIT, true, &vb_mem, &vb_map, &vb_alloc);
        dlog("step: vb=%p mem=%p map=%p", (void *)vb, (void *)vb_mem, vb_map);
        if (!vb || !vb_map) goto done;
        memcpy(vb_map, verts, sizeof verts);
        flush_mem(&d, vb_mem, 0, vb_size);
    }

    // ---- uniform buffer: color + offsets ----
    {
        static const float ubodata[8] = {0.8f, 0.4f, 0.2f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        ubo = make_buffer(&d, sizeof ubodata, MLN_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, &ubo_mem, &ubo_map, &ubo_alloc);
        if (!ubo || !ubo_map) goto done;
        memcpy(ubo_map, ubodata, sizeof ubodata);
        flush_mem(&d, ubo_mem, 0, sizeof ubodata);
    }

    // ---- 2x2 constant texture (all texels 0.5 grey), upload via transfer OG ----
    {
        tile_img = make_image2d(&d, 2, 2, MLN_FORMAT_R8G8B8A8_UNORM,
                                MLN_IMAGE_USAGE_SAMPLED_BIT | MLN_IMAGE_USAGE_TRANSFER_DST_BIT, &tile_mem, &tile_view);
        dlog("step: tile img=%p view=%p mem=%p", (void *)tile_img, (void *)tile_view, (void *)tile_mem);
        if (!tile_img || !tile_view) goto done;
        const MlnDeviceSize tb_size = 16;
        tex_buf = make_buffer(&d, tb_size, MLN_BUFFER_USAGE_TRANSFER_SRC_BIT, true, &tex_buf_mem, &tex_map, &tex_alloc);
        if (!tex_buf || !tex_map) goto done;
        unsigned char *tp = (unsigned char *)tex_map;
        for (int i = 0; i < 16; i += 4) {
            tp[i + 0] = 0x80;
            tp[i + 1] = 0x80;
            tp[i + 2] = 0x80;
            tp[i + 3] = 0xff;
        }
        flush_mem(&d, tex_buf_mem, 0, tb_size);

        MlnObjectGroup bog = make_barrier_og(&d, tile_img, MLN_IMAGE_LAYOUT_UNDEFINED, MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                             MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                             MLN_ACCESS_MEMORY_WRITE_BIT, MLN_ACCESS_TRANSFER_WRITE_BIT);
        MlnBufferImageCopyRegion reg{};
        reg.bufferOrigin = 0;
        reg.bufferRowLength = 2;
        reg.bufferImageHeight = 2;
        reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageSize.width = 2;
        reg.imageSize.height = 2;
        reg.imageSize.depth = 1;
        MlnCopyBufferToImageDescriptor cbi{};
        cbi.srcBufferResource = tex_buf;
        cbi.dstImageResource = tile_img;
        cbi.regionCount = 1;
        cbi.regions = &reg;
        MlnTransferCommandDescriptor tcmd{};
        tcmd.type = MLN_TRANSFER_COMMAND_TYPE_COPY_BUFFER_TO_IMAGE;
        tcmd.data.copyBufferToImageDesc = &cbi;
        MlnTransferObjectGroupDescriptor tod{};
        tod.commandCount = 1;
        tod.commands = &tcmd;
        MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d.dev, &tod);
        if (!bog || !tog) goto done;
        MlnObjectGroup uogs[2] = {bog, tog};
        int su = submit_objects(&d, uogs, 2, true, 10);
        g_api.DestroyObjectGroup(d.dev, tog);
        g_api.DestroyObjectGroup(d.dev, bog);
        if (!su) goto done;

        MlnObjectGroup sbog = make_barrier_og(&d, tile_img, MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                              MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                              MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                              MLN_ACCESS_TRANSFER_WRITE_BIT, MLN_ACCESS_SHADER_READ_BIT);
        if (!sbog) goto done;
        int sb = submit_objects(&d, &sbog, 1, true, 11);
        g_api.DestroyObjectGroup(d.dev, sbog);
        if (!sb) goto done;
    }

    // ---- sampler ----
    {
        MlnSamplerDescriptor sd{};
        sd.magFilter = MLN_FILTER_NEAREST;
        sd.minFilter = MLN_FILTER_NEAREST;
        sd.mipmapMode = MLN_SAMPLER_MIPMAP_MODE_NEAREST;
        sd.addressModeU = sd.addressModeV = sd.addressModeW = MLN_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sd.minLod = 0.0f;
        sd.maxLod = 0.0f;
        sampler = g_api.CreateSampler(d.dev, &sd);
        dlog("step: sampler=%p", (void *)sampler);
        if (!sampler) goto done;
    }

    // ---- binding layout + set: sparse binding 0 (UBO) + binding 32 (combined image sampler) ----
    {
        MlnBindingSlot slots[2]{};
        slots[0].slot = 0;
        slots[0].type = MLN_BINDING_TYPE_UNIFORM_BUFFER;
        slots[0].slotCount = 1;
        slots[0].stageFlags = MLN_SHADER_STAGE_VERTEX_BIT | MLN_SHADER_STAGE_FRAGMENT_BIT;
        slots[1].slot = 32;
        slots[1].type = MLN_BINDING_TYPE_COMBINED_IMAGE_SAMPLER;
        slots[1].slotCount = 1;
        slots[1].stageFlags = MLN_SHADER_STAGE_FRAGMENT_BIT;
        MlnBindingSlotFlags flags[2]{};
        MlnBindingLayoutDescriptor bld{};
        bld.bindingCount = 2;
        bld.bindings = slots;
        bld.bindingFlags = flags;
        layout = g_api.CreateBindingLayout(d.dev, &bld);
        dlog("step: layout=%p", (void *)layout);
        if (!layout) goto done;
        bs = g_api.CreateBindingSet(d.dev, layout, 0);
        dlog("step: bindingSet=%p", (void *)bs);
        if (!bs) goto done;
        MlnBindingBufferDescriptor bfd{};
        bfd.bufferResource = ubo;
        bfd.offset = 0;
        bfd.range = 32;
        MlnBindingImageDescriptor ifd{};
        ifd.sampler = sampler;
        ifd.imageResourceView = tile_view;
        ifd.imageLayout = MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        MlnWriteBindingSet writes[2]{};
        writes[0].dstSet = bs;
        writes[0].dstBinding = 0;
        writes[0].bindingCount = 1;
        writes[0].bindingType = MLN_BINDING_TYPE_UNIFORM_BUFFER;
        writes[0].bufferDescriptor = &bfd;
        writes[1].dstSet = bs;
        writes[1].dstBinding = 32;
        writes[1].bindingCount = 1;
        writes[1].bindingType = MLN_BINDING_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1].imageDescriptor = &ifd;
        g_api.UpdateBindingSets(d.dev, 2, writes, 0, nullptr);
        dlog("step: binding update done");
        if (g_api.GetDeviceProcAddr) {
            // no status return; bind failure shows up as no draw / black pixels
        }
    }

    // ---- graphics program ----
    {
        MlnProgramInterfaceDescriptor pid{};
        pid.bindingLayoutCount = 1;
        pid.bindingLayouts = &layout;
        pi = g_api.CreateProgramInterface(d.dev, &pid);
        MlnShaderDescriptor sds[2]{};
        MlnShaderStageState stages[2]{};
        sds[0].sourceSize = ubotex_vert_spv_size;
        sds[0].source = ubotex_vert_spv;
        sds[1].sourceSize = ubotex_frag_spv_size;
        sds[1].source = ubotex_frag_spv;
        stages[0].stage = MLN_SHADER_STAGE_VERTEX_BIT;
        stages[0].shaderDescriptor = &sds[0];
        stages[0].name = "main";
        stages[1].stage = MLN_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].shaderDescriptor = &sds[1];
        stages[1].name = "main";
        MlnVertexInputBindingState vib{};
        vib.binding = 0;
        vib.stride = 16;
        vib.inputRate = MLN_VERTEX_INPUT_RATE_VERTEX;
        MlnVertexInputAttributeState via[2]{};
        via[0].location = 0;
        via[0].binding = 0;
        via[0].format = MLN_FORMAT_R32G32_SFLOAT;
        via[0].offset = 0;
        via[1].location = 1;
        via[1].binding = 0;
        via[1].format = MLN_FORMAT_R32G32_SFLOAT;
        via[1].offset = 8;
        MlnVertexInputState vis{};
        vis.vertexBindingStateCount = 1;
        vis.vertexBindingStates = &vib;
        vis.vertexAttributeStateCount = 2;
        vis.vertexAttributeStates = via;
        MlnInputAssemblyState ia{};
        ia.topology = MLN_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        MlnViewport vp{};
        vp.width = (float)W;
        vp.height = (float)H;
        vp.maxDepth = 1.0f;
        MlnRect2D sc{};
        sc.size.width = W;
        sc.size.height = H;
        MlnViewportState vps{};
        vps.viewportCount = 1;
        vps.viewports = &vp;
        vps.scissorCount = 1;
        vps.scissors = &sc;
        MlnRasterizationState rs{};
        rs.polygonMode = MLN_POLYGON_MODE_FILL;
        rs.cullMode = MLN_CULL_MODE_NONE_BIT;
        rs.frontFace = MLN_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        rs.depthClampEnable = MLN_FALSE;
        rs.depthClipEnable = MLN_TRUE;
        rs.depthBiasEnable = MLN_FALSE;
        MlnMultisampleState ms{};
        ms.rasterizationSamples = MLN_SAMPLE_COUNT_1_BIT;
        ms.alphaToCoverageEnable = MLN_FALSE;
        ms.alphaToOneEnable = MLN_FALSE;
        MlnDepthStencilState ds{};
        ds.depthCompareOp = MLN_COMPARE_OP_ALWAYS;
        MlnColorBlendAttachmentState cba{};
        cba.colorWriteMask = MLN_COLOR_COMPONENT_R_BIT | MLN_COLOR_COMPONENT_G_BIT | MLN_COLOR_COMPONENT_B_BIT |
                             MLN_COLOR_COMPONENT_A_BIT;
        cba.blendEnable = MLN_FALSE;
        cba.srcColorBlendFactor = MLN_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = MLN_BLEND_FACTOR_ZERO;
        cba.colorBlendOp = MLN_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = MLN_BLEND_FACTOR_ONE;
        cba.dstAlphaBlendFactor = MLN_BLEND_FACTOR_ZERO;
        cba.alphaBlendOp = MLN_BLEND_OP_ADD;
        MlnColorBlendState cb{};
        cb.attachmentCount = 1;
        cb.attachments = &cba;
        MlnFormat color_fmt = MLN_FORMAT_R8G8B8A8_UNORM;
        MlnRenderingState rstate{};
        rstate.colorAttachmentCount = 1;
        rstate.colorAttachmentFormats = &color_fmt;
        rstate.depthAttachmentFormat = MLN_FORMAT_UNDEFINED;
        rstate.stencilAttachmentFormat = MLN_FORMAT_UNDEFINED;
        MlnGraphicsProgramState gps{};
        gps.stageCount = 2;
        gps.stages = stages;
        gps.vertexInputState = &vis;
        gps.inputAssemblyState = &ia;
        gps.viewportState = &vps;
        gps.rasterizationState = &rs;
        gps.multisampleState = &ms;
        gps.depthStencilState = &ds;
        gps.colorBlendState = &cb;
        gps.renderState = &rstate;
        gps.programInterface = pi;
        prog = g_api.CreateGraphicsProgram(d.dev, d.cache, &gps);
        dlog("step: program=%p", (void *)prog);
        if (!prog) goto done;
    }

    // ---- graphics OG: 1 draw with VB + UBO + sampled texture ----
    {
        MlnDeviceSize zero = 0, vb_size = sizeof(float) * 12, stride = 16;
        MlnResourceVertexBuffers rvb{};
        rvb.firstBinding = 0;
        rvb.bindingCount = 1;
        rvb.bufferResources = &vb;
        rvb.offsets = &zero;
        rvb.sizes = &vb_size;
        rvb.strides = &stride;
        MlnResourceBindingSets rbs{};
        rbs.firstSet = 0;
        rbs.bindingSetCount = 1;
        rbs.bindingSets = &bs;
        MlnResourceSetDescriptor rsd{};
        rsd.resourceBindingSets = &rbs;
        rsd.resourceVertexBuffers = &rvb;
        MlnDrawCommand draw{};
        draw.vertexCount = 3;
        draw.instanceCount = 1;
        draw.firstVertex = 0;
        draw.firstInstance = 0;
        MlnGraphicsCommand gcmd{};
        gcmd.type = MLN_GRAPHICS_COMMAND_TYPE_DRAW;
        gcmd.data.draw = &draw;
        MlnGraphicsCommandDescriptor ccd{};
        ccd.command = &gcmd;
        ccd.resourceSet = &rsd;
        MlnGraphicsObjectGroupDescriptor ogd{};
        ogd.program = prog;
        ogd.resourceSet = &rsd;
        ogd.commandCount = 1;
        ogd.commands = &ccd;
        dlog("step: creating gog...");
        gog = g_api.CreateGraphicsObjectGroup(d.dev, &ogd);
        dlog("step: gog=%p", (void *)gog);
        if (!gog) goto done;
        MlnGraphicsDataGraphDescriptor ggd{};
        ggd.objectGroupCount = 1;
        ggd.objectGroups = &gog;
        ggd.renderTarget = rt;
        MlnDataGraph dg = g_api.CreateGraphicsDataGraph(d.dev, &ggd);
        if (!dg) goto done;
        MlnPassNodeDescriptor pn{};
        pn.passId = 12;
        MlnSchedulingGraphDescriptor sgd{};
        sgd.passNodeCount = 1;
        sgd.passNodes = &pn;
        MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d.dev, &sgd);
        if (!sg) {
            g_api.DestroyDataGraph(d.dev, dg);
            goto done;
        }
        MlnDataGraphSubmitDescriptor dgs{};
        dgs.dataGraph = dg;
        dgs.passId = 12;
        MlnSchedulingGraphSubmitDescriptor sgs{};
        sgs.schedulingGraph = sg;
        sgs.dataGraphCount = 1;
        sgs.dataGraphs = &dgs;
        MlnSubmitDescriptor sd{};
        sd.schedulingGraphCount = 1;
        sd.schedulingGraphs = &sgs;
        MlnStatus st = g_api.QueueSubmit(d.queue, &sd);
        MlnStatus wt = g_api.QueueWaitIdle(d.queue);
        g_api.DestroySchedulingGraph(d.dev, sg);
        g_api.DestroyDataGraph(d.dev, dg);
        dlog("graphics submit st=%d wait=%d", (int)st, (int)wt);
        if (st != MLN_STATUS_SUCCESS || wt != MLN_STATUS_SUCCESS) goto done;
    }

    // ---- readback: barrier COLOR_ATTACHMENT -> TRANSFER_SRC + copy image -> buffer ----
    {
        const MlnDeviceSize rb_size = W * H * 4;
        rb = make_buffer(&d, rb_size, MLN_BUFFER_USAGE_TRANSFER_DST_BIT, true, &rb_mem, &rb_map, &rb_alloc);
        if (!rb || !rb_map) goto done;
        memset(rb_map, 0, rb_size);
        flush_mem(&d, rb_mem, 0, rb_size);
        MlnObjectGroup bog = make_barrier_og(&d, img, MLN_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                             MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                             MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                             MLN_ACCESS_TRANSFER_READ_BIT);
        MlnBufferImageCopyRegion reg{};
        reg.bufferOrigin = 0;
        reg.bufferRowLength = W;
        reg.bufferImageHeight = H;
        reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageSize.width = W;
        reg.imageSize.height = H;
        reg.imageSize.depth = 1;
        MlnCopyImageToBufferDescriptor cib{};
        cib.srcImageResource = img;
        cib.dstBufferResource = rb;
        cib.regionCount = 1;
        cib.regions = &reg;
        MlnTransferCommandDescriptor tcmd{};
        tcmd.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER;
        tcmd.data.copyImageToBufferDesc = &cib;
        MlnTransferObjectGroupDescriptor tod{};
        tod.commandCount = 1;
        tod.commands = &tcmd;
        MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d.dev, &tod);
        if (!bog || !tog) goto done;
        MlnObjectGroup rogs[2] = {bog, tog};
        int sr = submit_objects(&d, rogs, 2, true, 13);
        g_api.DestroyObjectGroup(d.dev, tog);
        g_api.DestroyObjectGroup(d.dev, bog);
        if (!sr) goto done;
        const unsigned char *px = (const unsigned char *)rb_map;
        uint32_t nonblack = 0;
        uint32_t hash = 2166136261u;
        for (MlnDeviceSize i = 0; i < rb_size; i++) {
            if (px[i]) nonblack++;
            hash = (hash ^ px[i]) * 16777619u;
        }
        const unsigned char *c = px + ((H / 2) * W + (W / 2)) * 4;
        const unsigned char *corner = px;
        dlog("readback center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u) nonblack=%u/%llu hash=%08x", c[0], c[1], c[2],
             c[3], corner[0], corner[1], corner[2], corner[3], nonblack, (unsigned long long)rb_size, hash);
        int color_ok = c[0] >= 95 && c[0] <= 110 && c[1] >= 45 && c[1] <= 58 && c[2] >= 20 && c[2] <= 33 &&
                       c[3] >= 250;
        int clear_ok = corner[0] >= 8 && corner[0] <= 18 && corner[1] >= 20 && corner[1] <= 32 &&
                       corner[2] >= 32 && corner[2] <= 44;
        ok = color_ok && clear_ok;
        const char *path = getenv("LARECOMP_MLN_DUMP_PATH");
        if (!path || !*path) path = "/data/storage/el2/base/haps/entry/files/mln_direct_ubotex.ppm";
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", W, H);
            for (uint32_t i = 0; i < W * H; i++) {
                fputc(px[i * 4 + 0], f);
                fputc(px[i * 4 + 1], f);
                fputc(px[i * 4 + 2], f);
            }
            fclose(f);
            dlog("dump %s", path);
        }
        dlog("smoke %s (color_ok=%d clear_ok=%d)", ok ? "PASS" : "FAIL", color_ok, clear_ok);
    }

done:
    if (g_api.QueueWaitIdle && d.queue) g_api.QueueWaitIdle(d.queue);
    if (gog) g_api.DestroyObjectGroup(d.dev, gog);
    if (prog) g_api.DestroyProgram(d.dev, prog);
    if (bs) g_api.DestroyBindingSet(d.dev, bs);
    if (layout) g_api.DestroyBindingLayout(d.dev, layout);
    if (sampler) g_api.DestroySampler(d.dev, sampler);
    if (tile_view) g_api.DestroyResourceView(d.dev, tile_view);
    if (img_view) g_api.DestroyResourceView(d.dev, img_view);
    if (rt) g_api.DestroyRenderTarget(d.dev, rt);
    if (pi) g_api.DestroyProgramInterface(d.dev, pi);
    if (rb) g_api.DestroyResource(d.dev, rb);
    if (tex_buf) g_api.DestroyResource(d.dev, tex_buf);
    if (ubo) g_api.DestroyResource(d.dev, ubo);
    if (vb) g_api.DestroyResource(d.dev, vb);
    if (tile_img) g_api.DestroyResource(d.dev, tile_img);
    if (img) g_api.DestroyResource(d.dev, img);
    if (rb_mem) g_api.FreeMemory(d.dev, rb_mem);
    if (tex_buf_mem) g_api.FreeMemory(d.dev, tex_buf_mem);
    if (ubo_mem) g_api.FreeMemory(d.dev, ubo_mem);
    if (vb_mem) g_api.FreeMemory(d.dev, vb_mem);
    if (tile_mem) g_api.FreeMemory(d.dev, tile_mem);
    if (img_mem) g_api.FreeMemory(d.dev, img_mem);
    destroy_ctx(&d);
    return ok ? 0 : -1;
}

}  // namespace

extern "C" int mlnDirectValidatePair(const MlnShaderPair *p, const uint32_t *vs_spv, uint32_t vs_n,
                                      const uint32_t *fs_spv, uint32_t fs_n) {
    static D vctx{};
    static int vctx_ok = 0, vctx_tried = 0;
    static uint32_t tried = 0, passed = 0, failed = 0, max_try = 0;
    if (!max_try) {
        const char *me = getenv("LARECOMP_MLN_DIRECT_VALIDATE_MAX");
        max_try = (me && *me) ? (uint32_t)atoi(me) : 8;
        if (!max_try) max_try = 8;
        dlog("validate: enabled, max=%u pairs", max_try);
    }
    if (tried >= max_try) return 0;
    if (!vctx_tried) {
        vctx_tried = 1;
        vctx_ok = create_ctx(&vctx);
        if (!vctx_ok) dlog("validate: ctx create failed");
    }
    if (!vctx_ok) return -1;
    tried++;
    uint32_t maxset = 0;
    for (uint32_t s = 0; s < 4; s++) if (p->desc_cnt[s]) maxset = s;
    uint32_t nlayouts = maxset + 1;
    MlnBindingLayout layouts[4]{};
    MlnBindingSlot *slot_store[4]{};
    MlnBindingSlotFlags *flag_store[4]{};
    for (uint32_t s = 0; s < nlayouts; s++) {
        uint32_t cnt = p->desc_cnt[s];
        if (cnt) {
            slot_store[s] = (MlnBindingSlot *)calloc(cnt, sizeof(MlnBindingSlot));
            flag_store[s] = (MlnBindingSlotFlags *)calloc(cnt, sizeof(MlnBindingSlotFlags));
            for (uint32_t i = 0; i < cnt; i++) {
                const MlnShaderBind *b = &p->desc_b[p->desc_off[s] + i];
                MlnBindingSlot *sl = &slot_store[s][i];
                sl->slot = b->binding;
                sl->type = (MlnBindingType)b->type;
                sl->slotCount = 1;
                uint32_t stg = 0;
                for (int k = 0; k < p->vs_nbinds; k++)
                    if (p->vs_binds[k].set == b->set && p->vs_binds[k].binding == b->binding)
                        stg |= MLN_SHADER_STAGE_VERTEX_BIT;
                for (int k = 0; k < p->fs_nbinds; k++)
                    if (p->fs_binds[k].set == b->set && p->fs_binds[k].binding == b->binding)
                        stg |= MLN_SHADER_STAGE_FRAGMENT_BIT;
                sl->stageFlags = stg ? stg : (MLN_SHADER_STAGE_VERTEX_BIT | MLN_SHADER_STAGE_FRAGMENT_BIT);
            }
        }
        MlnBindingLayoutDescriptor bld{};
        bld.bindingCount = cnt;
        bld.bindings = cnt ? slot_store[s] : nullptr;
        bld.bindingFlags = cnt ? flag_store[s] : nullptr;
        layouts[s] = g_api.CreateBindingLayout(vctx.dev, &bld);
    }
    MlnProgramInterfaceDescriptor pid{};
    pid.bindingLayoutCount = nlayouts;
    pid.bindingLayouts = layouts;
    MlnProgramInterface pi = g_api.CreateProgramInterface(vctx.dev, &pid);
    MlnProgram prog = nullptr;
    if (pi) {
        MlnShaderDescriptor sds[2]{};
        MlnShaderStageState stages[2]{};
        sds[0].sourceSize = (size_t)vs_n * 4u;
        sds[0].source = vs_spv;
        sds[1].sourceSize = (size_t)fs_n * 4u;
        sds[1].source = fs_spv;
        stages[0].stage = MLN_SHADER_STAGE_VERTEX_BIT;
        stages[0].shaderDescriptor = &sds[0];
        stages[0].name = "main";
        stages[1].stage = MLN_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].shaderDescriptor = &sds[1];
        stages[1].name = "main";
        MlnVertexInputBindingState vib{};
        MlnVertexInputAttributeState via[16]{};
        uint32_t nattr = 0;
        for (uint32_t i = 0; i < 16 && nattr < 16; i++) {
            if (!(p->vs_attr_mask & (1u << i))) continue;
            uint32_t kind = (uint32_t)((p->flags >> (8 + 2 * i)) & 3);
            MlnFormat fmt = kind == 1 ? MLN_FORMAT_R32G32B32A32_SINT
                                      : kind == 2 ? MLN_FORMAT_R32G32B32A32_UINT
                                                  : MLN_FORMAT_R32G32B32A32_SFLOAT;
            via[nattr].location = i;
            via[nattr].binding = 0;
            via[nattr].format = fmt;
            via[nattr].offset = nattr * 16;
            nattr++;
        }
        vib.binding = 0;
        vib.stride = nattr ? nattr * 16 : 16;
        vib.inputRate = MLN_VERTEX_INPUT_RATE_VERTEX;
        MlnVertexInputState vis{};
        vis.vertexBindingStateCount = nattr ? 1 : 0;
        vis.vertexBindingStates = &vib;
        vis.vertexAttributeStateCount = nattr;
        vis.vertexAttributeStates = via;
        MlnInputAssemblyState ia{};
        ia.topology = MLN_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        MlnViewport vp{};
        vp.width = 1920.0f;
        vp.height = 1080.0f;
        vp.maxDepth = 1.0f;
        MlnRect2D sc{};
        sc.size.width = 1920;
        sc.size.height = 1080;
        MlnViewportState vps{};
        vps.viewportCount = 1;
        vps.viewports = &vp;
        vps.scissorCount = 1;
        vps.scissors = &sc;
        MlnRasterizationState rs{};
        rs.polygonMode = MLN_POLYGON_MODE_FILL;
        rs.cullMode = MLN_CULL_MODE_NONE_BIT;
        rs.frontFace = MLN_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        rs.depthClampEnable = MLN_FALSE;
        rs.depthClipEnable = MLN_TRUE;
        rs.depthBiasEnable = MLN_FALSE;
        MlnMultisampleState ms{};
        ms.rasterizationSamples = MLN_SAMPLE_COUNT_1_BIT;
        ms.alphaToCoverageEnable = MLN_FALSE;
        ms.alphaToOneEnable = MLN_FALSE;
        MlnDepthStencilState ds{};
        ds.depthCompareOp = MLN_COMPARE_OP_ALWAYS;
        MlnColorBlendAttachmentState cba{};
        cba.colorWriteMask = MLN_COLOR_COMPONENT_R_BIT | MLN_COLOR_COMPONENT_G_BIT | MLN_COLOR_COMPONENT_B_BIT |
                             MLN_COLOR_COMPONENT_A_BIT;
        cba.blendEnable = MLN_FALSE;
        cba.srcColorBlendFactor = MLN_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = MLN_BLEND_FACTOR_ZERO;
        cba.colorBlendOp = MLN_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = MLN_BLEND_FACTOR_ONE;
        cba.dstAlphaBlendFactor = MLN_BLEND_FACTOR_ZERO;
        cba.alphaBlendOp = MLN_BLEND_OP_ADD;
        MlnColorBlendState cb{};
        cb.attachmentCount = 1;
        cb.attachments = &cba;
        MlnFormat color_fmt = MLN_FORMAT_R8G8B8A8_UNORM;
        MlnRenderingState rstate{};
        rstate.colorAttachmentCount = 1;
        rstate.colorAttachmentFormats = &color_fmt;
        rstate.depthAttachmentFormat = MLN_FORMAT_UNDEFINED;
        rstate.stencilAttachmentFormat = MLN_FORMAT_UNDEFINED;
        MlnGraphicsProgramState gps{};
        gps.stageCount = 2;
        gps.stages = stages;
        gps.vertexInputState = &vis;
        gps.inputAssemblyState = &ia;
        gps.viewportState = &vps;
        gps.rasterizationState = &rs;
        gps.multisampleState = &ms;
        gps.depthStencilState = &ds;
        gps.colorBlendState = &cb;
        gps.renderState = &rstate;
        gps.programInterface = pi;
        prog = g_api.CreateGraphicsProgram(vctx.dev, vctx.cache, &gps);
    }
    if (prog) passed++; else failed++;
    if (tried <= 16 || !prog)
        dlog("validate #%u %s vs=%llx fs=%llx desc=%u sets=%u attrs=%u", tried, prog ? "OK" : "FAIL",
             (unsigned long long)p->vs_code, (unsigned long long)p->fs_code, p->desc_n, nlayouts,
             (unsigned)__builtin_popcount(p->vs_attr_mask));
    if (prog) g_api.DestroyProgram(vctx.dev, prog);
    if (pi) g_api.DestroyProgramInterface(vctx.dev, pi);
    for (uint32_t s = 0; s < nlayouts; s++) if (layouts[s]) g_api.DestroyBindingLayout(vctx.dev, layouts[s]);
    for (uint32_t s = 0; s < nlayouts; s++) {
        free(slot_store[s]);
        free(flag_store[s]);
    }
    if (tried >= max_try || (tried % 16 == 0)) dlog("validate summary: tried=%u ok=%u fail=%u", tried, passed, failed);
    if (tried >= max_try && vctx_ok) {
        destroy_ctx(&vctx);
        vctx_ok = 0;
        dlog("validate: done, ctx released");
    }
    return prog ? 0 : -1;
}

extern "C" int mlnDirectSmokeTest(void) {
    int rc = run_smoke();
    dlog("smoke rc=%d", rc);
    return rc;
}

// ====================================================================================================================
// b478: direct-shadow real-game path.  A second MlnLowerer is fed the same finalized MLN command buffer as the Vulkan
// lowering; on one selected frame its hooks build native Maleoon resources/objects for each draw and render the scopes
// offscreen.  Static game textures fall back to a white texel until the real texture upload path is wired; render
// targets produced earlier in the frame are reused as sampled images so post chains see real intermediate pixels.
// ====================================================================================================================
extern "C" {
uint32_t vk_format(uint32_t nvn_fmt);
uint32_t vk_mln_vertex_format(uint32_t fmt);
int mlnShimWindowOrigin(void);
int mlnShimDepthMode(void);
// upstream/runtime/nvn/tegra.h ABI (same fields; renamed locally to avoid any SDK collision)
typedef struct TFormatInfo { uint8_t bpb, bw, bh, kind; const char *name; } TFormatInfo;
typedef struct TTexLayout {
    uint32_t width, height, depth, layers, levels;
    const TFormatInfo *fmt;
    uint32_t block_height_log2, block_depth_log2;
} TTexLayout;
typedef struct TLevelLayout {
    uint64_t offset;
    uint32_t w, h, d, wb, hb, block_height_log2, block_depth_log2;
} TLevelLayout;
const TFormatInfo *nvn_format_info(uint32_t nvn_format);
void tegra_layout_init(TTexLayout *t);
TLevelLayout tegra_level(const TTexLayout *t, uint32_t level);
uint64_t tegra_layer_size(const TTexLayout *t);
void tegra_deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                     uint32_t block_height_log2, uint32_t block_depth_log2);
}

namespace {

#define DD_MAX_COLOR 8
#define DD_MAX_BUFS 4096
#define DD_MAX_IMGS 2048
#define DD_MAX_PIPES 8192   // b524: was 1024; gameplay alone needs >1024 distinct (shader pair, state, formats) pipes
#define DD_PIPE_HT 16384    // b524: open-addressing hash for ds_get_pipe (linear scan over 1024 pipes was 11ms/frame)
#define DD_SCOPE_OGS 4096
// project MLN object-model limits (mirrored from mln_obj.h; that header conflicts with the driver SDK)
#define MLN_MAX_VERTEX_ATTRIBS 32
#define MLN_MAX_VERTEX_STREAMS 17
#define MLN_MAX_SHADER_STAGES 6
#define MLN_MAX_COLOR_ATTACH 8

struct DBuf {
    uint64_t addr;
    uint32_t size;
    MlnResource res;
    MlnDeviceMemory mem;
    void *map;
};

#define DS_IMG_MAX_LEVELS 16
#define DS_IMG_MAX_LAYERS 32  // b658: was 16 -> the 32-deep R8 3D volume (D59, 32x32x32) was truncated to 16 slices
struct DImg {
    void *key;
    MlnResource img;
    MlnDeviceMemory mem;
    MlnResourceView view;
    MlnResourceView view_arr;  // b481: 2D_ARRAY view for a sampler2DArray (created on demand)
    MlnResourceView view_mips;  // b587: 2D view covering every mip level, used when sampling a mip-chain RT (D207 bloom pyramid)
    MlnResourceView view_cube;  // b607: CUBE view (all 6 faces + all mips) for a samplerCube over a 6-layer RT / sky cubemap
    MlnResourceView view_cubearr;  // b712: CUBE_ARRAY view (all faces + all mips) for a samplerCubeArray binding
    uint8_t cube_ok;            // b607: image was created CUBE_COMPATIBLE (6-layer cubemap)
    uint32_t w, h;
    MlnFormat fmt;
    uint64_t data_addr, data_size;
    uint8_t is_depth, is_rt, dumped;
    uint8_t rt_noted;         // b509: one-time RT inventory log
    void *barrier_og;         // b509: cached transfer barrier OG (colour attachment write -> shader read)
    // b548: mip-chain render targets.  The image is created with `levels` mips (matching MlnTexture.levels) and a
    // per-level slice view (baseMipLevel=lv, levelCount=1) is created on demand when a pass targets a mip view.
    uint32_t levels;
    // b576: array textures (e.g. the 1024x1024x8 R16 terrain heightmap).  The image is created with `layers` array
    // layers (matching MlnTexture.layers); a pass targeting a layer view renders through a (lv, ly) slice view.
    uint32_t layers;
    uint8_t is3d;              // b654: 3D image (NVN target 2 RT: the 8x8x8 pause-menu colour LUT baked as 8 slices in one MRT pass)
    uint32_t d3;               // b654: depth (slices) of a 3D image, 1 otherwise
    MlnImageAspectFlags aspect;
    MlnResourceView view_lv[DS_IMG_MAX_LEVELS];
    MlnResourceView view_slice[DS_IMG_MAX_LEVELS][DS_IMG_MAX_LAYERS];
    // b655: render-target view with a format that overrides the image's own format (NVN "sRGB twin" view, setmask&4):
    // the display target (nvn 0x25 RGBA8) is drawn through its 0x37 R8G8B8A8_SRGB view (mln_vk.c b108), so the HW
    // gamma-encodes on store.  Without it the direct backend stored linear values in UNORM8 (only ~24 codes for the
    // whole dark range) and gamma-encoded those bytes on the CPU at present -> banding on the HDR (PQ) output.
    MlnResourceView view_alt;
    uint32_t view_alt_fmt, view_alt_lv, view_alt_ly;
    uint8_t srgb_rt;            // b655: written through an sRGB view -> the stored bytes are already gamma-encoded
    uint32_t wr_frame;          // b741: guest frame id (g_ds.cur_frame) of the last scope that rendered into this RT
};

// uploaded static game texture (b478): keyed by MLN texture object pointer
struct DTex {
    void *key;
    MlnResource img;
    MlnDeviceMemory mem;
    MlnResourceView view;
    MlnResourceView view_arr;  // b481: 2D_ARRAY view (layer-1 texture sampled through sampler2DArray)
    uint32_t w, h, d;          // b614: d = depth of a 3D guest texture (target 2), 1 otherwise
    uint32_t levels;           // b620: mip levels actually uploaded (1 = level 0 only)
    MlnFormat fmt;
    uint32_t tformat;
    struct { uint32_t sig; MlnResourceView view; } swzv[8];
    uint32_t nswzv;
    uint8_t swzbaked;  // single-channel source expanded to RGBA8 on upload with NVN swizzle baked in
    uint64_t hash;     // b491: content hash of the uploaded tight image (dynamic refresh)
    uint8_t dyn;       // b491: CPU-written linear texture (flags 0x10): re-check guest content on every bind
    uint32_t wgen;     // b512: OS page-write-tracking generation (vk_pages_changed) for the source storage
    uint64_t track_addr, track_len;
    uint32_t last_chk_frame;  // b512: dedupe fallback when page tracking is unavailable (once per frame)
};

struct DPipe {
    const MlnShaderPair *sp;
    uint64_t khash;
    MlnProgram prog;
    MlnProgramInterface pi;
    MlnBindingLayout layouts[4];
    uint32_t nlayouts;
    MlnBindingSlot slots[4][64];
    MlnBindingSlotFlags flags[4][64];
    uint8_t failed;
    uint8_t vs_texsz_fix;  // b619: pair's vertex SPIR-V reads textureSize() from the DsTexSz table (binding 100)
    uint8_t fs_texsz_fix;  // b663: pair's fragment SPIR-V reads textureSize() from the DsTexSzF table (binding 228)
};

struct DScope {
    void *color[DD_MAX_COLOR];
    uint32_t ncolor;
    void *depth;
    MlnFormat cf[DD_MAX_COLOR];
    MlnFormat df;
    uint32_t w, h;
    uint32_t color_lv[DD_MAX_COLOR];  // b548: mip level of the attachment view (0 = base)
    uint32_t depth_lv;
    uint32_t color_ly[DD_MAX_COLOR];  // b576: array layer of the attachment view (0 = base)
    uint32_t depth_ly;
    uint8_t color_clear[DD_MAX_COLOR];
    float clear_color[DD_MAX_COLOR][4];
    uint8_t depth_clear;
    float clear_depth;
    uint32_t clear_stencil;
    uint8_t has_draw;
    MlnObjectGroup ogs[DD_SCOPE_OGS];
    uint32_t nogs;
    // b711: cubemap-target scope bookkeeping (CUBELOG): which image / level / layer the scope draws into
    int8_t cube_flag;
    int16_t cube_d;
    uint16_t cube_lv, cube_ly;
};

// persistent per-draw command/resource descriptors (kept alive until frame end so driver-side references stay valid)
struct DCmdKeep {
    MlnResourceBindingSets rbs;
    MlnResourceSetDescriptor rsd;
    MlnResourceProgramConstants rpc;
    MlnResourceVertexBuffers rv;
    MlnResourceIndexBuffer rib;
    MlnBindingSet sets[4];
    const void *setlay[4];  // b643: layout pointer each set was created from (binding-set pool key)
    MlnResource vbres[DS_SHADOW_VBS];
    MlnDeviceSize vboff[DS_SHADOW_VBS], vbsz[DS_SHADOW_VBS], vbstr[DS_SHADOW_VBS];
    MlnGraphicsCommand gcmd;
    MlnDrawCommand dc;
    MlnDrawIndexedCommand dic;
    MlnGraphicsCommandDescriptor ccd;
    MlnStateSetDescriptor ss;
    MlnViewport vp;
    MlnViewportDynamicState vpd;
    MlnRect2D scr;
    MlnScissorDynamicState scd;
    MlnDepthBiasDynamicState dbd;
};

struct DShadowGlobal {
    D ctx;
    int ctx_ok, ctx_tried;
    MlnSampler sampler;
    MlnResource white_img;
    MlnDeviceMemory white_mem;
    MlnResourceView white_view;
    MlnResource probe_img;      // LARECOMP_MLN_DIRECT_PROBETEX: solid-colour 64x64 UNORM/SRGB test image
    MlnDeviceMemory probe_mem;
    MlnResourceView probe_view;
    MlnResource dummy_buf;
    MlnDeviceMemory dummy_mem;
    void *dummy_map;
    DBuf *bufs;
    uint32_t nbufs, capbufs;
    DImg *imgs;
    uint32_t nimgs, capimgs;
    DTex *texs;
    uint32_t ntexs, captexs;
    uint32_t stat_tex_up, stat_tex_skip;
    DPipe **pipes;
    uint32_t npipes, cappipes;
    DScope sc;
    int sc_open;
    uint32_t pass_id;
    int enabled, active;
    uint32_t target_frame, cur_frame;
    uint32_t frames_done;
    uint32_t stat_draws, stat_draws_ok, stat_scopes, stat_scopes_sub, stat_clears, stat_nodraw_clear;
    uint32_t stat_prog_ok, stat_prog_fail, stat_buf_new, stat_img_new, stat_bind_err, stat_miss_vb, stat_miss_tex;
    uint32_t stat_bad_rt, stat_sub_fail, stat_unsupported;
    DCmdKeep *keeps;
    uint32_t nkeeps, capkeeps;
    DBuf rscale;
    int rscale_ok;
    struct DTmpBuf { MlnResource res; MlnDeviceMemory mem; void *map; uint32_t size; } *tmps;
    uint32_t ntmps, captmps;
    const void *pair960;   // b543: shader pair of the last 960x540 ncol=1 draw (PAIR480 experiment)
    uint8_t pair480_log;
};

static DShadowGlobal g_ds;
static int g_ds_cap_draw_n;  // b498: draws issued within the currently captured frame (PEEK selector)
// b505: LARECOMP_MLN_DIRECT_ALWAYS=1 makes the shadow execute every frame (persistent RT state across frames,
// like a real backend); the trigger file then only selects which frame gets dumped.
static int g_ds_capture_now = 0;
static int g_ds_captured = 0;
static int g_ds_always = -1;
// b508: LARECOMP_MLN_DIRECT_ADAPTIVE=1: wake the shadow for frames where a render-target identity is seen for
// the first time (+ a short keep-alive window), so cross-frame RT contents get produced like a real backend.
static int g_ds_adaptive = -1;
static int g_ds_keep = 8;
static uint32_t g_ds_keepalive_until = 0;
static int g_trace_tex = 0;
// dprobe (b478): replay the first working 1280x720 draw as a synthetic pass with its texture binding swapped to an
// RT view (mode 1) or left as-is (mode 2, control) to isolate RT-sampling failures.
static MlnResourceView g_tex_override = nullptr;
static int g_test_saved = 0;
static DShadowState g_test_st;
static DPipe *g_test_pipe = nullptr;
static uint32_t g_test_keep_idx = 0;
static DImg *g_test_src = nullptr;
static int g_dprobe_mode = -2;

static int ds_simple_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SIMPLE"); v = (e && *e && atoi(e)) ? 1 : 0; }
    return v;
}
static int ds_posvp_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_POSVP"); v = (e && *e && atoi(e)) ? 1 : 0; }
    return v;
}
static int ds_noblend_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_NOBLEND"); v = (e && *e && atoi(e)) ? 1 : 0; }
    return v;
}
static int ds_copyblend_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_COPYBLEND"); v = (e && *e && atoi(e)) ? 1 : 0; }
    return v;
}
// LARECOMP_MLN_DIRECT_PROBETEX bitmask: swap sampled images for the 64x64 solid-colour test image (A/B test):
//   bit0(1): guest textures (src=guest) -> probe   bit1(2): RT textures (src=rt) -> probe
//   bit2(4): probe image uses R8G8B8A8_SRGB (else UNORM)
static int ds_probetex_mode(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_PROBETEX"); v = (e && *e) ? atoi(e) : 0; }
    return v;
}

// ---- b509 direct-v2: frame-transient buffer arena ----
// The shadow used to CreateBufferResource + AllocateMemory + MapMemory per UBO/VB/IB snapshot (thousands of driver
// allocations per frame).  Now every snapshot is a bump slice of a persistent host-visible chunk; the binding / VB /
// IB descriptors carry the slice offset.  Chunks are reset at the end of each submitted frame (after the wait).
#define DS_ARENA_ALIGN 256u
#define DS_ARENA_CHUNK_MAX 16
#define DS_PIP_SLOTS 2  // b731: frame-pipeline depth (frames in flight on the GPU: one arena / keep-list / readback buffer per slot)
struct DArenaChunk {
    MlnResource res;
    MlnDeviceMemory mem;
    uint8_t *map;
    uint32_t cap, used;
};
struct DArena {
    DArenaChunk ch[DS_ARENA_CHUNK_MAX];
    uint32_t n;
    uint32_t cur;
    uint64_t total_cap;
};
// b731: the arena used to be reset right after the frame wait.  With the async frame pipeline the GPU still reads
// frame f's snapshots while frame f+1 is lowered, so each pipeline slot owns its own arena (reset when the slot is
// retired, two frames later).
static DArena g_arena[DS_PIP_SLOTS];
static int g_arena_slot;
static inline DArena *ar_cur(void) { return &g_arena[g_arena_slot & (DS_PIP_SLOTS - 1)]; }

static uint64_t ds_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static MlnResource ds_arena_new_chunk(uint32_t min_size) {
    DArena *ar = ar_cur();
    if (ar->n >= DS_ARENA_CHUNK_MAX) return nullptr;
    uint32_t cap = 16u << 20;
    while (cap < min_size) cap <<= 1;
    D *d = &g_ds.ctx;
    MlnBufferDescriptor bd{};
    bd.size = cap;
    bd.usage = MLN_BUFFER_USAGE_UNIFORM_BUFFER_BIT | MLN_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               MLN_BUFFER_USAGE_VERTEX_BUFFER_BIT | MLN_BUFFER_USAGE_INDEX_BUFFER_BIT |
               MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
    MlnResource res = g_api.CreateBufferResource(d->dev, &bd);
    if (!res) return nullptr;
    MlnDeviceMemory mem = alloc_resource_mem(d, res, true, nullptr);
    if (!mem) { g_api.DestroyResource(d->dev, res); return nullptr; }
    void *map = nullptr;
    MlnMemoryMapDescriptor mm{};
    mm.memory = mem; mm.offset = 0; mm.size = cap;
    g_api.MapMemory(d->dev, &mm, &map);
    if (!map) { g_api.FreeMemory(d->dev, mem); g_api.DestroyResource(d->dev, res); return nullptr; }
    DArenaChunk *c = &ar->ch[ar->n++];
    c->res = res; c->mem = mem; c->map = (uint8_t *)map; c->cap = cap; c->used = 0;
    ar->total_cap += cap;
    dlog("shadow: arena chunk#%u cap=%uMB res=%p total=%lluMB", ar->n, cap >> 20, (void *)res,
         (unsigned long long)(ar->total_cap >> 20));
    return res;
}

// returns the offset of a `size`-byte slice inside *out_res, or UINT64_MAX when out of memory
static uint64_t ds_arena_alloc(uint32_t size, MlnResource *out_res) {
    if (!size) size = 16;
    if (size > (1u << 30)) return UINT64_MAX;
    size = (size + DS_ARENA_ALIGN - 1) & ~(DS_ARENA_ALIGN - 1);
    DArena *ar = ar_cur();
    for (uint32_t i = ar->cur; i < ar->n; i++) {
        DArenaChunk *c = &ar->ch[i];
        if (c->cap - c->used >= size) {
            ar->cur = i;
            uint64_t off = c->used;
            c->used += size;
            *out_res = c->res;
            return off;
        }
    }
    MlnResource r = ds_arena_new_chunk(size);
    if (!r) return UINT64_MAX;
    ar->cur = ar->n - 1;
    DArenaChunk *c = &ar->ch[ar->n - 1];
    uint64_t off = c->used;
    c->used += size;
    *out_res = r;
    return off;
}

static uint8_t *ds_arena_ptr(MlnResource res, uint64_t off) {
    for (int s = 0; s < DS_PIP_SLOTS; s++) {
        DArena *ar = &g_arena[s];
        for (uint32_t i = 0; i < ar->n; i++)
            if (ar->ch[i].res == res && off < ar->ch[i].cap) return ar->ch[i].map + off;
    }
    return nullptr;
}

static void ds_arena_reset(void) {
    DArena *ar = ar_cur();
    for (uint32_t i = 0; i < ar->n; i++) ar->ch[i].used = 0;
    ar->cur = 0;
}

static void ds_arena_flush(void) {
    D *d = &g_ds.ctx;
    DArena *ar = ar_cur();
    for (uint32_t i = 0; i < ar->n; i++) {
        if (!ar->ch[i].used) continue;
        uint64_t sz = ((uint64_t)ar->ch[i].used + 255u) & ~255ull;
        if (sz > ar->ch[i].cap) sz = ar->ch[i].cap;
        flush_mem(d, ar->ch[i].mem, 0, sz);
    }
}

// ---- b509 direct-v2: per-frame pass batching (one SchedulingGraph per nvnQueueSubmitCommands frame) ----
// Every render scope becomes a graphics DataGraph pass node; its colour-attachment barrier becomes a transfer pass
// node right after it.  All passes of a frame go into ONE QueueSubmit (+ one QueueWaitIdle at the end) instead of a
// submit+wait per scope.
struct DPass {
    MlnDataGraph dg;          // graphics DG (render pass) or transfer DG (barrier pass)
    uint64_t pass_id;
    MlnRenderTarget rt;       // render pass only: cached render target (NOT destroyed here)
    MlnObjectGroup *ogs;      // render pass: OGs owned by this pass (destroyed after the frame wait, unless cached)
    uint32_t nogs;
    uint8_t owns_ogs;         // 1 = destroy ogs[] after submit (0: objects are persistent / cached)
    uint8_t is_barrier;
};
#define DS_MAX_PASSES 2048
static DPass g_passes[DS_MAX_PASSES];
static uint32_t g_npasses;
static uint32_t g_ds_epoch_frame;   // frame number of the current multi-cb frame epoch
static int g_ds_epoch_valid;
static uint8_t g_ds_batch = 0;      // b646: 0 = per-scope submit default (LARECOMP_MLN_DIRECT_BATCH=1: batch all passes into one SG)
static uint8_t g_ds_batch_init;
static uint64_t g_ds_t_submit_ns, g_ds_t_scope_ns, g_ds_t_draw_ns, g_ds_t_pipe_ns, g_ds_t_gmem_ns, g_ds_t_bs_ns;
static uint64_t g_ds_t_bsfill_ns, g_ds_t_bsupd_ns;
static uint64_t g_ds_t_bscrt_ns;  // b642: old-path CreateBindingSet time (split from bs)
static uint64_t g_ds_t_dsog_ns, g_ds_t_dsbs_ns, g_ds_t_dsdg_ns;  // b642: split of the frame-end destroy time (og / binding sets / data graphs)
static uint64_t g_ds_t_sg_ns, g_ds_t_qs_ns, g_ds_t_wt_ns, g_ds_t_ds_ns;
static uint64_t g_ds_t_snap_ns, g_ds_t_keep_ns, g_ds_t_og_ns, g_ds_t_upd_ns, g_ds_snap_bytes;
static uint64_t g_ds_t_texup_ns;  // b715: deferred texture-upload flush time (batched transfer graph submit+wait)
static uint32_t g_ds_texflush_n, g_ds_texflushed_n;
static uint32_t g_ds_snap_n, g_ds_og_n;
static uint32_t g_ds_frames_sub;
static uint32_t g_ds_frames_ps;  // b720: frame count for the per-scope submit path (g_ds_frames_sub only counts batched frames)
static uint64_t g_ds_dynchk_bytes, g_ds_t_dynchk_ns;
static uint32_t g_ds_dynchk_n;

static DCmdKeep *ds_new_keep(void) {
    if (g_ds.nkeeps == g_ds.capkeeps) {
        uint32_t nc = g_ds.capkeeps ? g_ds.capkeeps * 2 : 256;
        DCmdKeep *nk = (DCmdKeep *)realloc(g_ds.keeps, (size_t)nc * sizeof(DCmdKeep));
        if (!nk) return nullptr;
        g_ds.keeps = nk; g_ds.capkeeps = nc;
    }
    DCmdKeep *kp = &g_ds.keeps[g_ds.nkeeps++];
    memset(kp, 0, sizeof *kp);
    return kp;
}

static MlnShaderPair g_dummy_pair;

// b680: mode gate from mln_backend.c (mln.h defines MLN_MODE_*; not included here because the vendor maleoon.h owns
// the Mln* typedefs).
extern "C" int mln_gfx_mode_direct(void);

static int d_shadow_env_on(void) {
    // b680: the direct Maleoon renderer exists only in mln mode (LARECOMP_MLN_IMPL=direct).  The vulkan backend runs no
    // Maleoon/direct code at all: LARECOMP_MLN_DIRECT_SHADOW no longer turns it on there.
    return mln_gfx_mode_direct();
}

// b541: direct present: in mln mode the screen shows the MLN direct renderer's image of the presented window texture;
// the Vulkan lowering (if not disabled by LARECOMP_MLN_VK_SHADOW) is the shadow frame.  LARECOMP_MLN_DIRECT_PRESENT=0
// turns the direct image off (back to: Vulkan lowering on screen).  Other modes never present the direct renderer.
// b680: mln mode only.
static int ds_present_env(void) {
    static int v = -1;
    if (v < 0) {
        if (!mln_gfx_mode_direct()) v = 0;
        else {
            const char *e = getenv("LARECOMP_MLN_DIRECT_PRESENT");
            v = (e && *e) ? (atoi(e) != 0) : 1;
        }
    }
    return v;
}

static void ds_log_once(const char *tag, const char *msg, uint32_t cap) {
    static uint32_t n;
    if (n++ < cap) dlog("%s: %s", tag, msg);
}

static MlnFormat ds_vkfmt(uint32_t nvn_fmt) {
    uint32_t vf = vk_format(nvn_fmt);
    return (MlnFormat)vf;
}

// NVN -> Mln/Vk enums (same numeric values as Vulkan)
static MlnCompareOp ds_compare(uint8_t f) {
    switch (f) {
        case 1: return MLN_COMPARE_OP_NEVER;
        case 2: return MLN_COMPARE_OP_LESS;
        case 3: return MLN_COMPARE_OP_EQUAL;
        case 4: return MLN_COMPARE_OP_LESS_OR_EQUAL;
        case 5: return MLN_COMPARE_OP_GREATER;
        case 6: return MLN_COMPARE_OP_NOT_EQUAL;
        case 7: return MLN_COMPARE_OP_GREATER_OR_EQUAL;
        default: return MLN_COMPARE_OP_ALWAYS;
    }
}
static MlnBlendFactor ds_blend_factor(uint8_t f) {
    switch (f) {
        case 1: return MLN_BLEND_FACTOR_ZERO;
        case 2: return MLN_BLEND_FACTOR_ONE;
        case 3: return MLN_BLEND_FACTOR_SRC_COLOR;
        case 4: return MLN_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5: return MLN_BLEND_FACTOR_SRC_ALPHA;
        case 6: return MLN_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7: return MLN_BLEND_FACTOR_DST_ALPHA;
        case 8: return MLN_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9: return MLN_BLEND_FACTOR_DST_COLOR;
        case 10: return MLN_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 11: return MLN_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x10: return MLN_BLEND_FACTOR_SRC1_COLOR;
        case 0x11: return MLN_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case 0x12: return MLN_BLEND_FACTOR_SRC1_ALPHA;
        case 0x13: return MLN_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case 0x61: return MLN_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x62: return MLN_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 0x63: return MLN_BLEND_FACTOR_CONSTANT_ALPHA;
        case 0x64: return MLN_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return MLN_BLEND_FACTOR_ONE;
    }
}
static MlnBlendOp ds_blend_op(uint8_t e) {
    switch (e) {
        case 2: return MLN_BLEND_OP_SUBTRACT;
        case 3: return MLN_BLEND_OP_REVERSE_SUBTRACT;
        case 4: return MLN_BLEND_OP_MIN;
        case 5: return MLN_BLEND_OP_MAX;
        default: return MLN_BLEND_OP_ADD;
    }
}
static MlnStencilOp ds_stencil_op(uint8_t o) {
    switch (o) {
        case 2: return MLN_STENCIL_OP_ZERO;
        case 3: return MLN_STENCIL_OP_REPLACE;
        case 4: return MLN_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 5: return MLN_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 6: return MLN_STENCIL_OP_INVERT;
        case 7: return MLN_STENCIL_OP_INCREMENT_AND_WRAP;
        case 8: return MLN_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return MLN_STENCIL_OP_KEEP;
    }
}
static MlnLogicOp ds_logic_op(uint8_t e) {
    switch (e) {
        case 0: return MLN_LOGIC_OP_CLEAR;
        case 1: return MLN_LOGIC_OP_AND;
        case 2: return MLN_LOGIC_OP_AND_REVERSE;
        case 3: return MLN_LOGIC_OP_COPY;
        case 4: return MLN_LOGIC_OP_AND_INVERTED;
        case 5: return MLN_LOGIC_OP_XOR;
        case 6: return MLN_LOGIC_OP_OR;
        case 7: return MLN_LOGIC_OP_NOR;
        default: return MLN_LOGIC_OP_COPY;
    }
}
static uint32_t ds_attr_kind(uint32_t fmt) {
    switch (fmt) {
        case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20:
        case 0x23: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
        case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21:
        case 0x24: case 0x28: case 0x2D: case 0x30: return 1;
        default: return 0;
    }
}

static MlnResource ds_make_image(uint32_t w, uint32_t h, MlnFormat fmt, uint32_t usage, MlnImageAspectFlags aspect,
                                 MlnDeviceMemory *mem, MlnResourceView *view, uint32_t levels = 1, uint32_t layers = 1,
                                 uint32_t img_flags = 0) {
    D *d = &g_ds.ctx;
    MlnImageDescriptor id{};
    id.flags = img_flags;  // b607: MLN_IMAGE_DESCRIPTOR_CUBE_COMPATIBLE_BIT for cubemap RTs
    id.imageType = MLN_IMAGE_TYPE_2D;
    id.format = fmt;
    id.size.width = w;
    id.size.height = h;
    id.size.depth = 1;
    id.mipLevels = levels ? levels : 1;
    id.arrayLayers = layers ? layers : 1;
    id.samples = MLN_SAMPLE_COUNT_1_BIT;
    id.tiling = MLN_IMAGE_TILING_OPTIMAL;
    id.usage = usage;
    id.initialLayout = MLN_IMAGE_LAYOUT_UNDEFINED;
    MlnResource img = g_api.CreateImageResource(d->dev, &id);
    if (!img) return nullptr;
    *mem = alloc_resource_mem(d, img, false, nullptr);
    if (!*mem) { g_api.DestroyResource(d->dev, img); return nullptr; }
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = fmt;
    ivd.subresourceRange.aspectMask = aspect;
    ivd.subresourceRange.levelCount = 1;
    ivd.subresourceRange.layerCount = 1;
    *view = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!*view) return img;
    return img;
}

// b614: 3D image (MLN_IMAGE_TYPE_3D + 3D view).  Guest 3D textures (NVN target 2) used to be created as 2D
// w x h images holding slice 0 only; the BOTW sky scattering LUT (256x32x16 RGBA16F, sampled through sampler3D
// by the atmosphere LUT generator 3fe42f99) then read garbage and the sky dome LUT D66 came out neutral grey.
static MlnResource ds_make_image3d(uint32_t w, uint32_t h, uint32_t d3, MlnFormat fmt, uint32_t usage,
                                   MlnImageAspectFlags aspect, MlnDeviceMemory *mem, MlnResourceView *view,
                                   uint32_t img_flags = 0, uint32_t levels = 1) {
    D *d = &g_ds.ctx;
    MlnImageDescriptor id{};
    id.flags = img_flags;  // b654: MLN_IMAGE_DESCRIPTOR_2D_ARRAY_COMPATIBLE_BIT for a 3D render target
    id.imageType = MLN_IMAGE_TYPE_3D;
    id.format = fmt;
    id.size.width = w;
    id.size.height = h;
    id.size.depth = d3;
    // b656: a 3D render target can be a mip chain too (the 32x32x16 F32 volume is rendered slice by slice at mip
    // levels 0..N-1).  With mipLevels hard-coded to 1 the slice view for lv>=1 (baseMipLevel=1 on a 1-mip image)
    // was an invalid view and the driver crashed inside QueueSubmit right after `rtslice D59 ... lv=1`.
    // mipLevels must follow the guest texture's level count, like mln_vk.c b153 (ici.mipLevels = e.levels).
    if (levels < 1) levels = 1;
    if (levels > 16) levels = 16;
    id.mipLevels = levels;
    id.arrayLayers = 1;
    id.samples = MLN_SAMPLE_COUNT_1_BIT;
    id.tiling = MLN_IMAGE_TILING_OPTIMAL;
    id.usage = usage;
    id.initialLayout = MLN_IMAGE_LAYOUT_UNDEFINED;
    MlnResource img = g_api.CreateImageResource(d->dev, &id);
    if (!img) return nullptr;
    *mem = alloc_resource_mem(d, img, false, nullptr);
    if (!*mem) { g_api.DestroyResource(d->dev, img); return nullptr; }
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_3D;
    ivd.format = fmt;
    ivd.subresourceRange.aspectMask = aspect;
    ivd.subresourceRange.baseMipLevel = 0;
    ivd.subresourceRange.levelCount = levels;  // base 3D view covers every level (sampler3D with mips), like VK
    ivd.subresourceRange.layerCount = 1;
    *view = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!*view) return img;
    return img;
}

static int ds_upload_image_data(D *d, MlnResource img, uint32_t w, uint32_t h, uint32_t rowbytes, const uint8_t *tight);

static int ds_ensure_ctx(void) {
    if (g_ds.ctx_ok) return 1;
    if (g_ds.ctx_tried) return 0;
    g_ds.ctx_tried = 1;
    if (!create_ctx(&g_ds.ctx)) { dlog("shadow: ctx create failed"); return 0; }
    g_ds.ctx_ok = 1;
    D *d = &g_ds.ctx;
    // default sampler: linear/linear/repeat (most BOTW UI/gameplay textures)
    MlnSamplerDescriptor sd{};
    sd.magFilter = MLN_FILTER_LINEAR;
    sd.minFilter = MLN_FILTER_LINEAR;
    sd.mipmapMode = MLN_SAMPLER_MIPMAP_MODE_LINEAR;
    sd.addressModeU = sd.addressModeV = sd.addressModeW = MLN_SAMPLER_ADDRESS_MODE_REPEAT;
    sd.minLod = 0.0f;
    sd.maxLod = 16.0f;
    g_ds.sampler = g_api.CreateSampler(d->dev, &sd);
    // 1x1 white fallback texture
    g_ds.white_img = ds_make_image(1, 1, MLN_FORMAT_R8G8B8A8_UNORM,
                                   MLN_IMAGE_USAGE_SAMPLED_BIT | MLN_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   MLN_IMAGE_ASPECT_COLOR_BIT, &g_ds.white_mem, &g_ds.white_view);
    MlnResource tb = nullptr; MlnDeviceMemory tmem = nullptr; void *tmap = nullptr; MlnDeviceSize ta = 0;
    tb = make_buffer(d, 4, MLN_BUFFER_USAGE_TRANSFER_SRC_BIT, true, &tmem, &tmap, &ta);
    if (g_ds.white_img && tb && tmap) {
        unsigned char *p = (unsigned char *)tmap;
        p[0] = p[1] = p[2] = p[3] = 0xff;
        flush_mem(d, tmem, 0, 4);
        MlnObjectGroup bog = make_barrier_og(d, g_ds.white_img, MLN_IMAGE_LAYOUT_UNDEFINED,
                                             MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                             MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_ACCESS_MEMORY_WRITE_BIT,
                                             MLN_ACCESS_TRANSFER_WRITE_BIT);
        MlnBufferImageCopyRegion reg{};
        reg.bufferRowLength = 1; reg.bufferImageHeight = 1;
        reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.layerCount = 1;
        reg.imageSize.width = reg.imageSize.height = reg.imageSize.depth = 1;
        MlnCopyBufferToImageDescriptor cbi{};
        cbi.srcBufferResource = tb; cbi.dstImageResource = g_ds.white_img; cbi.regionCount = 1; cbi.regions = &reg;
        MlnTransferCommandDescriptor tc{};
        tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_BUFFER_TO_IMAGE; tc.data.copyBufferToImageDesc = &cbi;
        MlnTransferObjectGroupDescriptor tod{};
        tod.commandCount = 1; tod.commands = &tc;
        MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
        if (bog && tog) {
            MlnObjectGroup ogs[2] = {bog, tog};
            g_ds.pass_id++;
            submit_objects(d, ogs, 2, true, g_ds.pass_id);
        }
        if (tog) g_api.DestroyObjectGroup(d->dev, tog);
        if (bog) g_api.DestroyObjectGroup(d->dev, bog);
        // white fallback must be in SHADER_READ_ONLY_OPTIMAL before any draw samples it
        MlnObjectGroup sbog = make_barrier_og(d, g_ds.white_img, MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                              MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                              MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                              MLN_ACCESS_TRANSFER_WRITE_BIT, MLN_ACCESS_SHADER_READ_BIT);
        if (sbog) {
            g_ds.pass_id++;
            submit_objects(d, &sbog, 1, true, g_ds.pass_id);
            g_api.DestroyObjectGroup(d->dev, sbog);
        }
        g_api.DestroyResource(d->dev, tb);
        g_api.FreeMemory(d->dev, tmem);
    } else {
        dlog("shadow: white fallback init failed img=%p tb=%p", (void *)g_ds.white_img, (void *)tb);
    }
    {   // LARECOMP_MLN_DIRECT_PROBETEX: solid-colour probe image (64x64 RGBA8, UNORM for 1/3, SRGB for 2/4)
        int pm = ds_probetex_mode();
        if (pm) {
            // b494 probes: PROBECLEAR=1 fills the probe through a render-target clear (tests sampling of a
            // render-pass-written image at probe size); PROBESZ=1280 makes the probe 1280x720 uploaded gradient
            int pclear = 0, pbig = 0, pbar = 0;
            { const char *e = getenv("LARECOMP_MLN_DIRECT_PROBECLEAR"); if (e && *e && atoi(e)) pclear = 1; }
            { const char *e = getenv("LARECOMP_MLN_DIRECT_PROBESZ"); if (e && *e && atoi(e) == 1280) pbig = 1; }
            { const char *e = getenv("LARECOMP_MLN_DIRECT_PROBEBAR"); if (e && *e && atoi(e)) pbar = 1; }
            uint32_t pw = pbig ? 1280u : 64u, ph = pbig ? 720u : 64u;
            MlnFormat pf = (pm & 4) ? MLN_FORMAT_R8G8B8A8_SRGB : MLN_FORMAT_R8G8B8A8_UNORM;
            uint32_t pusage = MLN_IMAGE_USAGE_SAMPLED_BIT | MLN_IMAGE_USAGE_TRANSFER_DST_BIT;
            if (pclear) pusage = MLN_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | MLN_IMAGE_USAGE_TRANSFER_SRC_BIT | MLN_IMAGE_USAGE_SAMPLED_BIT;
            g_ds.probe_img = ds_make_image(pw, ph, pf, pusage, MLN_IMAGE_ASPECT_COLOR_BIT, &g_ds.probe_mem, &g_ds.probe_view);
            int pok = 0;
            if (pclear) {
                MlnAttachmentDescriptor att{};
                att.imageResourceView = g_ds.probe_view;
                att.imageLayout = MLN_IMAGE_LAYOUT_GENERAL;
                att.loadOp = MLN_ATTACHMENT_LOAD_OP_CLEAR;
                att.storeOp = MLN_ATTACHMENT_STORE_OP_STORE;
                att.clearValue.color.f[0] = 0.25f; att.clearValue.color.f[1] = 0.5f;
                att.clearValue.color.f[2] = 0.75f; att.clearValue.color.f[3] = 1.0f;
                MlnRenderTargetDescriptor rtd{};
                rtd.renderArea.size.width = pw; rtd.renderArea.size.height = ph; rtd.layerCount = 1;
                rtd.colorCount = 1; rtd.colors = &att;
                MlnRenderTarget prt = g_api.CreateRenderTarget(d->dev, &rtd);
                int okc = 0;
                if (prt) {
                    MlnGraphicsDataGraphDescriptor ggd{};
                    ggd.objectGroupCount = 0; ggd.objectGroups = nullptr; ggd.renderTarget = prt;
                    MlnDataGraph pdg = g_api.CreateGraphicsDataGraph(d->dev, &ggd);
                    if (pdg) {
                        g_ds.pass_id++;
                        MlnPassNodeDescriptor pn{}; pn.passId = g_ds.pass_id;
                        MlnSchedulingGraphDescriptor sgd{}; sgd.passNodeCount = 1; sgd.passNodes = &pn;
                        MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d->dev, &sgd);
                        if (sg) {
                            MlnDataGraphSubmitDescriptor dgs{}; dgs.dataGraph = pdg; dgs.passId = g_ds.pass_id;
                            MlnSchedulingGraphSubmitDescriptor sgs{}; sgs.schedulingGraph = sg;
                            sgs.dataGraphCount = 1; sgs.dataGraphs = &dgs;
                            MlnSubmitDescriptor sd{}; sd.schedulingGraphCount = 1; sd.schedulingGraphs = &sgs;
                            MlnStatus stq = g_api.QueueSubmit(d->queue, &sd);
                            MlnStatus wtq = g_api.QueueWaitIdle(d->queue);
                            okc = (stq == MLN_STATUS_SUCCESS && wtq == MLN_STATUS_SUCCESS);
                            g_api.DestroySchedulingGraph(d->dev, sg);
                        }
                        g_api.DestroyDataGraph(d->dev, pdg);
                    }
                }
                dlog("shadow: probetex clear-src prt=%p ok=%d", (void *)prt, okc);
                if (pbar) {
                    MlnObjectGroup sbog = make_barrier_og(d, g_ds.probe_img, MLN_IMAGE_LAYOUT_GENERAL,
                                                          MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                          MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                                          MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, MLN_ACCESS_SHADER_READ_BIT);
                    if (sbog) { g_ds.pass_id++; submit_objects(d, &sbog, 1, true, g_ds.pass_id); g_api.DestroyObjectGroup(d->dev, sbog); }
                }
                pok = okc;
            } else {
                static uint8_t probe_px[1280 * 720 * 4];
                int pg = 0;
                const char *epg = getenv("LARECOMP_MLN_DIRECT_PROBEGRAD");
                if (epg && *epg && atoi(epg)) pg = 1;
                for (uint32_t y = 0; y < ph; y++)
                    for (uint32_t x = 0; x < pw; x++) {
                        uint8_t *o = &probe_px[(y * pw + x) * 4];
                        if (pg) {
                            o[0] = (uint8_t)(x * 255 / (pw - 1));
                            o[1] = (uint8_t)(y * 255 / (ph - 1));
                            o[2] = 32;
                        } else { o[0] = 255; o[1] = 128; o[2] = 32; }
                        o[3] = 255;
                    }
                pok = g_ds.probe_img && g_ds.probe_view
                          ? ds_upload_image_data(d, g_ds.probe_img, pw, ph, pw * 4, probe_px) : 0;
            }
            dlog("shadow: probetex mode=%d fmt=%d size=%ux%u clear=%d view=%p ok=%d", pm, (int)pf, pw, ph, pclear,
                 (void *)g_ds.probe_view, pok);
            if (!pok) g_ds.probe_view = nullptr;
        }
    }
    // 64KB zero dummy buffer for unbound slots
    g_ds.dummy_buf = make_buffer(d, 65536, MLN_BUFFER_USAGE_UNIFORM_BUFFER_BIT | MLN_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                             MLN_BUFFER_USAGE_VERTEX_BUFFER_BIT | MLN_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                 true, &g_ds.dummy_mem, &g_ds.dummy_map, nullptr);
    if (g_ds.dummy_map) memset(g_ds.dummy_map, 0, 65536);
    if (g_ds.dummy_mem) flush_mem(d, g_ds.dummy_mem, 0, 65536);
    // RScale identity table (tx translated shaders: binding 18 / 18+128)
    {
        uint8_t data[66 * 16];
        memset(data, 0, sizeof data);
        float *f = (float *)data;
        f[0] = 1.0f; f[1] = 1.0f;
        for (int i = 0; i < 64; i++) { f[(1 + i) * 4 + 0] = 1.0f; f[(1 + i) * 4 + 1] = 1.0f; }
        MlnDeviceMemory mem = nullptr; void *map = nullptr; MlnDeviceSize alloc = 0;
        MlnResource r = make_buffer(d, sizeof data, MLN_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, &mem, &map, &alloc);
        if (r && map) {
            memcpy(map, data, sizeof data);
            flush_mem(d, mem, 0, sizeof data);
            g_ds.rscale.addr = 0; g_ds.rscale.size = sizeof data; g_ds.rscale.res = r; g_ds.rscale.mem = mem;
            g_ds.rscale.map = map; g_ds.rscale_ok = 1;
        }
    }
    dlog("shadow: ctx ready dev=%p sampler=%p white=%p dummy=%p", (void *)d->dev, (void *)g_ds.sampler,
         (void *)g_ds.white_img, (void *)g_ds.dummy_buf);
    return 1;
}

static DBuf *ds_get_buf(uint64_t addr, uint32_t size, uint32_t usage) {
    if (!addr || !size) return nullptr;
    if (size > (48u << 20)) size = 48u << 20;
    for (uint32_t i = 0; i < g_ds.nbufs; i++) {
        DBuf *b = &g_ds.bufs[i];
        if (b->addr == addr && b->size >= size) return b;
    }
    // reject guest addresses outside the mapping window?  just attempt host copy; bad pointers would crash.
    if (g_ds.nbufs == g_ds.capbufs) {
        uint32_t nc = g_ds.capbufs ? g_ds.capbufs * 2 : 128;
        DBuf *nb = (DBuf *)realloc(g_ds.bufs, (size_t)nc * sizeof(DBuf));
        if (!nb) return nullptr;
        g_ds.bufs = nb; g_ds.capbufs = nc;
    }
    uint32_t alloc_sz = (size + 255u) & ~255u;
    if (alloc_sz < 256) alloc_sz = 256;
    D *d = &g_ds.ctx;
    MlnBufferDescriptor bd{};
    bd.size = alloc_sz;
    bd.usage = usage | MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
    MlnResource res = g_api.CreateBufferResource(d->dev, &bd);
    if (!res) return nullptr;
    MlnDeviceMemory mem = alloc_resource_mem(d, res, true, nullptr);
    if (!mem) { g_api.DestroyResource(d->dev, res); return nullptr; }
    void *map = nullptr;
    MlnMemoryMapDescriptor mm{};
    mm.memory = mem; mm.offset = 0; mm.size = alloc_sz;
    g_api.MapMemory(d->dev, &mm, &map);
    if (!map) return nullptr;
    // snapshot current guest bytes (MT-safe enough for a shadow frame)
    memcpy(map, (const void *)(uintptr_t)addr, size);
    if (size < alloc_sz) memset((uint8_t *)map + size, 0, alloc_sz - size);
    flush_mem(d, mem, 0, alloc_sz);
    DBuf *b = &g_ds.bufs[g_ds.nbufs++];
    b->addr = addr; b->size = alloc_sz; b->res = res; b->mem = mem; b->map = map;
    g_ds.stat_buf_new++;
    return b;
}

static DBuf *ds_get_vb_buf(uint64_t addr, uint32_t size) {
    if (!addr) return nullptr;
    if (!size) size = 1024 * 1024;
    if (size > (48u << 20)) size = 48u << 20;
    // exact/sufficient range match
    for (uint32_t i = 0; i < g_ds.nbufs; i++) {
        DBuf *b = &g_ds.bufs[i];
        if (b->addr == addr && (b->size >= size || b->size == 0)) return b;
        if (b->addr == addr && b->size < size && b->size < (48u << 20)) {
            // grow: drop old and recreate larger
            g_api.DestroyResource(g_ds.ctx.dev, b->res);
            g_api.FreeMemory(g_ds.ctx.dev, b->mem);
            *b = g_ds.bufs[--g_ds.nbufs];
            break;
        }
    }
    return ds_get_buf(addr, size, MLN_BUFFER_USAGE_VERTEX_BUFFER_BIT | MLN_BUFFER_USAGE_INDEX_BUFFER_BIT);
}

// ---- per-scope transient buffers (b478 GMem/GFast/GMap port of Vulkan b74) ----
// BOTW's UI text is drawn by shaders that read the glyph/constant heap through global memory (LDG): the translated
// shader reads a GMap table (uniform binding 20) describing copied heap ranges in GFast (storage binding 21).
// Vulkan's gmem_prepare() builds those per draw; without them the shadow bound zero stand-ins and text never drew.
// The guest window is dynamic on OHOS/Android (GUEST_LO = g_guest_lo, see rt.h); HEAP_BASE = GUEST_LO + 0x240000000.
extern "C" uint64_t g_guest_lo __attribute__((weak));
static uint64_t ds_heap_base(void) { return g_guest_lo ? g_guest_lo + 0x0240000000ull : 0x7240000000ull; }
#define DS_HEAP_MAX 0x00D0000000ull
#define DS_GMAP_MAX 32
static struct { MlnResource gfast_res, gmap_res; uint32_t gfast_bytes, gmap_n; uint64_t gfast_off, gmap_off; } g_dgmem;
static uint32_t g_dgmap_tab[(DS_GMAP_MAX + 1) * 4];
static uint32_t g_dgmem_draws;

// b479: fresh per-draw snapshot of a guest uniform/storage buffer.
// b509: the snapshot is a bump slice of the frame arena (ds_arena_alloc); no per-draw driver allocation any more.
// The arena is flushed once at the end of the frame submission and reset after the frame's QueueWaitIdle.
static int ds_snap_buf(uint64_t addr, uint32_t sz, uint32_t usage, MlnResource *out_res, uint32_t *out_range, uint64_t *out_off) {
    (void)usage;
    if (!addr) return 0;
    if (sz < 16) sz = 16;
    if (sz > 65536) sz = 65536;
    uint64_t snap_t0 = ds_now_ns();
    MlnResource res = nullptr;
    uint64_t off = ds_arena_alloc(sz, &res);
    uint8_t *dst = (off != UINT64_MAX && res) ? ds_arena_ptr(res, off) : nullptr;
    if (!dst) return 0;
    memcpy(dst, (const void *)(uintptr_t)addr, sz);
    g_ds_t_snap_ns += ds_now_ns() - snap_t0;
    g_ds_snap_n++; g_ds_snap_bytes += sz;
    *out_res = res; *out_range = sz;
    if (out_off) *out_off = off;
    return 1;
}

static void ds_gmem_prepare(const DShadowState *st, const MlnShaderPair *sp) {
    g_dgmem.gfast_res = nullptr; g_dgmem.gmap_res = nullptr; g_dgmem.gfast_bytes = 0; g_dgmem.gmap_n = 0;
    g_dgmem.gfast_off = 0; g_dgmem.gmap_off = 0;
    uint8_t gf = (uint8_t)(sp->vs_gmemf | sp->fs_gmemf);
    if (!(gf & 1) || !(gf & 4)) return;
    memset(g_dgmap_tab, 0, sizeof g_dgmap_tab);
    uint64_t hb = ds_heap_base();
    struct { uint64_t lo, hi; } r[32];
    int n = 0;
    for (int s = 0; s < 2; s++) {
        if (s == 0 ? !(sp->vs_gmemf & 1) : !(sp->fs_gmemf & 1)) continue;
        for (int i = 0; i < 16 && n < 32; i++) {
            const DShadowBuf *sb = &st->ssbo[s][i];
            uint64_t a = sb->valid ? sb->addr : 0, sz = sb->size;
            if (!a || !sz || a < hb || a - hb + sz > DS_HEAP_MAX) continue;
            uint64_t lo = (a - hb) & ~255ull, hi = (a - hb + sz + 255) & ~255ull;
            lo = lo > 4096 ? (lo - 4096) & ~255ull : 0;
            int k = n++;
            while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }
            r[k].lo = lo; r[k].hi = hi;
        }
    }
    if (!n) return;
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    if (m > DS_GMAP_MAX) m = DS_GMAP_MAX;
    uint64_t total = 0;
    for (int i = 0; i < m; i++) total += (r[i].hi - r[i].lo + 255) & ~255ull;
    if (!total || total > (64ull << 20)) { g_dgmem_draws++; return; }
    MlnResource gfast = nullptr;
    uint64_t goff = ds_arena_alloc((uint32_t)total, &gfast);
    uint8_t *gmap = (gfast && goff != UINT64_MAX) ? ds_arena_ptr(gfast, goff) : nullptr;
    if (!gfast || !gmap) { g_dgmem_draws++; return; }
    uint32_t gsz = (uint32_t)total;
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (hb + r[i].hi > hb + DS_HEAP_MAX) { r[i].hi = DS_HEAP_MAX; len = r[i].hi - r[i].lo; }
        if (off + len <= gsz) memcpy(gmap + off, (const void *)(uintptr_t)(hb + r[i].lo), (size_t)len);
        g_dgmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        g_dgmap_tab[i * 4 + 1] = (uint32_t)len;
        g_dgmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    g_dgmap_tab[DS_GMAP_MAX * 4] = (uint32_t)m;
    MlnResource gmapr = nullptr;
    uint64_t gmoff = ds_arena_alloc((uint32_t)sizeof g_dgmap_tab, &gmapr);
    void *mmap = (gmapr && gmoff != UINT64_MAX) ? ds_arena_ptr(gmapr, gmoff) : nullptr;
    if (gmapr && mmap) memcpy(mmap, g_dgmap_tab, sizeof g_dgmap_tab);
    g_dgmem.gfast_res = gfast; g_dgmem.gfast_bytes = (uint32_t)total; g_dgmem.gfast_off = goff;
    g_dgmem.gmap_res = gmapr; g_dgmem.gmap_n = (uint32_t)m; g_dgmem.gmap_off = gmoff;
    g_dgmem_draws++;
    if (g_dgmem_draws <= 16 || g_dgmem_draws == 64 || (g_dgmem_draws % 256) == 0)
        dlog("shadow: gmem draw#%u ranges=%d bytes=%u vs=%x fs=%x r0=%llx+%llx", g_dgmem_draws, m, (unsigned)total,
             sp->vs_gmemf, sp->fs_gmemf, (unsigned long long)r[0].lo, (unsigned long long)(r[0].hi - r[0].lo));
    if (g_dgmem_draws <= 16) {  // b484: did the heap copy really bring the per-instance records? what does the gmap table say?
        char hx[3 * 64 + 1]; int ho = 0; hx[0] = 0;
        const uint8_t *p8 = (const uint8_t *)gmap;
        uint32_t n0 = (uint32_t)total < 64 ? (uint32_t)total : 64;
        for (uint32_t z = 0; z < n0; z++) ho += snprintf(hx + ho, sizeof hx - (size_t)ho, "%02x", p8[z]);
        char hx2[3 * 64 + 1]; int ho2 = 0; hx2[0] = 0;
        uint32_t o2 = 0x1000;  // ssbo start (a - range lo) for the 512B instance block
        for (uint32_t z = 0; z < 64 && o2 + z < (uint32_t)total; z++) ho2 += snprintf(hx2 + ho2, sizeof hx2 - (size_t)ho2, "%02x", p8[o2 + z]);
        dlog("shadow: gmemdata %u lo=%x len=%x off=%x m=%u ntab=%x hb=%llx fastbase=%llx d0=%s d1000=%s",
             g_dgmem_draws, g_dgmap_tab[0], g_dgmap_tab[1], g_dgmap_tab[2], (unsigned)m,
             g_dgmap_tab[DS_GMAP_MAX * 4], (unsigned long long)hb, (unsigned long long)(hb + r[0].lo), hx, hx2);
        uint32_t v0 = 0, v1 = 0, v2 = 0, v32 = 0;
        if (mmap) { const uint32_t *w = (const uint32_t *)mmap; v0 = w[0]; v1 = w[1]; v2 = w[2]; v32 = w[128]; }
        dlog("shadow: gmapverify %u mmap=%p gmapr=%p w0=%x w1=%x w2=%x w32=%x msz=%u", g_dgmem_draws,
             (void *)mmap, (void *)gmapr, v0, v1, v2, v32, (unsigned)sizeof g_dgmap_tab);
    }
}

// b644: direct-mapped lookup caches for the two hot pointer→entry scans in ds_fill_binding_set (ds_find_img over
// g_ds.imgs ~300 entries, ds_get_tex over g_ds.texs ~1000 entries, called for every texture binding of every draw).
// Entries are validated by key equality (and index bounds) so realloc/redefine/unlink can never return a stale one;
// only positive hits are cached (misses are rare and may become hits after a new entry is added).
static struct { void *key; int32_t idx; } g_img_lut[1024], g_tex_lut[1024];
static uint32_t ds_lut_slot(const void *t) { return (uint32_t)((((uintptr_t)t >> 4) * 2654435761u) >> 22) & 1023u; }

static DImg *ds_find_img(void *t) {
    if (!t) return nullptr;
    uint32_t h = ds_lut_slot(t);
    if (g_img_lut[h].key == t) {
        int32_t ix = g_img_lut[h].idx;
        if (ix >= 0 && ix < (int32_t)g_ds.nimgs && g_ds.imgs[ix].key == t) return &g_ds.imgs[ix];
    }
    for (uint32_t i = 0; i < g_ds.nimgs; i++)
        if (g_ds.imgs[i].key == t) { g_img_lut[h].key = t; g_img_lut[h].idx = (int32_t)i; return &g_ds.imgs[i]; }
    return nullptr;
}

static DImg *ds_get_rt_img(void *t, uint32_t raw_fmt, uint32_t tw, uint32_t th, MlnFormat fmt_hint, uint8_t depth,
                           uint32_t tex_levels = 1, uint32_t tex_layers = 1, uint32_t tex_target = 0,
                           uint32_t tex_depth = 1) {
    if (!t || !tw || !th) return nullptr;
    D *d = &g_ds.ctx;
    uint32_t w = tw, h = th;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    // b654: NVN target 2 colour RTs are 3D volumes (the pause-menu 8x8x8 colour LUT is baked as 8 slices in one
    // 8-MRT pass, then sampled through a sampler3D).  They used to be created as 2D 8x8 images: every slice
    // attachment view clamped to layer 0 and the 3D sampler read an 8x8 2D view -> the graded/blurred backdrop
    // came out as a flat dark-blue field (R/G ~0.06, B 0.25).  Mirrors mln_vk.c b153.
    uint32_t d3 = (tex_target == 2 && tex_depth > 1) ? tex_depth : 1;
    if (d3 > DS_IMG_MAX_LAYERS) d3 = DS_IMG_MAX_LAYERS;
    { const char *e = getenv("LARECOMP_MLN_DIRECT_RT3DOFF"); if (e && *e && atoi(e)) d3 = 1; }  // b657 bisect toggle: pre-b654 2D behaviour
    // b548: keep the texture's mip count so passes that target a mip view write the right level/extent
    uint32_t levels = tex_levels ? tex_levels : 1;
    if (levels > DS_IMG_MAX_LEVELS) levels = DS_IMG_MAX_LEVELS;
    {
        uint32_t mx = w > h ? w : h;
        uint32_t maxl = 1;
        while (mx > 1 && maxl < DS_IMG_MAX_LEVELS) { mx >>= 1; maxl++; }
        if (levels > maxl) levels = maxl;
    }
    MlnFormat fmt = raw_fmt ? ds_vkfmt(raw_fmt) : fmt_hint;
    if (fmt == MLN_FORMAT_UNDEFINED) fmt = fmt_hint;
    if (fmt == MLN_FORMAT_UNDEFINED) fmt = MLN_FORMAT_R8G8B8A8_UNORM;
    DImg *e = ds_find_img(t);
    if (e) {
        // b600: a guest RT address can be re-created with a different size/format/mip count (streaming, scene
        // switches, a texture first seen as a 1-level target and later bound as a multi-mip chain).  The old
        // entry stayed cached forever and every later pass kept using the stale image.  Re-create on mismatch
        // and unlink the old entry (its GPU objects stay alive for the RT/pipeline caches that still point at it).
        if (e->w != w || e->h != h || e->fmt != fmt || e->levels != levels || e->d3 != d3) {
            static int redef;
            if (redef < 24) { redef++; dlog("shadow: rt redefine key=%p D%d %ux%u f%d lv%u d3=%u -> %ux%u f%d lv%u d3=%u", t,
                                             (int)(e - g_ds.imgs), e->w, e->h, (int)e->fmt, e->levels, e->d3, w, h, (int)fmt, levels, d3); }
            e->key = nullptr;
        } else {
            if (tex_layers > 1 && e->layers != tex_layers && e->layers == 1) {
                static int lylog;
                if (lylog < 8) { lylog++; dlog("shadow: rt cache layer mismatch key=%p D%d created_layers=%u now_layers=%u (kept)", t, (int)(e - g_ds.imgs), e->layers, tex_layers); }
            }
            return e;
        }
    }
    if (g_ds.nimgs == g_ds.capimgs) {
        uint32_t nc = g_ds.capimgs ? g_ds.capimgs * 2 : 64;
        DImg *ni = (DImg *)realloc(g_ds.imgs, (size_t)nc * sizeof(DImg));
        if (!ni) return nullptr;
        g_ds.imgs = ni; g_ds.capimgs = nc;
    }
    // b661: depth RTs are sampled too (shadow map); VK creates every RT with SAMPLED|TRANSFER_SRC|TRANSFER_DST
    uint32_t usage = depth ? (MLN_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | MLN_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              MLN_IMAGE_USAGE_SAMPLED_BIT)
                           : (MLN_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | MLN_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              MLN_IMAGE_USAGE_SAMPLED_BIT);
    MlnImageAspectFlags aspect = MLN_IMAGE_ASPECT_COLOR_BIT;
    if (depth) {
        aspect = MLN_IMAGE_ASPECT_DEPTH_BIT;
        if (fmt == MLN_FORMAT_D32_SFLOAT_S8_UINT || fmt == MLN_FORMAT_D24_UNORM_S8_UINT)
            aspect |= MLN_IMAGE_ASPECT_STENCIL_BIT;
    }
    // b576: keep the texture's array layer count (terrain heightmaps are 2D arrays: 1024x1024x8 R16)
    uint32_t layers = tex_layers ? tex_layers : 1;
    if (layers > DS_IMG_MAX_LAYERS) layers = DS_IMG_MAX_LAYERS;
    MlnDeviceMemory mem = nullptr;
    MlnResourceView view = nullptr;
    // b607: NVN cubemaps (target 8) are 6-layer images; the Vulkan backend creates them with CUBE_COMPATIBLE and a
    // CUBE view (mln_vk.c:1401/1423).  Without the flag a CUBE view creation fails, so the cube sampler read garbage.
    uint32_t cflags = (tex_target == 8 || (layers == 6 && w == h)) ? (uint32_t)MLN_IMAGE_DESCRIPTOR_CUBE_COMPATIBLE_BIT : 0u;
    cflags |= (uint32_t)MLN_IMAGE_DESCRIPTOR_MUTABLE_FORMAT_BIT;  // b655: RT views in a twin format (sRGB over UNORM)
    MlnResource img = nullptr;
    if (d3 > 1) {
        layers = 1;  // a 3D image has one array layer; slices are its depth
        img = ds_make_image3d(w, h, d3, fmt, usage, aspect, &mem, &view,
                              (uint32_t)MLN_IMAGE_DESCRIPTOR_2D_ARRAY_COMPATIBLE_BIT | (uint32_t)MLN_IMAGE_DESCRIPTOR_MUTABLE_FORMAT_BIT,
                              levels);  // b656: mip levels for slice views at lv>0
    } else {
        img = ds_make_image(w, h, fmt, usage, aspect, &mem, &view, levels, layers, cflags);
    }
    if (!img || !view) {
        dlog("shadow: rt image create failed tex=%p %ux%u fmt=%d depth=%d img=%p view=%p", (void *)t, w, h,
             (int)fmt, depth, (void *)img, (void *)view);
        if (img) g_api.DestroyResource(d->dev, img);
        if (mem) g_api.FreeMemory(d->dev, mem);
        return nullptr;
    }
    DImg *slot = &g_ds.imgs[g_ds.nimgs++];
    slot->key = t; slot->img = img; slot->mem = mem; slot->view = view; slot->w = w; slot->h = h; slot->fmt = fmt;
    slot->view_arr = nullptr;  // b522: was left uninitialised -> ds_img_array_view handed the driver a garbage view ptr
    slot->view_mips = nullptr;
    slot->view_cube = nullptr; slot->view_cubearr = nullptr; slot->cube_ok = (cflags && layers >= 6) ? 1 : 0;
    slot->is_depth = depth; slot->is_rt = 1; slot->dumped = 0; slot->data_addr = 0; slot->data_size = 0;
    slot->rt_noted = 0; slot->barrier_og = nullptr;
    slot->levels = levels; slot->aspect = aspect; slot->layers = layers;
    slot->is3d = (uint8_t)(d3 > 1); slot->d3 = d3;
    slot->view_alt = nullptr; slot->view_alt_fmt = 0; slot->view_alt_lv = 0; slot->view_alt_ly = 0; slot->srgb_rt = 0;
    slot->wr_frame = 0;
    memset(slot->view_lv, 0, sizeof slot->view_lv);
    memset(slot->view_slice, 0, sizeof slot->view_slice);
    g_ds.stat_img_new++;
    if (d3 > 1) dlog("shadow: rt3d key=%p %ux%ux%u fmt=%d (2D_ARRAY_COMPATIBLE 3D image) view=%p", t, w, h, d3, (int)fmt, (void *)view);
    return slot;
}

// b548: extent of mip level `lv` of a w-wide image (max(1, w >> lv), same as mln_level_extent in the Vulkan lowering)
static inline uint32_t ds_level_extent(uint32_t v, uint32_t lv) {
    uint32_t e = lv >= 31 ? 0 : (v >> lv);
    return e ? e : 1u;
}

// b548: slice view of a single mip level of an RT image (baseMipLevel=lv, levelCount=1); lv 0 = the base view.
static MlnResourceView ds_img_level_view(DImg *im, uint32_t lv) {
    if (!im || !im->img) return nullptr;
    if (lv == 0 || lv >= im->levels) return im->view;
    if (lv >= DS_IMG_MAX_LEVELS) return im->view;
    if (im->view_lv[lv]) return im->view_lv[lv];
    D *d = &g_ds.ctx;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = im->img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = im->fmt;
    ivd.subresourceRange.aspectMask = im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.baseMipLevel = lv;
    ivd.subresourceRange.levelCount = 1;
    ivd.subresourceRange.baseArrayLayer = 0;
    ivd.subresourceRange.layerCount = 1;
    MlnResourceView v = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!v) {
        dlog("shadow: mip view create failed img=%p lv=%u fmt=%d", (void *)im->key, lv, (int)im->fmt);
        return im->view;
    }
    im->view_lv[lv] = v;
    return v;
}

// b576: (mip level, array layer) slice view of an RT image: baseMipLevel=lv, baseArrayLayer=ly, both counts 1.
// (0,0) returns the base 2D view.  Used when a pass targets a layer/mip view of an array texture and when a sampler
// binds such a view explicitly.
static MlnResourceView ds_img_slice_view(DImg *im, uint32_t lv, uint32_t ly) {
    if (!im || !im->img) return nullptr;
    // b654: a 3D image's slices are its depth: slice ly = 2D view with baseArrayLayer=ly (image was created
    // 2D_ARRAY_COMPATIBLE).  Its base view is a 3D view, never a valid slice attachment, so (0,0) must build one too.
    uint32_t nly = im->is3d ? im->d3 : im->layers;
    if (!im->is3d && lv == 0 && ly == 0) return im->view;
    if (lv >= im->levels) lv = 0;
    if (ly >= nly) ly = 0;
    if (!im->is3d && lv == 0 && ly == 0) return im->view;
    if (lv >= DS_IMG_MAX_LEVELS || ly >= DS_IMG_MAX_LAYERS) return im->is3d ? nullptr : im->view;
    if (im->view_slice[lv][ly]) return im->view_slice[lv][ly];
    D *d = &g_ds.ctx;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = im->img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    {   // b708: bisect toggle — build cube-image slice views as single-layer 2D_ARRAY views (same subresource range)
        static int va = -1;
        if (va < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_CUBESLICE_VA"); va = (e && *e && atoi(e)) ? 1 : 0; }
        if (va && im->cube_ok) ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D_ARRAY;
    }
    ivd.format = im->fmt;
    ivd.subresourceRange.aspectMask = im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.baseMipLevel = lv;
    ivd.subresourceRange.levelCount = 1;
    ivd.subresourceRange.baseArrayLayer = ly;
    ivd.subresourceRange.layerCount = 1;
    MlnResourceView v = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!v) {
        static int svf;
        if (svf < 8) { svf++; dlog("shadow: slice view create failed img=%p lv=%u ly=%u fmt=%d is3d=%d", (void *)im->key, lv, ly, (int)im->fmt, (int)im->is3d); }
        return im->is3d ? nullptr : im->view;
    }
    im->view_slice[lv][ly] = v;
    if (im->is3d) dlog("shadow: rtslice D%d %ux%ux%u lv=%u ly=%u v=%p", (int)(im - g_ds.imgs), im->w, im->h, im->d3, lv, ly, (void *)v);
    return v;
}

// b655: render-target attachment view in a format that overrides the image's own format (NVN "sRGB twin view",
// MlnTextureView setmask&4).  The display target (nvn 0x25 RGBA8) is drawn through its 0x37 R8G8B8A8_SRGB view
// (mln_vk.c b108) so the hardware gamma-encodes linear -> sRGB on store at full precision.  The direct backend used
// to ignore the override: it stored the linear values in the UNORM8 image (8-bit *linear* quantisation - the dark
// half of the curve gets only a handful of codes) and gamma-encoded those bytes on the CPU in ds_present_texture:
// the blurred dark gradients of the load screen showed colour banding on the HDR (PQ) output while VK was smooth.
static MlnResourceView ds_img_fmt_view(DImg *im, uint32_t lv, uint32_t ly, MlnFormat fmt) {
    if (!im || !im->img) return nullptr;
    if (fmt == MLN_FORMAT_UNDEFINED || (uint32_t)fmt == (uint32_t)im->fmt) return ds_img_slice_view(im, lv, ly);
    if (im->view_alt && im->view_alt_fmt == (uint32_t)fmt && im->view_alt_lv == lv && im->view_alt_ly == ly) return im->view_alt;
    if (im->is3d) return nullptr;  // (no twin-format 3D target seen)
    if (lv >= im->levels) lv = 0;
    if (ly >= im->layers) ly = 0;
    D *d = &g_ds.ctx;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = im->img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = fmt;
    ivd.subresourceRange.aspectMask = im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.baseMipLevel = lv;
    ivd.subresourceRange.levelCount = 1;
    ivd.subresourceRange.baseArrayLayer = ly;
    ivd.subresourceRange.layerCount = 1;
    MlnResourceView v = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!v) {
        static int fvf;
        if (fvf < 12) { fvf++; dlog("shadow: rtfview create failed D%d %ux%u fmt %d -> %d lv=%u ly=%u", (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, (int)fmt, lv, ly); }
        return nullptr;
    }
    im->view_alt = v; im->view_alt_fmt = (uint32_t)fmt; im->view_alt_lv = lv; im->view_alt_ly = ly;
    if (fmt == MLN_FORMAT_R8G8B8A8_SRGB || fmt == MLN_FORMAT_B8G8R8A8_SRGB) im->srgb_rt = 1;
    dlog("shadow: rtfview D%d %ux%u fmt %d -> %d lv=%u ly=%u v=%p", (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, (int)fmt, lv, ly, (void *)v);
    return v;
}

// NVN texture format -> native Maleoon format + CPU decode mode for host-side upload (b478)
enum { DS_DEC_RAW = 0, DS_DEC_RGB8, DS_DEC_BC1, DS_DEC_BC1_SRGB, DS_DEC_BC3, DS_DEC_BC3_SRGB, DS_DEC_BC4, DS_DEC_BC5 };
static int ds_tex_format(uint32_t f, MlnFormat *out, uint32_t *out_bpp) {
    switch (f) {
        case 0x01: *out = MLN_FORMAT_R8_UNORM; *out_bpp = 1; return DS_DEC_RAW;
        case 0x02: *out = MLN_FORMAT_R8_SNORM; *out_bpp = 1; return DS_DEC_RAW;
        case 0x03: *out = MLN_FORMAT_R8_UINT; *out_bpp = 1; return DS_DEC_RAW;
        case 0x04: *out = MLN_FORMAT_R8_SINT; *out_bpp = 1; return DS_DEC_RAW;
        // b600: fill the rest of the NVN texture format table (the 320x64 R16F LUTs were tex_skip'd and sampled
        // as white; same table as vulkan/exec.c vertex_format).
        case 0x05: *out = MLN_FORMAT_R16_SFLOAT; *out_bpp = 2; return DS_DEC_RAW;
        case 0x06: *out = MLN_FORMAT_R16_UNORM; *out_bpp = 2; return DS_DEC_RAW;
        case 0x07: *out = MLN_FORMAT_R16_SNORM; *out_bpp = 2; return DS_DEC_RAW;
        case 0x08: *out = MLN_FORMAT_R16_UINT; *out_bpp = 2; return DS_DEC_RAW;
        case 0x09: *out = MLN_FORMAT_R16_SINT; *out_bpp = 2; return DS_DEC_RAW;
        case 0x0A: *out = MLN_FORMAT_R32_SFLOAT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x0B: *out = MLN_FORMAT_R32_UINT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x0C: *out = MLN_FORMAT_R32_SINT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x0D: *out = MLN_FORMAT_R8G8_UNORM; *out_bpp = 2; return DS_DEC_RAW;
        case 0x0E: *out = MLN_FORMAT_R8G8_SNORM; *out_bpp = 2; return DS_DEC_RAW;
        case 0x0F: *out = MLN_FORMAT_R8G8_UINT; *out_bpp = 2; return DS_DEC_RAW;
        case 0x10: *out = MLN_FORMAT_R8G8_SINT; *out_bpp = 2; return DS_DEC_RAW;
        case 0x11: *out = MLN_FORMAT_R16G16_SFLOAT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x12: *out = MLN_FORMAT_R16G16_UNORM; *out_bpp = 4; return DS_DEC_RAW;
        case 0x13: *out = MLN_FORMAT_R16G16_SNORM; *out_bpp = 4; return DS_DEC_RAW;
        case 0x14: *out = MLN_FORMAT_R16G16_UINT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x15: *out = MLN_FORMAT_R16G16_SINT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x16: *out = MLN_FORMAT_R32G32_SFLOAT; *out_bpp = 8; return DS_DEC_RAW;
        case 0x17: *out = MLN_FORMAT_R32G32_UINT; *out_bpp = 8; return DS_DEC_RAW;
        case 0x18: *out = MLN_FORMAT_R32G32_SINT; *out_bpp = 8; return DS_DEC_RAW;
        case 0x19: *out = MLN_FORMAT_R8G8B8A8_UNORM; *out_bpp = 4; return DS_DEC_RGB8;
        case 0x1A: *out = MLN_FORMAT_R8G8B8_SNORM; *out_bpp = 3; return DS_DEC_RAW;
        case 0x1B: *out = MLN_FORMAT_R8G8B8_UINT; *out_bpp = 3; return DS_DEC_RAW;
        case 0x1C: *out = MLN_FORMAT_R8G8B8_SINT; *out_bpp = 3; return DS_DEC_RAW;
        case 0x1D: *out = MLN_FORMAT_R16G16B16_SFLOAT; *out_bpp = 6; return DS_DEC_RAW;
        case 0x1E: *out = MLN_FORMAT_R16G16B16_UNORM; *out_bpp = 6; return DS_DEC_RAW;
        case 0x1F: *out = MLN_FORMAT_R16G16B16_SNORM; *out_bpp = 6; return DS_DEC_RAW;
        case 0x20: *out = MLN_FORMAT_R16G16B16_UINT; *out_bpp = 6; return DS_DEC_RAW;
        case 0x21: *out = MLN_FORMAT_R16G16B16_SINT; *out_bpp = 6; return DS_DEC_RAW;
        case 0x22: *out = MLN_FORMAT_R32G32B32_SFLOAT; *out_bpp = 12; return DS_DEC_RAW;
        case 0x23: *out = MLN_FORMAT_R32G32B32_UINT; *out_bpp = 12; return DS_DEC_RAW;
        case 0x24: *out = MLN_FORMAT_R32G32B32_SINT; *out_bpp = 12; return DS_DEC_RAW;
        case 0x25: case 0x6D: *out = MLN_FORMAT_R8G8B8A8_UNORM; *out_bpp = 4; return DS_DEC_RAW;
        case 0x26: *out = MLN_FORMAT_R8G8B8A8_SNORM; *out_bpp = 4; return DS_DEC_RAW;
        case 0x27: *out = MLN_FORMAT_R8G8B8A8_UINT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x28: *out = MLN_FORMAT_R8G8B8A8_SINT; *out_bpp = 4; return DS_DEC_RAW;
        case 0x29: *out = MLN_FORMAT_R16G16B16A16_SFLOAT; *out_bpp = 8; return DS_DEC_RAW;
        // b581: RGBA16 family - the 64x64 RGB(A)16_UNORM lookups (data 0x...000, 59194 draw bindings per frame at
        // 3.5fps) were tex_skip'd and fell back to white, tinting the atmosphere / lighting masks.
        case 0x2A: *out = MLN_FORMAT_R16G16B16A16_UNORM; *out_bpp = 8; return DS_DEC_RAW;
        case 0x2B: *out = MLN_FORMAT_R16G16B16A16_SNORM; *out_bpp = 8; return DS_DEC_RAW;
        case 0x2C: *out = MLN_FORMAT_R16G16B16A16_UINT; *out_bpp = 8; return DS_DEC_RAW;
        case 0x2D: *out = MLN_FORMAT_R16G16B16A16_SINT; *out_bpp = 8; return DS_DEC_RAW;
        case 0x2E: *out = MLN_FORMAT_R32G32B32A32_SFLOAT; *out_bpp = 16; return DS_DEC_RAW;
        case 0x2F: *out = MLN_FORMAT_R32G32B32A32_UINT; *out_bpp = 16; return DS_DEC_RAW;
        case 0x30: *out = MLN_FORMAT_R32G32B32A32_SINT; *out_bpp = 16; return DS_DEC_RAW;
        case 0x37: case 0x38: *out = MLN_FORMAT_R8G8B8A8_SRGB; *out_bpp = 4; return DS_DEC_RAW;
        case 0x3D: *out = MLN_FORMAT_A2B10G10R10_UNORM_PACK32; *out_bpp = 4; return DS_DEC_RAW;
        case 0x3F: *out = MLN_FORMAT_B10G11R11_UFLOAT_PACK32; *out_bpp = 4; return DS_DEC_RAW;
        case 0x40: *out = MLN_FORMAT_E5B9G9R9_UFLOAT_PACK32; *out_bpp = 4; return DS_DEC_RAW;
        case 0x41: case 0x42: *out = MLN_FORMAT_R8G8B8A8_UNORM; *out_bpp = 4; return DS_DEC_BC1;
        case 0x45: case 0x46: *out = MLN_FORMAT_R8G8B8A8_SRGB; *out_bpp = 4; return DS_DEC_BC1_SRGB;
        case 0x44: *out = MLN_FORMAT_R8G8B8A8_UNORM; *out_bpp = 4; return DS_DEC_BC3;
        case 0x48: *out = MLN_FORMAT_R8G8B8A8_SRGB; *out_bpp = 4; return DS_DEC_BC3_SRGB;
        case 0x49: *out = MLN_FORMAT_R8_UNORM; *out_bpp = 1; return DS_DEC_BC4;
        case 0x4B: *out = MLN_FORMAT_R8G8_UNORM; *out_bpp = 2; return DS_DEC_BC5;
        default: return -1;
    }
}

static inline uint8_t ds_e5(uint32_t v) { return (uint8_t)((v << 3) | (v >> 2)); }
static inline uint8_t ds_e6(uint32_t v) { return (uint8_t)((v << 2) | (v >> 4)); }
static void ds_bc_color_block(const uint8_t *b, uint8_t pal_out[4][4], int force4) {
    uint16_t c0 = (uint16_t)(b[0] | (b[1] << 8)), c1 = (uint16_t)(b[2] | (b[3] << 8));
    uint8_t r0 = ds_e5((c0 >> 11) & 31), g0 = ds_e6((c0 >> 5) & 63), b0 = ds_e5(c0 & 31);
    uint8_t r1 = ds_e5((c1 >> 11) & 31), g1 = ds_e6((c1 >> 5) & 63), b1 = ds_e5(c1 & 31);
    pal_out[0][0] = r0; pal_out[0][1] = g0; pal_out[0][2] = b0; pal_out[0][3] = 255;
    pal_out[1][0] = r1; pal_out[1][1] = g1; pal_out[1][2] = b1; pal_out[1][3] = 255;
    if (force4 || c0 > c1) {
        pal_out[2][0] = (uint8_t)((2 * r0 + r1) / 3); pal_out[2][1] = (uint8_t)((2 * g0 + g1) / 3); pal_out[2][2] = (uint8_t)((2 * b0 + b1) / 3); pal_out[2][3] = 255;
        pal_out[3][0] = (uint8_t)((r0 + 2 * r1) / 3); pal_out[3][1] = (uint8_t)((g0 + 2 * g1) / 3); pal_out[3][2] = (uint8_t)((b0 + 2 * b1) / 3); pal_out[3][3] = 255;
    } else {
        pal_out[2][0] = (uint8_t)((r0 + r1) / 2); pal_out[2][1] = (uint8_t)((g0 + g1) / 2); pal_out[2][2] = (uint8_t)((b0 + b1) / 2); pal_out[2][3] = 255;
        pal_out[3][0] = pal_out[3][1] = pal_out[3][2] = pal_out[3][3] = 0;
    }
}
static void ds_bc_alpha_block(const uint8_t *b, uint8_t vals[16]) {
    uint8_t a0 = b[0], a1 = b[1];
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
    uint8_t pal[8];
    pal[0] = a0; pal[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++) pal[1 + i] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
    } else {
        for (int i = 1; i <= 4; i++) pal[1 + i] = (uint8_t)(((5 - i) * a0 + i * a1) / 5);
        pal[6] = 0; pal[7] = 255;
    }
    for (int i = 0; i < 16; i++) vals[i] = pal[(bits >> (3 * i)) & 7];
}
// decode BC block grid (wb x hb blocks) into tight w x h rows of out_bpp bytes
static void ds_bc_decode(int mode, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t w, uint32_t h,
                         uint8_t *tight) {
    uint32_t bsize = (mode == DS_DEC_BC1 || mode == DS_DEC_BC1_SRGB || mode == DS_DEC_BC4) ? 8u : 16u;
    uint32_t out_bpp = (mode == DS_DEC_BC4) ? 1u : (mode == DS_DEC_BC5 ? 2u : 4u);
    uint32_t pitch = w * out_bpp;
    for (uint32_t by = 0; by < hb; by++) {
        for (uint32_t bx = 0; bx < wb; bx++) {
            const uint8_t *b = blocks + ((uint64_t)by * wb + bx) * bsize;
            if (mode == DS_DEC_BC4) {
                uint8_t vals[16]; ds_bc_alpha_block(b, vals);
                for (uint32_t py = 0; py < 4; py++) {
                    uint32_t y = by * 4 + py; if (y >= h) break;
                    for (uint32_t px = 0; px < 4; px++) {
                        uint32_t x = bx * 4 + px; if (x >= w) break;
                        tight[(uint64_t)y * pitch + x] = vals[py * 4 + px];
                    }
                }
            } else if (mode == DS_DEC_BC5) {
                uint8_t vr[16], vg[16];
                ds_bc_alpha_block(b, vr); ds_bc_alpha_block(b + 8, vg);
                for (uint32_t py = 0; py < 4; py++) {
                    uint32_t y = by * 4 + py; if (y >= h) break;
                    for (uint32_t px = 0; px < 4; px++) {
                        uint32_t x = bx * 4 + px; if (x >= w) break;
                        uint8_t *o = tight + (uint64_t)y * pitch + x * 2;
                        o[0] = vr[py * 4 + px]; o[1] = vg[py * 4 + px];
                    }
                }
            } else {
                uint8_t pal[4][4];
                ds_bc_color_block(b + (mode == DS_DEC_BC3 || mode == DS_DEC_BC3_SRGB ? 8 : 0), pal,
                                  mode == DS_DEC_BC3 || mode == DS_DEC_BC3_SRGB);
                uint32_t bits = (uint32_t)b[(mode == DS_DEC_BC3 || mode == DS_DEC_BC3_SRGB ? 12 : 4)] |
                                ((uint32_t)b[(mode == DS_DEC_BC3 || mode == DS_DEC_BC3_SRGB ? 13 : 5)] << 8) |
                                ((uint32_t)b[(mode == DS_DEC_BC3 || mode == DS_DEC_BC3_SRGB ? 14 : 6)] << 16) |
                                ((uint32_t)b[(mode == DS_DEC_BC3 || mode == DS_DEC_BC3_SRGB ? 15 : 7)] << 24);
                uint8_t aval[16];
                if (mode == DS_DEC_BC3 || mode == DS_DEC_BC3_SRGB) ds_bc_alpha_block(b, aval);
                else for (int i = 0; i < 16; i++) aval[i] = pal[(bits >> (2 * i)) & 3][3];
                for (uint32_t py = 0; py < 4; py++) {
                    uint32_t y = by * 4 + py; if (y >= h) break;
                    for (uint32_t px = 0; px < 4; px++) {
                        uint32_t x = bx * 4 + px; if (x >= w) break;
                        const uint8_t *c = pal[(bits >> (2 * (py * 4 + px))) & 3];
                        uint8_t *o = tight + (uint64_t)y * pitch + x * 4;
                        o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; o[3] = aval[py * 4 + px];
                    }
                }
            }
        }
    }
}

// copy a tightly packed host buffer into a sampled image and leave it in SHADER_READ_ONLY_OPTIMAL
// b614: dep = depth slices (3D textures); 1 for 2D images.
static int ds_upload_image_box(D *d, MlnResource img, uint32_t w, uint32_t h, uint32_t dep, uint32_t rowbytes, const uint8_t *tight) {
    uint64_t bytes = (uint64_t)rowbytes * h * (dep ? dep : 1);
    if (!bytes || bytes > (64ull << 20)) return 0;
    MlnDeviceMemory tmem = nullptr; void *tmap = nullptr; MlnDeviceSize ta = 0;
    MlnResource tb = make_buffer(d, bytes, MLN_BUFFER_USAGE_TRANSFER_SRC_BIT, true, &tmem, &tmap, &ta);
    if (!tb || !tmap) return 0;
    memcpy(tmap, tight, (size_t)bytes);
    flush_mem(d, tmem, 0, bytes);
    MlnObjectGroup bog = make_barrier_og(d, img, MLN_IMAGE_LAYOUT_UNDEFINED, MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                         MLN_ACCESS_MEMORY_WRITE_BIT, MLN_ACCESS_TRANSFER_WRITE_BIT);
    MlnBufferImageCopyRegion reg{};
    reg.bufferRowLength = w; reg.bufferImageHeight = h;
    reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageSize.width = w; reg.imageSize.height = h; reg.imageSize.depth = dep ? dep : 1;
    MlnCopyBufferToImageDescriptor cbi{};
    cbi.srcBufferResource = tb; cbi.dstImageResource = img; cbi.regionCount = 1; cbi.regions = &reg;
    MlnTransferCommandDescriptor tc{};
    tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_BUFFER_TO_IMAGE; tc.data.copyBufferToImageDesc = &cbi;
    MlnTransferObjectGroupDescriptor tod{};
    tod.commandCount = 1; tod.commands = &tc;
    MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
    int ok = 0;
    if (bog && tog) {
        MlnObjectGroup ogs[2] = {bog, tog};
        g_ds.pass_id++;
        ok = submit_objects(d, ogs, 2, true, g_ds.pass_id);
    }
    if (tog) g_api.DestroyObjectGroup(d->dev, tog);
    if (bog) g_api.DestroyObjectGroup(d->dev, bog);
    if (!ok) { g_api.DestroyResource(d->dev, tb); g_api.FreeMemory(d->dev, tmem); return 0; }
    MlnObjectGroup sbog = make_barrier_og(d, img, MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                          MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                          MLN_ACCESS_TRANSFER_WRITE_BIT, MLN_ACCESS_SHADER_READ_BIT);
    if (sbog) {
        g_ds.pass_id++;
        submit_objects(d, &sbog, 1, true, g_ds.pass_id);
        g_api.DestroyObjectGroup(d->dev, sbog);
    }
    g_api.DestroyResource(d->dev, tb);
    g_api.FreeMemory(d->dev, tmem);
    return 1;
}

static int ds_upload_image_data(D *d, MlnResource img, uint32_t w, uint32_t h, uint32_t rowbytes, const uint8_t *tight) {
    return ds_upload_image_box(d, img, w, h, 1, rowbytes, tight);
}

// b620: upload every mip level of a guest texture in one transfer (one staging buffer, one region per level).
// Level 0 alone is what the old path uploaded into a single-level image; minified samples then read raw level-0
// texels, so BOTW's alpha-tested foliage (leaf textures carry 9-10 guest levels) cut out per-texel speckles/holes
// instead of the averaged dense canopy the VK path (mln_vk.c b222, uploads all levels) produces.
static int ds_upload_image_mips(D *d, MlnResource img, uint32_t nlv, uint8_t *const *data, const uint32_t *ws,
                                const uint32_t *hs, const uint32_t *rbs) {
    if (nlv <= 1) return ds_upload_image_box(d, img, ws[0], hs[0], 1, rbs[0], data[0]);
    uint64_t total = 0;
    for (uint32_t lv = 0; lv < nlv; lv++) total += (uint64_t)rbs[lv] * hs[lv];
    if (!total || total > (96ull << 20)) return 0;
    MlnDeviceMemory tmem = nullptr; void *tmap = nullptr; MlnDeviceSize ta = 0;
    MlnResource tb = make_buffer(d, total, MLN_BUFFER_USAGE_TRANSFER_SRC_BIT, true, &tmem, &tmap, &ta);
    if (!tb || !tmap) return 0;
    MlnBufferImageCopyRegion regs[DS_IMG_MAX_LEVELS];
    memset(regs, 0, sizeof regs);
    uint64_t off = 0;
    for (uint32_t lv = 0; lv < nlv; lv++) {
        uint64_t nb = (uint64_t)rbs[lv] * hs[lv];
        memcpy((uint8_t *)tmap + off, data[lv], (size_t)nb);
        regs[lv].bufferOrigin = off;
        regs[lv].bufferRowLength = ws[lv];
        regs[lv].bufferImageHeight = hs[lv];
        regs[lv].imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        regs[lv].imageSubresource.mipLevel = lv;
        regs[lv].imageSubresource.baseArrayLayer = 0;
        regs[lv].imageSubresource.layerCount = 1;
        regs[lv].imageSize.width = ws[lv]; regs[lv].imageSize.height = hs[lv]; regs[lv].imageSize.depth = 1;
        off += nb;
    }
    flush_mem(d, tmem, 0, total);
    MlnObjectGroup bog = make_barrier_og(d, img, MLN_IMAGE_LAYOUT_UNDEFINED, MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                         MLN_ACCESS_MEMORY_WRITE_BIT, MLN_ACCESS_TRANSFER_WRITE_BIT);
    MlnCopyBufferToImageDescriptor cbi{};
    cbi.srcBufferResource = tb; cbi.dstImageResource = img; cbi.regionCount = nlv; cbi.regions = regs;
    MlnTransferCommandDescriptor tc{};
    tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_BUFFER_TO_IMAGE; tc.data.copyBufferToImageDesc = &cbi;
    MlnTransferObjectGroupDescriptor tod{};
    tod.commandCount = 1; tod.commands = &tc;
    MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
    int ok = 0;
    if (bog && tog) {
        MlnObjectGroup ogs[2] = {bog, tog};
        g_ds.pass_id++;
        ok = submit_objects(d, ogs, 2, true, g_ds.pass_id);
    }
    if (tog) g_api.DestroyObjectGroup(d->dev, tog);
    if (bog) g_api.DestroyObjectGroup(d->dev, bog);
    if (!ok) { g_api.DestroyResource(d->dev, tb); g_api.FreeMemory(d->dev, tmem); return 0; }
    MlnObjectGroup sbog = make_barrier_og(d, img, MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                          MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                          MLN_ACCESS_TRANSFER_WRITE_BIT, MLN_ACCESS_SHADER_READ_BIT);
    if (sbog) {
        g_ds.pass_id++;
        submit_objects(d, &sbog, 1, true, g_ds.pass_id);
        g_api.DestroyObjectGroup(d->dev, sbog);
    }
    g_api.DestroyResource(d->dev, tb);
    g_api.FreeMemory(d->dev, tmem);
    return 1;
}

// b620: 2D view covering every mip level of a guest texture (ds_make_image's view only covers level 0).
static MlnResourceView ds_make_tex_view_mips(MlnResource img, MlnFormat fmt, uint32_t levels) {
    D *d = &g_ds.ctx;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = fmt;
    ivd.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.baseMipLevel = 0;
    ivd.subresourceRange.levelCount = levels ? levels : 1;
    ivd.subresourceRange.baseArrayLayer = 0;
    ivd.subresourceRange.layerCount = 1;
    return g_api.CreateImageResourceView(d->dev, &ivd);
}

// ---- b715: deferred, batched guest-texture uploads ------------------------------------------------
// Every new guest texture used to pay two synchronous QueueSubmit+QueueWaitIdle round-trips right inside the draw
// loop (pre-barrier + copy, then post-barrier), each with its own staging buffer create/map/destroy.  While the
// camera rotates dozens of new textures appear within a few frames: b644 rot720 frames 1860..1940 created 310
// textures (91 in the first 10 frames) and bsfill went 35 -> 70 ms/frame (fps 4.7 -> 2.99).  Now the decoded
// levels are memcpy'd into one persistent mapped staging buffer and a single transfer graph (pre-barriers, all
// copies, post-barriers) is submitted by ds_tex_flush() before the scope (or any other) submit needs the pixels.
struct DTxCopy {
    MlnResource img;
    uint32_t nlv;
    MlnBufferImageCopyRegion regs[DS_IMG_MAX_LEVELS];
    MlnCopyBufferToImageDescriptor cbi;
    MlnTransferCommandDescriptor tc;
    // b718: level-0 CPU reference for TXVERIFY (post-flush GPU readback comparison)
    uint64_t vbytes;
    uint32_t vw, vh, vrb, cpu_hash, cpu_first4;
};
#define DS_TXQ_MAX 64
static DTxCopy g_txq[DS_TXQ_MAX];
static uint32_t g_txq_n;
static MlnResource g_txstg;
static MlnDeviceMemory g_txstg_mem;
static void *g_txstg_map;
static MlnDeviceSize g_txstg_size;
static uint32_t g_txstg_used;
static int g_txflush_busy;
static uint32_t g_txflush_fail;
static uint32_t ds_fnv32(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static int ds_txstg_ensure(uint64_t need) {
    if (g_txstg && g_txstg_map && g_txstg_size >= need) return 1;
    D *d = &g_ds.ctx;
    if (g_txstg) {
        g_api.DestroyResource(d->dev, g_txstg);
        if (g_txstg_mem) g_api.FreeMemory(d->dev, g_txstg_mem);
        g_txstg = nullptr; g_txstg_mem = nullptr; g_txstg_map = nullptr; g_txstg_size = 0; g_txstg_used = 0;
    }
    uint64_t sz = need * 2;
    if (sz < (16ull << 20)) sz = 16ull << 20;
    if (sz > (256ull << 20)) sz = 256ull << 20;
    if (sz < need) sz = need;
    MlnDeviceSize alloc = 0;
    g_txstg = make_buffer(d, (MlnDeviceSize)sz, MLN_BUFFER_USAGE_TRANSFER_SRC_BIT, true, &g_txstg_mem, &g_txstg_map, &alloc);
    if (!g_txstg || !g_txstg_map) {
        if (g_txstg) { g_api.DestroyResource(d->dev, g_txstg); g_txstg = nullptr; }
        if (g_txstg_mem) { g_api.FreeMemory(d->dev, g_txstg_mem); g_txstg_mem = nullptr; }
        g_txstg_map = nullptr; g_txstg_size = 0;
        dlog("shadow: txstg alloc FAIL need=%llu", (unsigned long long)need);
        return 0;
    }
    g_txstg_size = (MlnDeviceSize)sz;
    dlog("shadow: txstg %.0fMB buf=%p", (double)sz / 1048576.0, (void *)g_txstg);
    return 1;
}

// b718: alignment of every MlnBufferImageCopyRegion.bufferOrigin inside the shared staging buffer.  b715 packed
// the mip levels of all queued textures back to back: a chain ending in 1x1/2x2 levels leaves a 4-mod-16 running
// offset, so the NEXT texture staged into the same flush got a bufferOrigin that was not even 16-byte aligned and
// its GPU copy came out partially corrupted (TXVERIFY: 512x512 lv=10 at origin 5460 -> FNV mismatch, first pixels
// right, later rows wrong; the first texture of each batch at origin 0 always verified OK).  The old per-texture
// path always started at 0 so every level >= 16 B was naturally aligned.  Pad every level to 512 B.
#define DS_TX_ALIGN 512u
static uint64_t ds_tx_align(uint64_t n) { return (n + (uint64_t)(DS_TX_ALIGN - 1)) & ~(uint64_t)(DS_TX_ALIGN - 1); }
// Queue one decoded texture (level 0..nlv-1) for upload.  The data is copied into the staging buffer now (the
// caller frees its decode buffers right after); the GPU copy happens in ds_tex_flush().
static int ds_tex_stage(MlnResource img, uint32_t nlv, uint8_t *const *data, const uint32_t *ws, const uint32_t *hs,
                        const uint32_t *rbs) {
    if (!img || !nlv || nlv > DS_IMG_MAX_LEVELS) return 0;
    uint64_t total = 0;
    for (uint32_t lv = 0; lv < nlv; lv++) total += ds_tx_align((uint64_t)rbs[lv] * hs[lv]);  // b718: padded origins
    if (!total || total > (96ull << 20)) return 0;
    if (g_txq_n >= DS_TXQ_MAX) ds_tex_flush();
    if (g_txstg && g_txstg_size < total) ds_tex_flush();  // pending copies point into the old staging buffer
    if (!ds_txstg_ensure(total)) return 0;
    if ((uint64_t)g_txstg_used + total > g_txstg_size) ds_tex_flush();
    if ((uint64_t)g_txstg_used + total > g_txstg_size) return 0;
    DTxCopy *c = &g_txq[g_txq_n];
    memset(c, 0, sizeof *c);
    c->img = img; c->nlv = nlv;
    uint64_t off = g_txstg_used;
    uint8_t *dst = (uint8_t *)g_txstg_map + off;
    for (uint32_t lv = 0; lv < nlv; lv++) {
        uint64_t nb = (uint64_t)rbs[lv] * hs[lv];
        memcpy(dst, data[lv], (size_t)nb);
        MlnBufferImageCopyRegion *r = &c->regs[lv];
        r->bufferOrigin = off;  // b718: off is now DS_TX_ALIGN-aligned
        r->bufferRowLength = ws[lv];
        r->bufferImageHeight = hs[lv];
        r->imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        r->imageSubresource.mipLevel = lv;
        r->imageSubresource.baseArrayLayer = 0;
        r->imageSubresource.layerCount = 1;
        r->imageSize.width = ws[lv]; r->imageSize.height = hs[lv]; r->imageSize.depth = 1;
        uint64_t step = ds_tx_align(nb);
        dst += step; off += step;
    }
    {
        uint64_t nb0 = (uint64_t)rbs[0] * hs[0];
        c->vbytes = nb0; c->vw = ws[0]; c->vh = hs[0]; c->vrb = rbs[0];
        c->cpu_hash = ds_fnv32(data[0], (size_t)nb0);
        c->cpu_first4 = 0;
        memcpy(&c->cpu_first4, data[0], nb0 >= 4 ? 4 : (size_t)nb0);
    }
    c->cbi.dstImageResource = img;
    c->cbi.regionCount = nlv;
    c->cbi.regions = c->regs;
    c->tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_BUFFER_TO_IMAGE;
    c->tc.data.copyBufferToImageDesc = &c->cbi;
    g_txstg_used = (uint32_t)off;
    g_txq_n++;
    return 1;
}

static int ds_tx_submit_graph(D *d, MlnObjectGroup *ogs, uint32_t n) {
    MlnTransferDataGraphDescriptor tgd{};
    tgd.objectGroupCount = n; tgd.objectGroups = ogs;
    MlnDataGraph dg = g_api.CreateTransferDataGraph(d->dev, &tgd);
    if (!dg) return 0;
    g_ds.pass_id++;
    MlnPassNodeDescriptor pn{};
    pn.passId = g_ds.pass_id;
    MlnSchedulingGraphDescriptor sgd{};
    sgd.passNodeCount = 1; sgd.passNodes = &pn;
    MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d->dev, &sgd);
    int ok = 0;
    if (sg) {
        MlnDataGraphSubmitDescriptor dgs{};
        dgs.dataGraph = dg; dgs.passId = g_ds.pass_id;
        MlnSchedulingGraphSubmitDescriptor sgs{};
        sgs.schedulingGraph = sg; sgs.dataGraphCount = 1; sgs.dataGraphs = &dgs;
        MlnSubmitDescriptor sd{};
        sd.schedulingGraphCount = 1; sd.schedulingGraphs = &sgs;
        MlnStatus st = g_api.QueueSubmit(d->queue, &sd);
        MlnStatus wt = g_api.QueueWaitIdle(d->queue);
        ok = (st == MLN_STATUS_SUCCESS && wt == MLN_STATUS_SUCCESS) ? 1 : 0;
        g_api.DestroySchedulingGraph(d->dev, sg);
    }
    g_api.DestroyDataGraph(d->dev, dg);
    return ok;
}

// b718: LARECOMP_MLN_DIRECT_TXVERIFY=1 -> after the flush copy finished, read level 0 of the first 120 staged
// textures back from the GPU and compare FNV-1a + first word against the CPU bytes staged in ds_tex_stage().
// Turned the "b715 deferred uploads corrupt some textures (green Link / green foliage cards)" report into a
// per-texture PASS/FAIL line: `shadow: txverify idx=%u #%u ok=%d cpu=%08x gpu=%08x ...`.
static int g_txverify = -1;
static uint32_t g_txverify_n, g_txverify_bad;
static void ds_tx_verify_one(DTxCopy *c, uint32_t idx) {
    D *d = &g_ds.ctx;
    if (!c->vbytes || c->vbytes < 16 || c->vbytes > (64ull << 20)) return;
    if (g_txverify_n >= 120) return;
    g_txverify_n++;
    MlnBufferDescriptor bd{};
    bd.size = c->vbytes; bd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
    MlnResource rb = g_api.CreateBufferResource(d->dev, &bd);
    if (!rb) return;
    MlnDeviceMemory rbm = alloc_resource_mem(d, rb, true, nullptr);
    void *rbmap = nullptr;
    if (!rbm) { g_api.DestroyResource(d->dev, rb); return; }
    MlnMemoryMapDescriptor mm{}; mm.memory = rbm; mm.offset = 0; mm.size = c->vbytes;
    if (g_api.MapMemory(d->dev, &mm, &rbmap) != MLN_STATUS_SUCCESS || !rbmap) {
        g_api.DestroyResource(d->dev, rb); g_api.FreeMemory(d->dev, rbm); return;
    }
    memset(rbmap, 0xA5, (size_t)c->vbytes);
    MlnImageMemoryBarrier b1{};
    b1.srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT; b1.dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
    b1.srcAccessMask = MLN_ACCESS_SHADER_READ_BIT; b1.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
    b1.oldLayout = MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; b1.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b1.imageResource = c->img;
    b1.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    b1.subresourceRange.levelCount = c->nlv; b1.subresourceRange.layerCount = 1;
    MlnBarrierObjectGroupDescriptor b1d{}; b1d.imageMemoryBarrierCount = 1; b1d.imageMemoryBarriers = &b1;
    MlnObjectGroup bog1 = g_api.CreateBarrierObjectGroup(d->dev, &b1d);
    MlnBufferImageCopyRegion reg{};
    reg.bufferRowLength = c->vw; reg.bufferImageHeight = c->vh;
    reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.mipLevel = 0; reg.imageSubresource.baseArrayLayer = 0; reg.imageSubresource.layerCount = 1;
    reg.imageSize.width = c->vw; reg.imageSize.height = c->vh; reg.imageSize.depth = 1;
    MlnCopyImageToBufferDescriptor cib{};
    cib.srcImageResource = c->img; cib.dstBufferResource = rb; cib.regionCount = 1; cib.regions = &reg;
    MlnTransferCommandDescriptor tc{};
    tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER; tc.data.copyImageToBufferDesc = &cib;
    MlnTransferObjectGroupDescriptor tod{}; tod.commandCount = 1; tod.commands = &tc;
    MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
    if (bog1 && tog) { MlnObjectGroup ogs[2] = {bog1, tog}; g_ds.pass_id++; submit_objects(d, ogs, 2, true, g_ds.pass_id); }
    if (tog) g_api.DestroyObjectGroup(d->dev, tog);
    if (bog1) g_api.DestroyObjectGroup(d->dev, bog1);
    // put the image back into the layout the flush's post barrier left it in
    MlnImageMemoryBarrier b2 = b1;
    b2.oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b2.newLayout = MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b2.srcAccessMask = MLN_ACCESS_TRANSFER_READ_BIT; b2.dstAccessMask = MLN_ACCESS_SHADER_READ_BIT;
    MlnBarrierObjectGroupDescriptor b2d{}; b2d.imageMemoryBarrierCount = 1; b2d.imageMemoryBarriers = &b2;
    MlnObjectGroup bog2 = g_api.CreateBarrierObjectGroup(d->dev, &b2d);
    if (bog2) { MlnObjectGroup o[1] = {bog2}; g_ds.pass_id++; submit_objects(d, o, 1, true, g_ds.pass_id); g_api.DestroyObjectGroup(d->dev, bog2); }
    const uint8_t *px = (const uint8_t *)rbmap;
    uint32_t gh = ds_fnv32(px, (size_t)c->vbytes);
    uint32_t g4 = 0; memcpy(&g4, px, 4);
    int okv = (gh == c->cpu_hash);
    if (!okv) g_txverify_bad++;
    dlog("shadow: txverify idx=%u #%u ok=%d cpu=%08x gpu=%08x cpu4=%08x gpu4=%08x %ux%u rb=%u lv=%u bytes=%llu", idx, g_txverify_n, okv, c->cpu_hash, gh,
         c->cpu_first4, g4, c->vw, c->vh, c->vrb, c->nlv, (unsigned long long)c->vbytes);
    if (g_api.UnmapMemory) { MlnMemoryUnmapDescriptor um{}; um.memory = rbm; g_api.UnmapMemory(d->dev, &um); }
    g_api.DestroyResource(d->dev, rb);
    g_api.FreeMemory(d->dev, rbm);
}

// b718: LARECOMP_MLN_DIRECT_TXMODE bisects the flush submission shape for the b715 corruption:
//   0 (default) one transfer data graph {pre-barriers, copies, post-barriers}  (b715 shape)
//   1 two graphs {pre, copies} then {post}
//   2 per texture: {pre_i, copy_i} graph then {post_i} graph (old b620 submission shape, shared staging buffer)
//   3 three separate submits: {pre}, {copies}, {post}
static int ds_tx_mode(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_TXMODE"); m = (e && *e) ? atoi(e) : 0; }
    return m;
}
static MlnObjectGroup ds_tx_barrier_og(MlnImageMemoryBarrier *b, uint32_t n) {
    MlnBarrierObjectGroupDescriptor bd{};
    bd.imageMemoryBarrierCount = n; bd.imageMemoryBarriers = b;
    return g_api.CreateBarrierObjectGroup(g_ds.ctx.dev, &bd);
}
static MlnObjectGroup ds_tx_transfer_og(MlnTransferCommandDescriptor *c, uint32_t n) {
    MlnTransferObjectGroupDescriptor td{};
    td.commandCount = n; td.commands = c;
    return g_api.CreateTransferObjectGroup(g_ds.ctx.dev, &td);
}

static void ds_tex_flush(void) {
    if (!g_txq_n || g_txflush_busy) return;
    D *d = &g_ds.ctx;
    uint32_t n = g_txq_n;
    if (!d->dev || !d->queue || !g_txstg || !g_txstg_map) { g_txq_n = 0; g_txstg_used = 0; return; }
    g_txflush_busy = 1;
    uint64_t t0 = ds_now_ns();
    if (g_txstg_used) flush_mem(d, g_txstg_mem, 0, g_txstg_used);
    static MlnImageMemoryBarrier pre[DS_TXQ_MAX], post[DS_TXQ_MAX];
    static MlnTransferCommandDescriptor cmds[DS_TXQ_MAX];
    for (uint32_t i = 0; i < n; i++) {
        memset(&pre[i], 0, sizeof pre[i]);
        memset(&post[i], 0, sizeof post[i]);
        pre[i].srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT; pre[i].dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        pre[i].srcAccessMask = MLN_ACCESS_MEMORY_WRITE_BIT; pre[i].dstAccessMask = MLN_ACCESS_TRANSFER_WRITE_BIT;
        pre[i].oldLayout = MLN_IMAGE_LAYOUT_UNDEFINED; pre[i].newLayout = MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        pre[i].imageResource = g_txq[i].img;
        pre[i].subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        pre[i].subresourceRange.levelCount = g_txq[i].nlv;
        pre[i].subresourceRange.layerCount = 1;
        post[i].srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT; post[i].dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        post[i].srcAccessMask = MLN_ACCESS_TRANSFER_WRITE_BIT; post[i].dstAccessMask = MLN_ACCESS_SHADER_READ_BIT;
        post[i].oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; post[i].newLayout = MLN_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        post[i].imageResource = g_txq[i].img;
        post[i].subresourceRange = pre[i].subresourceRange;
        g_txq[i].cbi.srcBufferResource = g_txstg;
        cmds[i] = g_txq[i].tc;
    }
    int mode = ds_tx_mode();
    int ok = 0;
    if (mode == 2) {
        ok = 1;
        for (uint32_t i = 0; i < n && ok; i++) {
            MlnObjectGroup a = ds_tx_barrier_og(&pre[i], 1), b = ds_tx_transfer_og(&cmds[i], 1);
            if (a && b) { MlnObjectGroup ogs[2] = {a, b}; ok = ds_tx_submit_graph(d, ogs, 2); }
            else ok = 0;
            if (a) g_api.DestroyObjectGroup(d->dev, a);
            if (b) g_api.DestroyObjectGroup(d->dev, b);
            if (ok) {
                MlnObjectGroup c2 = ds_tx_barrier_og(&post[i], 1);
                if (c2) { MlnObjectGroup o[1] = {c2}; ok = ds_tx_submit_graph(d, o, 1); g_api.DestroyObjectGroup(d->dev, c2); }
                else ok = 0;
            }
        }
    } else {
        MlnObjectGroup og_pre = ds_tx_barrier_og(pre, n);
        MlnObjectGroup og_tr = og_pre ? ds_tx_transfer_og(cmds, n) : nullptr;
        MlnObjectGroup og_post = og_tr ? ds_tx_barrier_og(post, n) : nullptr;
        if (mode == 1) {
            if (og_pre && og_tr && og_post) { MlnObjectGroup a[2] = {og_pre, og_tr}; ok = ds_tx_submit_graph(d, a, 2) && ds_tx_submit_graph(d, &og_post, 1); }
        } else if (mode == 3) {
            if (og_pre) ok = ds_tx_submit_graph(d, &og_pre, 1);
            if (ok && og_tr) ok = ds_tx_submit_graph(d, &og_tr, 1);
            if (ok && og_post) ok = ds_tx_submit_graph(d, &og_post, 1);
        } else {
            if (og_pre && og_tr && og_post) { MlnObjectGroup ogs[3] = {og_pre, og_tr, og_post}; ok = ds_tx_submit_graph(d, ogs, 3); if (!ok) ok = ds_tx_submit_graph(d, ogs, 2) && ds_tx_submit_graph(d, &ogs[2], 1); }
        }
        if (og_pre) g_api.DestroyObjectGroup(d->dev, og_pre);
        if (og_tr) g_api.DestroyObjectGroup(d->dev, og_tr);
        if (og_post) g_api.DestroyObjectGroup(d->dev, og_post);
    }
    g_ds_t_texup_ns += ds_now_ns() - t0;
    g_ds_texflush_n++; g_ds_texflushed_n += n;
    if (!ok) {
        g_txflush_fail++;
        if (g_txflush_fail <= 4) dlog("shadow: texflush FAIL n=%u bytes=%u mode=%d", n, g_txstg_used, mode);
    } else {
        if (g_ds_texflush_n <= 4) dlog("shadow: texflush#%u n=%u bytes=%u ok mode=%d", g_ds_texflush_n, n, g_txstg_used, mode);
        if (g_txverify < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_TXVERIFY"); g_txverify = (e && *e && atoi(e)) ? 1 : 0; }
        if (g_txverify) for (uint32_t i = 0; i < n; i++) ds_tx_verify_one(&g_txq[i], i);
    }
    g_txq_n = 0; g_txstg_used = 0;
    g_txflush_busy = 0;
}

typedef struct DSmpKey {
    uint8_t mag, minf, mip, ws, wt, wr, cmp, multi;
    float bias, lmin, lmax;
    uint32_t border[4];  // b662: NVN border colour bits (border address modes only)
} DSmpKey;
typedef struct DSmpEntry { DSmpKey k; MlnSampler s; } DSmpEntry;
static DSmpEntry g_ds_smps[512];
static uint32_t g_ds_nsmps;
// b714: hash index over g_ds_smps (the lookup was a linear memcmp scan over up to 512 entries on every
// non-default texture binding).  Open addressing, entry index + 1 (0 = empty); rebuilt when the ring overwrites.
static uint16_t g_ds_smp_ht[2048];
static uint32_t ds_smp_hash(const DSmpKey *k) {
    const uint8_t *p = (const uint8_t *)k;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < (uint32_t)sizeof(DSmpKey); i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}
static void ds_smp_ht_insert(uint32_t idx) {
    uint32_t h = ds_smp_hash(&g_ds_smps[idx].k) & 2047u;
    for (uint32_t z = 0; z < 64; z++) {
        uint32_t i = (h + z) & 2047u;
        if (!g_ds_smp_ht[i] || g_ds_smp_ht[i] == idx + 1u) { g_ds_smp_ht[i] = (uint16_t)(idx + 1u); return; }
    }
}
static void ds_smp_ht_rebuild(void) {
    memset(g_ds_smp_ht, 0, sizeof g_ds_smp_ht);
    for (uint32_t i = 0; i < g_ds_nsmps && i < 512; i++) ds_smp_ht_insert(i);
}
static MlnSamplerAddressMode ds_wrap_mode(uint32_t w) {
    switch (w) {
        case 0: case 7: return MLN_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 1: return MLN_SAMPLER_ADDRESS_MODE_REPEAT;
        case 2: case 3: return MLN_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        case 4: case 5: return MLN_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case 6: return MLN_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        default: return MLN_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}
static MlnCompareOp ds_cmp_op(uint8_t f) {
    switch (f) {
        case 1: return MLN_COMPARE_OP_NEVER;
        case 2: return MLN_COMPARE_OP_LESS;
        case 3: return MLN_COMPARE_OP_EQUAL;
        case 4: return MLN_COMPARE_OP_LESS_OR_EQUAL;
        case 5: return MLN_COMPARE_OP_GREATER;
        case 6: return MLN_COMPARE_OP_NOT_EQUAL;
        case 7: return MLN_COMPARE_OP_GREATER_OR_EQUAL;
        default: return MLN_COMPARE_OP_ALWAYS;
    }
}
// sampler derived from the bound NVN sampler (same mapping as vk_smp_for_inner in mln_vk.c)
static MlnSampler ds_sampler_for(const DShadowTex *tb) {
    if (!tb->smp_mag_filter && !tb->smp_min_filter && !tb->smp_wrap_s && !tb->smp_wrap_t && !tb->smp_wrap_r &&
        !tb->smp_compare && tb->smp_lod_max == 0.0f && tb->smp_lod_min == 0.0f && tb->smp_lod_bias == 0.0f) {
        if (tb->levels > 1 && tb->width <= 512 && tb->height <= 512) {
            static int dbg; static void *dseen[16]; int dn = 1;
            for (int z = 0; z < dbg && z < 16; z++) if (dseen[z] == tb->ptr) { dn = 0; break; }
            if (dn && dbg < 16) { dseen[dbg++] = tb->ptr; dlog("shadow: smpbig ptr=%p default sampler lv=%u %ux%u", tb->ptr, tb->levels, tb->width, tb->height); }
        }
        return g_ds.sampler;
    }
    DSmpKey k;
    memset(&k, 0, sizeof k);
    k.mag = (uint8_t)tb->smp_mag_filter; k.minf = (uint8_t)tb->smp_min_filter; k.mip = (uint8_t)tb->smp_mip_filter;
    k.ws = (uint8_t)tb->smp_wrap_s; k.wt = (uint8_t)tb->smp_wrap_t; k.wr = (uint8_t)tb->smp_wrap_r;
    k.cmp = (uint8_t)tb->smp_compare; k.multi = tb->levels > 1 ? 1 : 0;
    k.bias = tb->smp_lod_bias; k.lmin = tb->smp_lod_min; k.lmax = tb->smp_lod_max;
    for (int bi = 0; bi < 4; bi++) k.border[bi] = tb->smp_border[bi];
    {   // b714: hash lookup (was: linear memcmp over g_ds_smps[0..g_ds_nsmps))
        uint32_t h = ds_smp_hash(&k) & 2047u;
        for (uint32_t z = 0; z < 64; z++) {
            uint16_t e = g_ds_smp_ht[(h + z) & 2047u];
            if (!e) break;
            if (memcmp(&g_ds_smps[e - 1u].k, &k, sizeof k) == 0) return g_ds_smps[e - 1u].s;
        }
    }
    MlnSamplerDescriptor sd{};
    sd.magFilter = tb->smp_mag_filter == 1 ? MLN_FILTER_LINEAR : MLN_FILTER_NEAREST;
    uint32_t mf = tb->smp_min_filter;
    sd.minFilter = (mf == 1 || mf == 3 || mf == 5) ? MLN_FILTER_LINEAR : MLN_FILTER_NEAREST;
    sd.mipmapMode = (mf == 4 || mf == 5) ? MLN_SAMPLER_MIPMAP_MODE_LINEAR : MLN_SAMPLER_MIPMAP_MODE_NEAREST;
    sd.addressModeU = ds_wrap_mode(tb->smp_wrap_s);
    sd.addressModeV = ds_wrap_mode(tb->smp_wrap_t);
    sd.addressModeW = ds_wrap_mode(tb->smp_wrap_r);
    // b662: CLAMP_TO_BORDER samplers used to leave borderColor at 0 = FLOAT_TRANSPARENT_BLACK.  The shadow compare
    // sampler (wrap 5/5/7, compare LEQUAL) clamps out-of-map taps to the border value: VK passes the NVN border colour
    // (mln_vk.c vk_smp_for_inner -> opaque white / black), MLN got transparent black = depth 0.0, so every tap outside
    // the 896x896 shadow map compared as "in shadow" -- large areas read a far darker shadow factor than VK (cloud
    // shadows turned the screen night-black).  Mirror the VK mapping.
    if (tb->smp_wrap_s == 4 || tb->smp_wrap_s == 5 || tb->smp_wrap_t == 4 || tb->smp_wrap_t == 5 ||
        tb->smp_wrap_r == 4 || tb->smp_wrap_r == 5) {
        uint32_t b0 = k.border[0], b1 = k.border[1], b2 = k.border[2], b3 = k.border[3];
        if (b0 == 0 && b1 == 0 && b2 == 0 && b3 == 0) sd.borderColor = MLN_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (b0 == 0 && b1 == 0 && b2 == 0 && b3 == 0x3F800000u) sd.borderColor = MLN_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (b0 == 0x3F800000u && b1 == 0x3F800000u && b2 == 0x3F800000u && b3 == 0x3F800000u) sd.borderColor = MLN_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else sd.borderColor = MLN_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    float minLod = tb->smp_lod_min;
    float maxLod = tb->smp_lod_max > 1000.0f ? 16.0f : tb->smp_lod_max;
    if (mf <= 1) maxLod = minLod + 0.25f;
    if (maxLod < minLod) maxLod = minLod;
    // b587: single-level images (guest textures / plain RTs) keep the [0,0] clamp (a minifying sample would pick a
    // missing mip and Maleoon native returns 0).  Multi-mip RT chains (D207 bloom pyramid, levels>1) get the real
    // LOD range clamped to the image's level count instead.
    if (tb->levels <= 1) { minLod = 0.0f; maxLod = 0.0f; }
    else {
        float hi = (float)(tb->levels - 1);
        if (maxLod > hi) maxLod = hi;
        if (minLod > hi) minLod = hi;
        if (maxLod < minLod) maxLod = minLod;
    }
    sd.minLod = minLod; sd.maxLod = maxLod; sd.mipLodBias = tb->smp_lod_bias;
    if (tb->levels > 1 && tb->width <= 512 && tb->height <= 512) {
        static int lbg; static void *lseen[24]; int lnew = 1;
        for (int z = 0; z < lbg && z < 24; z++) if (lseen[z] == tb->ptr) { lnew = 0; break; }
        if (lnew && lbg < 24) {
            lseen[lbg++] = tb->ptr;
            dlog("shadow: smpbig ptr=%p %ux%u mag=%u min=%u mip=%u wrap=%u/%u/%u lmin=%g lmax=%g bias=%g cmp=%u lv=%u -> lod=%g..%g mipmode=%d",
                 tb->ptr, tb->width, tb->height, (unsigned)tb->smp_mag_filter, (unsigned)tb->smp_min_filter, (unsigned)tb->smp_mip_filter,
                 (unsigned)tb->smp_wrap_s, (unsigned)tb->smp_wrap_t, (unsigned)tb->smp_wrap_r,
                 tb->smp_lod_min, tb->smp_lod_max, tb->smp_lod_bias, (unsigned)tb->smp_compare, tb->levels,
                 sd.minLod, sd.maxLod, (int)sd.mipmapMode);
        }
    }
    if (tb->smp_compare) { sd.compareEnable = 1; sd.compareOp = ds_cmp_op(k.cmp); }
    // b665: compare-sampler A/B probe (LARECOMP_MLN_DIRECT_CMPX=always|never|nearest): checks whether Maleoon's
    // shadow compare+filter behaves like VK's (always -> all lit; never -> all shadowed; nearest -> no PCF filter).
    if (sd.compareEnable) {
        static int cmpx = -1;
        if (cmpx < 0) {
            const char *e = getenv("LARECOMP_MLN_DIRECT_CMPX");
            cmpx = 0;
            if (e && *e) {
                if (!strcmp(e, "always")) cmpx = 1;
                else if (!strcmp(e, "never")) cmpx = 2;
                else if (!strcmp(e, "nearest")) cmpx = 3;
            }
            if (cmpx) dlog("shadow: cmpx mode=%d", cmpx);
        }
        if (cmpx == 1) sd.compareOp = MLN_COMPARE_OP_ALWAYS;
        else if (cmpx == 2) sd.compareOp = MLN_COMPARE_OP_NEVER;
        else if (cmpx == 3) { sd.magFilter = MLN_FILTER_NEAREST; sd.minFilter = MLN_FILTER_NEAREST; }
    }
    DS_STEP("CreateSampler mag=%u min=%u mip=%u wrap=%u/%u/%u", k.mag, k.minf, k.mip, k.ws, k.wt, k.wr);
    MlnSampler s = g_api.CreateSampler(g_ds.ctx.dev, &sd);
    if (!s) return g_ds.sampler;
    // b661 trace (LARECOMP_MLN_DIRECT_SHTRACE): every compare sampler actually created, with the NVN compare func
    if (sd.compareEnable) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_SHTRACE");
        if (e && *e && atoi(e))
            dlog("shadow: cmpsmp ptr=%p cmp=%u op=%d mag=%u min=%u mip=%u wrap=%u/%u/%u multi=%u lmin=%g lmax=%g border=%08x,%08x,%08x,%08x bc=%d lod=%g..%g s=%p",
                 tb->ptr, (unsigned)k.cmp, (int)sd.compareOp, (unsigned)k.mag, (unsigned)k.minf, (unsigned)k.mip,
                 (unsigned)k.ws, (unsigned)k.wt, (unsigned)k.wr, (unsigned)k.multi, k.lmin, k.lmax,
                 k.border[0], k.border[1], k.border[2], k.border[3], (int)sd.borderColor, sd.minLod, sd.maxLod, (void *)s);
    }
    // b662: the 32-entry sampler cache filled up during gameplay and every later miss created a brand-new MlnSampler
    // (the shadow compare sampler alone was created ~16000 times in 150 s).  Cache up to 512, ring-overwrite past that.
    if (g_ds_nsmps < 512) {
        g_ds_smps[g_ds_nsmps].k = k; g_ds_smps[g_ds_nsmps].s = s;
        ds_smp_ht_insert(g_ds_nsmps);  // b714
        g_ds_nsmps++;
        if (g_ds_nsmps <= 32)
            dlog("shadow: smp#%u mag=%u min=%u mip=%u wrap=%u/%u/%u lod=%g..%g bias=%g cmp=%u v=%p",
                 g_ds_nsmps, k.mag, k.minf, k.mip, k.ws, k.wt, k.wr, sd.minLod, sd.maxLod, sd.mipLodBias, k.cmp, (void *)s);
    } else {
        static uint32_t wr;
        g_ds_smps[wr].k = k; g_ds_smps[wr].s = s; wr = (wr + 1) % 512;
        ds_smp_ht_rebuild();  // b714: the overwritten slot's old key must leave the hash
    }
    return s;
}

// b491: decode a guest texture into the tight (row-major) staging buffer the image upload takes.
// Linear (CPU-written) textures - flags 0x10/0x40 or target 10, the same rule as mln_vk.c's Vulkan uploader -
// are read as pitched rows; everything else is Tegra block-linear and gets deswizzled first.  BOTW's font glyph
// atlas is 2048x4096 R8 flags=0x14 stride=2048: deswizzling it as block-linear scrambled every glyph (b490 dump:
// content only inside 128-row blocks, 3-byte-stretched shapes, UV rect empty), which is why the text FS sampled
// alpha 0 and discarded.
static uint8_t *ds_load_tight(const DShadowTex *tb, uint32_t *pw, uint32_t *ph, uint32_t *prowbytes, MlnFormat *pfmt,
                              int *pmode, int *pout_bpp, int *pdec_bc, uint32_t level = 0) {
    uint32_t w = tb->width, h = tb->height;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    MlnFormat fmt = MLN_FORMAT_UNDEFINED; uint32_t out_bpp = 0;
    int mode = ds_tex_format(tb->tformat, &fmt, &out_bpp);
    const TFormatInfo *fi = nvn_format_info(tb->tformat);
    if (!w || !h || !tb->data_addr || mode < 0 || !fi || !fi->bpb) {
        if (g_ds.stat_tex_skip < 16) dlog("shadow: texskip ptr=%p fmt=%x %ux%u data=%llx", tb->ptr, tb->tformat, tb->width, tb->height, (unsigned long long)tb->data_addr);
        g_ds.stat_tex_skip++;
        return nullptr;
    }
    int linear = ((tb->flags & 0x50) != 0 || tb->target == 10) && tb->depth <= 1 && (mode == DS_DEC_RAW || mode == DS_DEC_RGB8);
    if (linear && level) return nullptr;  // b620: CPU-written linear textures keep the level-0-only path

    uint32_t src_pitch = 0, src_rows = 0, t_wb = 0, t_hb = 0, lin_pitch = 0;
    uint64_t lin_readable = 0;
    uint8_t *blocks = nullptr;
    if (linear) {
        uint64_t rb0 = (uint64_t)w * fi->bpb;
        uint64_t pitch = ((tb->flags & 0x10) && tb->stride) ? (uint64_t)tb->stride : rb0;
        if (pitch < rb0) pitch = rb0;
        if (rb0 * h > (64ull << 20)) { g_ds.stat_tex_skip++; return nullptr; }
        uint64_t span = pitch * (h - 1) + rb0;
        lin_readable = tb->data_size && span > tb->data_size ? tb->data_size : span;
        blocks = (uint8_t *)calloc(1, (size_t)(rb0 * h));
        if (!blocks) return nullptr;
        const uint8_t *src = (const uint8_t *)(uintptr_t)tb->data_addr;
        for (uint32_t y = 0; y < h; y++) {
            uint64_t ro = (uint64_t)y * pitch;
            if (ro >= lin_readable || ro + rb0 > lin_readable) break;
            memcpy(blocks + (uint64_t)y * rb0, src + ro, (size_t)rb0);
        }
        lin_pitch = (uint32_t)pitch;
        src_pitch = (uint32_t)rb0; src_rows = h;
    } else {
        // guest textures are Tegra block-linear: deswizzle the requested level (level 0 / layer 0 for the old callers)
        TTexLayout tl{};
        tl.width = w; tl.height = h; tl.depth = 1; tl.layers = 1;
        tl.levels = (level || tb->levels > 1) ? tb->levels : 1;  // b620: level offsets need the guest level count
        tl.fmt = fi;
        if (tb->block_height_log2) tl.block_height_log2 = tb->block_height_log2;
        if (tb->block_depth_log2) tl.block_depth_log2 = tb->block_depth_log2;
        tegra_layout_init(&tl);
        if (tb->block_height_log2) tl.block_height_log2 = tb->block_height_log2;
        if (tb->block_depth_log2) tl.block_depth_log2 = tb->block_depth_log2;
        uint64_t lsize = tegra_layer_size(&tl);
        TLevelLayout ll = tegra_level(&tl, level);
        if (level) { w = ll.w; h = ll.h; }
        uint64_t blocks_bytes = (uint64_t)ll.wb * fi->bpb * ll.hb;
        if (!lsize || !ll.wb || !ll.hb || !blocks_bytes || ll.offset + blocks_bytes > tb->data_size || blocks_bytes > (64ull << 20)) {
            if (g_ds.stat_tex_skip < 16) dlog("shadow: texskip ptr=%p fmt=%x %ux%u wb=%u hb=%u bpb=%u lsize=%llu size=%llu lv=%u", tb->ptr, tb->tformat, w, h, ll.wb, ll.hb, (unsigned)fi->bpb, (unsigned long long)lsize, (unsigned long long)tb->data_size, level);
            g_ds.stat_tex_skip++;
            return nullptr;
        }
        blocks = (uint8_t *)malloc((size_t)blocks_bytes);
        if (!blocks) return nullptr;
        const uint8_t *src = (const uint8_t *)(uintptr_t)tb->data_addr + ll.offset;
        tegra_deswizzle(src, blocks, ll.wb, ll.hb, 1, fi->bpb, ll.block_height_log2, ll.block_depth_log2);
        src_pitch = ll.wb * fi->bpb; src_rows = ll.hb; t_wb = ll.wb; t_hb = ll.hb;
    }
    uint32_t rowbytes = w * out_bpp;
    uint8_t *tight = (uint8_t *)malloc((size_t)rowbytes * h);
    if (!tight) { free(blocks); return nullptr; }
    if (mode == DS_DEC_RAW) {
        for (uint32_t y = 0; y < h && y < src_rows; y++) memcpy(tight + (uint64_t)y * rowbytes, blocks + (uint64_t)y * src_pitch, rowbytes);
    } else if (mode == DS_DEC_RGB8) {
        for (uint32_t y = 0; y < h && y < src_rows; y++) {
            const uint8_t *s = blocks + (uint64_t)y * src_pitch;
            uint8_t *o = tight + (uint64_t)y * rowbytes;
            for (uint32_t x = 0; x < w; x++) { o[x*4+0] = s[x*3+0]; o[x*4+1] = s[x*3+1]; o[x*4+2] = s[x*3+2]; o[x*4+3] = 0xff; }
        }
    } else {
        ds_bc_decode(mode, blocks, t_wb, t_hb, w, h, tight);
    }
    free(blocks);
    if (out_bpp == 4) {
        // b634: LARECOMP_MLN_DIRECT_DUMPTEX=1 dumps decoded BC1/BC3 (RGBA8) level-0 textures (128..512px) as PPM
        static int dtxm4 = -1;
        if (dtxm4 < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_DUMPTEX"); dtxm4 = (e && *e && atoi(e)) ? 1 : 0; }
        if (dtxm4 && level == 0 && w >= 128 && w <= 512 && h >= 128 && h <= 512) {
            static void *dtseen4[128]; static int dtn4;
            int known = 0;
            for (int z = 0; z < dtn4; z++) if (dtseen4[z] == tb->ptr) { known = 1; break; }
            if (!known && dtn4 < 128) {
                dtseen4[dtn4++] = tb->ptr;
                const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
                if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
                char pth[512];
                snprintf(pth, sizeof pth, "%s/mln_direct_tx4_%02d_%ux%u_f%x.ppm", dir, dtn4, w, h, tb->tformat);
                FILE *tf = fopen(pth, "wb");
                if (tf) fprintf(tf, "P6\n%u %u\n255\n", w, h);
                for (uint64_t q = 0; q < (uint64_t)w * h; q++) {
                    const uint8_t *px = tight + q * 4;
                    if (tf) { uint8_t o[3] = { px[0], px[1], px[2] }; fwrite(o, 1, 3, tf); }
                }
                if (tf) fclose(tf);
                dlog("shadow: txdump4#%d ptr=%p fmt=%x %ux%u lv=%u path=%s", dtn4, tb->ptr, tb->tformat, w, h, tb->levels, pth);
            }
        }
    }
    if (out_bpp == 8 || out_bpp == 16) {
        // b632: LARECOMP_MLN_DIRECT_DUMPTEX=1 also dumps RGBA16_UNORM (fmt 0x2A) / RGBA32F (fmt 0x2E) level-0 textures
        // as compressed-tone PPM (x/(1+|x|)), to check whether the foliage t1/t3 samples are decoded correctly.
        static int dtxm2 = -1;
        if (dtxm2 < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_DUMPTEX"); dtxm2 = (e && *e && atoi(e)) ? 1 : 0; }
        if (dtxm2 && level == 0 && w >= 128 && w <= 512 && h >= 128 && h <= 512) {
            static void *dtseen2[128]; static int dtn2;
            int known = 0;
            for (int z = 0; z < dtn2; z++) if (dtseen2[z] == tb->ptr) { known = 1; break; }
            if (!known && dtn2 < 128) {
                dtseen2[dtn2++] = tb->ptr;
                const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
                if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
                char pth[512];
                snprintf(pth, sizeof pth, "%s/mln_direct_txp%02d_%ux%u_f%x.ppm", dir, dtn2, w, h, tb->tformat);
                FILE *tf = fopen(pth, "wb");
                float mn = 1e30f, mx = -1e30f; uint32_t nan_ct = 0, wh = 0;
                if (tf) fprintf(tf, "P6\n%u %u\n255\n", w, h);
                for (uint64_t q = 0; q < (uint64_t)w * h; q++) {
                    float r, g, b;
                    if (out_bpp == 8) {
                        const uint16_t *p = (const uint16_t *)(tight + q * 8);
                        r = p[0] / 65535.0f; g = p[1] / 65535.0f; b = p[2] / 65535.0f;
                    } else {
                        const float *p = (const float *)(tight + q * 16);
                        r = p[0]; g = p[1]; b = p[2];
                        if (!(r == r) || !(g == g) || !(b == b)) { nan_ct++; r = g = b = 0; }
                    }
                    if (r < mn) mn = r;
                    if (r > mx) mx = r;
                    if (r > 0.99f && g > 0.99f && b > 0.99f) wh++;
                    float rr = r / (1.0f + fabsf(r)), gg = g / (1.0f + fabsf(g)), bb = b / (1.0f + fabsf(b));
                    uint8_t px[3] = { (uint8_t)(rr <= 0 ? 0 : rr * 255.0f), (uint8_t)(gg <= 0 ? 0 : gg * 255.0f), (uint8_t)(bb <= 0 ? 0 : bb * 255.0f) };
                    if (tf) fwrite(px, 1, 3, tf);
                }
                if (tf) fclose(tf);
                dlog("shadow: txdumpp#%d ptr=%p fmt=%x %ux%u lv=%u min=%g max=%g nan=%u white=%u/%u path=%s", dtn2, tb->ptr, tb->tformat, w, h, tb->levels, mn, mx, nan_ct, wh, w * h, pth);
            }
        }
    }
    if (out_bpp == 1) {
        // single-channel source (R8 / BC4): expand to RGBA8 with the NVN component swizzle baked in.
        // A component-swizzled view over MLN_FORMAT_R8_UNORM sampled as zero on native Maleoon.
        {
            uint32_t nz = 0, mx = 0;
            for (uint64_t q = 0; q < (uint64_t)w * h; q++) if (tight[q]) { nz++; if (tight[q] > mx) mx = tight[q]; }
            static int ndata;
            if (ndata < 24) { ndata++; dlog("shadow: texdata#%d ptr=%p fmt=%x %ux%u nz=%u/%u max=%u linear=%d", ndata, tb->ptr, tb->tformat, w, h, nz, w * h, mx, linear); }
        }
        {   // b623: LARECOMP_MLN_DIRECT_DUMPTEX=1 dumps decoded single-channel level-0 textures (<=512px) as PGM + stats
            static int dtxm = -1;
            if (dtxm < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_DUMPTEX"); dtxm = (e && *e && atoi(e)) ? 1 : 0; }
            if (dtxm && level == 0 && w >= 8 && w <= 512 && h >= 8 && h <= 512) {   // b652: include the 8x8 solid/gradient textures
                static void *dtseen[128]; static int dtn;
                int known = 0;
                for (int z = 0; z < dtn; z++) if (dtseen[z] == tb->ptr) { known = 1; break; }
                if (!known && dtn < 128) {
                    dtseen[dtn++] = tb->ptr;
                    const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
                    if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
                    char pth[512];
                    snprintf(pth, sizeof pth, "%s/mln_direct_tx%02d_%ux%u_f%x.pgm", dir, dtn, w, h, tb->tformat);
                    FILE *tf = fopen(pth, "wb");
                    if (tf) {
                        fprintf(tf, "P5\n%u %u\n255\n", w, h);
                        for (uint32_t y = 0; y < h; y++) fwrite(tight + (uint64_t)y * rowbytes, 1, w, tf);
                        fclose(tf);
                    }
                    uint32_t ge128 = 0;
                    for (uint64_t q = 0; q < (uint64_t)w * h; q++) if (tight[q] >= 128) ge128++;
                    dlog("shadow: txdump#%d ptr=%p fmt=%x %ux%u swz=%u,%u,%u,%u lv=%u ge128=%u/%u path=%s", dtn, tb->ptr, tb->tformat, w, h,
                         tb->swz[0], tb->swz[1], tb->swz[2], tb->swz[3], tb->levels, ge128, w * h, pth);
                }
            }
        }
        uint8_t c[4];
        for (int i = 0; i < 4; i++) c[i] = tb->swz[i] <= 5 ? (uint8_t)tb->swz[i] : (uint8_t)(2 + i);
        if (!(c[0] || c[1] || c[2] || c[3])) { c[0] = 2; c[1] = 3; c[2] = 4; c[3] = 5; }
        uint32_t rb4 = w * 4;
        uint8_t *rgba = (uint8_t *)malloc((size_t)rb4 * h);
        if (!rgba) { free(tight); return nullptr; }
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t *s = tight + (uint64_t)y * rowbytes;
            uint8_t *o = rgba + (uint64_t)y * rb4;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t v = s[x];
                uint8_t src[6] = {0, 255, v, 0, 0, 255};  // zero, one, R, G, B, A
                for (int i = 0; i < 4; i++) o[x * 4 + i] = src[c[i]];
            }
        }
        free(tight); tight = rgba; rowbytes = rb4;
        {   // b489: dump the swizzle-baked single-channel atlas (RGBA8: RGB=255, A=source) once for offline verification
            static int adump_n;
            if (adump_n < 2 && w >= 1024 && h >= 1024) {
                adump_n++;
                const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
                if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
                char pth[512];
                snprintf(pth, sizeof pth, "%s/mln_direct_atlas%u_%ux%u.pgm", dir, adump_n, w, h);
                FILE *af = fopen(pth, "wb");
                if (af) {
                    fprintf(af, "P5\n%u %u\n255\n", w, h);
                    for (uint64_t q = 0; q < (uint64_t)w * h; q++) fputc(tight[q * 4 + 3], af);
                    fclose(af);
                    dlog("shadow: atlasdump %s ptr=%p fmt=%x %ux%u linear=%d", pth, tb->ptr, tb->tformat, w, h, linear);
                }
            }
        }
        fmt = MLN_FORMAT_R8G8B8A8_UNORM; out_bpp = 4; mode = -2;
    }
    (void)lin_pitch; (void)lin_readable;
    *pw = w; *ph = h; *prowbytes = rowbytes; *pfmt = fmt; *pmode = mode; *pout_bpp = out_bpp;
    *pdec_bc = (mode >= DS_DEC_BC1 && mode <= DS_DEC_BC5) ? 1 : 0;
    return tight;
}

// b614: 3D guest texture (NVN target 2) -> tight w*bpp rows over all depth slices, level 0.
// Same Tegra layout the Vulkan path uses (tegra_layout_init tiles 3D volumes in depth only: block_height_log2 = 0,
// block_depth_log2 = pick_tile(depth*1.5)).  Only uncompressed raw decodes are handled (BOTW's sky scattering LUT
// is 256x32x16 RGBA16F = fmt 0x29); anything else is skipped and left to the old 2D path.
static uint8_t *ds_load_tight_3d(const DShadowTex *tb, uint32_t *pw, uint32_t *ph, uint32_t *pd, uint32_t *prowbytes,
                                 MlnFormat *pfmt, int *pmode, int *pout_bpp) {
    uint32_t w = tb->width, h = tb->height, dep = tb->depth;
    if (w > 2048) w = 2048;
    if (h > 2048) h = 2048;
    if (dep > 2048) dep = 2048;
    MlnFormat fmt = MLN_FORMAT_UNDEFINED; uint32_t out_bpp = 0;
    int mode = ds_tex_format(tb->tformat, &fmt, &out_bpp);
    const TFormatInfo *fi = nvn_format_info(tb->tformat);
    if (!w || !h || dep <= 1 || !tb->data_addr || mode != DS_DEC_RAW || !fi || !fi->bpb || fi->bw != 1 || fi->bh != 1) {
        if (g_ds.stat_tex_skip < 16) dlog("shadow: texskip3d ptr=%p fmt=%x %ux%ux%u mode=%d data=%llx", tb->ptr, tb->tformat, tb->width, tb->height, tb->depth, mode, (unsigned long long)tb->data_addr);
        g_ds.stat_tex_skip++;
        return nullptr;
    }
    TTexLayout tl{};
    tl.width = w; tl.height = h; tl.depth = dep; tl.layers = 1; tl.levels = 1; tl.fmt = fi;
    tegra_layout_init(&tl);
    if (tb->block_height_log2) tl.block_height_log2 = tb->block_height_log2;
    if (tb->block_depth_log2) tl.block_depth_log2 = tb->block_depth_log2;
    uint64_t lsize = tegra_layer_size(&tl);
    TLevelLayout ll = tegra_level(&tl, 0);
    uint32_t lvd = ll.d ? ll.d : 1;
    uint64_t srow = (uint64_t)ll.wb * fi->bpb;  // one linear slice row (wb = w for uncompressed)
    uint64_t blocks_bytes = srow * ll.hb * lvd;
    if (!lsize || !ll.wb || !ll.hb || !blocks_bytes || ll.offset + blocks_bytes > tb->data_size || blocks_bytes > (64ull << 20) || lvd != dep) {
        if (g_ds.stat_tex_skip < 16) dlog("shadow: texskip3d ptr=%p fmt=%x %ux%ux%u wb=%u hb=%u d=%u bpb=%u lsize=%llu size=%llu", tb->ptr, tb->tformat, w, h, dep, ll.wb, ll.hb, lvd, (unsigned)fi->bpb, (unsigned long long)lsize, (unsigned long long)tb->data_size);
        g_ds.stat_tex_skip++;
        return nullptr;
    }
    uint8_t *lin = (uint8_t *)malloc((size_t)blocks_bytes);
    if (!lin) return nullptr;
    const uint8_t *src = (const uint8_t *)(uintptr_t)tb->data_addr + ll.offset;
    tegra_deswizzle(src, lin, ll.wb, ll.hb, lvd, fi->bpb, ll.block_height_log2, ll.block_depth_log2);
    uint32_t rowbytes = w * out_bpp;
    uint8_t *tight = nullptr;
    if (srow == (uint64_t)rowbytes) {
        tight = lin;  // already tightly packed (uncompressed: wb == w)
    } else {
        tight = (uint8_t *)malloc((size_t)rowbytes * h * dep);
        if (tight) {
            for (uint32_t z = 0; z < dep; z++)
                for (uint32_t y = 0; y < h; y++)
                    memcpy(tight + ((uint64_t)z * h + y) * rowbytes, lin + ((uint64_t)z * ll.hb + y) * srow, rowbytes);
        }
        free(lin);
        if (!tight) return nullptr;
    }
    *pw = w; *ph = h; *pd = dep; *prowbytes = rowbytes; *pfmt = fmt; *pmode = mode; *pout_bpp = out_bpp;
    return tight;
}

static uint64_t ds_fnv64(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

// b491: dynamic refresh for CPU-written linear textures (the vk path's b96): the guest writes glyphs / height
// tiles into the storage between frames (and between draws), so the snapshot taken at first bind goes stale.
// Re-decode the source and re-upload into the existing image when the content hash changes.
} extern "C" int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now); namespace {  // overlay exec.c: page write tracking

// b512: the loading-screen frame spent 1.4s/frame in here: the 2048x4096 glyph atlas (R8 -> RGBA expanded, 32MB)
// was re-decoded + FNV-hashed on EVERY bind (16 binds/frame).  Now the refresh is gated by OS page-write tracking
// (same facility as the Vulkan path's vk_tex_refresh_dyn); only when the guest actually wrote pages do we re-hash.
static void ds_refresh_tex(const DShadowTex *tb, DTex *e) {
    if (e->wgen && e->track_len) {
        uint32_t now = 0;
        int ch = vk_pages_changed(e->track_addr, e->track_len, e->wgen, &now);
        if (ch == 0) return;
        if (ch > 0) e->wgen = now; else e->wgen = 0;
    } else {
        if (e->last_chk_frame == g_ds.cur_frame) return;  // fallback throttle: once per frame
        e->last_chk_frame = g_ds.cur_frame;
    }
    uint64_t dq0 = ds_now_ns();
    uint32_t w, h, rowbytes; int obpp; MlnFormat fmt; int mode, bc;
    uint8_t *tight = ds_load_tight(tb, &w, &h, &rowbytes, &fmt, &mode, &obpp, &bc);
    if (!tight) return;
    if (w != e->w || h != e->h || fmt != e->fmt) { free(tight); return; }
    uint64_t hs = ds_fnv64(tight, (uint64_t)rowbytes * h);
    if (hs != e->hash) {
        int ok = ds_upload_image_data(&g_ds.ctx, e->img, w, h, rowbytes, tight);
        if (ok) {
            e->hash = hs;
            dlog("shadow: texrefresh ptr=%p fmt=%x %ux%u hash=%016llx", tb->ptr, tb->tformat, w, h, (unsigned long long)hs);
        }
    }
    g_ds_dynchk_n++;
    g_ds_dynchk_bytes += (uint64_t)rowbytes * h;
    g_ds_t_dynchk_ns += ds_now_ns() - dq0;
    free(tight);
}

static DTex *ds_get_tex(const DShadowTex *tb) {
    if (!tb || !tb->valid || !tb->ptr) return nullptr;
    uint64_t tu0 = ds_now_ns();
    {   // b644: LUT fast path (see ds_lut_slot)
        uint32_t h = ds_lut_slot(tb->ptr);
        if (g_tex_lut[h].key == tb->ptr) {
            int32_t ix = g_tex_lut[h].idx;
            if (ix >= 0 && ix < (int32_t)g_ds.ntexs && g_ds.texs[ix].key == tb->ptr) {
                DTex *e = &g_ds.texs[ix];
                if (e->dyn) ds_refresh_tex(tb, e);
                return e;
            }
        }
    }
    for (uint32_t i = 0; i < g_ds.ntexs; i++)
        if (g_ds.texs[i].key == tb->ptr) {
            DTex *e = &g_ds.texs[i];
            if (e->dyn) ds_refresh_tex(tb, e);
            { uint32_t h = ds_lut_slot(tb->ptr); g_tex_lut[h].key = tb->ptr; g_tex_lut[h].idx = (int32_t)i; }
            return e;
        }
    // b614: 3D guest texture (NVN target 2, depth > 1) -> real MLN_IMAGE_TYPE_3D image + 3D view
    if (tb->target == 2 && tb->depth > 1) {
        uint32_t w3 = 0, h3 = 0, d3 = 0, rowbytes3 = 0; int obpp3 = 0; MlnFormat fmt3 = MLN_FORMAT_UNDEFINED; int mode3 = 0;
        uint8_t *tight3 = ds_load_tight_3d(tb, &w3, &h3, &d3, &rowbytes3, &fmt3, &mode3, &obpp3);
        if (tight3) {
            D *d = &g_ds.ctx;
            MlnDeviceMemory mem3 = nullptr; MlnResourceView view3 = nullptr;
            MlnResource img3 = ds_make_image3d(w3, h3, d3, fmt3, MLN_IMAGE_USAGE_SAMPLED_BIT | MLN_IMAGE_USAGE_TRANSFER_DST_BIT,
                                               MLN_IMAGE_ASPECT_COLOR_BIT, &mem3, &view3);
            int ok3 = (img3 && view3) ? ds_upload_image_box(d, img3, w3, h3, d3, rowbytes3, tight3) : 0;
            uint64_t th3 = ok3 ? ds_fnv64(tight3, (uint64_t)rowbytes3 * h3 * d3) : 0;
            free(tight3);
            if (ok3 && img3 && view3) {
                if (g_ds.ntexs == g_ds.captexs) {
                    uint32_t nc = g_ds.captexs ? g_ds.captexs * 2 : 32;
                    DTex *nt = (DTex *)realloc(g_ds.texs, (size_t)nc * sizeof(DTex));
                    if (nt) { g_ds.texs = nt; g_ds.captexs = nc; }
                }
                if (g_ds.ntexs < g_ds.captexs) {
                    DTex *e = &g_ds.texs[g_ds.ntexs++];
                    memset(e, 0, sizeof *e);
                    e->key = tb->ptr; e->img = img3; e->mem = mem3; e->view = view3; e->w = w3; e->h = h3; e->d = d3;
                    e->fmt = fmt3; e->tformat = tb->tformat; e->swzbaked = 1; e->hash = th3; e->dyn = 0;
                    g_ds.stat_tex_up++;
                    dlog("shadow: tex3d#%u ptr=%p fmt=%x->%d %ux%ux%u mode=%d rowbytes=%u hash=%016llx view=%p",
                         g_ds.stat_tex_up, tb->ptr, tb->tformat, (int)fmt3, w3, h3, d3, mode3, rowbytes3, (unsigned long long)th3, (void *)view3);
                    return e;
                }
                g_api.DestroyResource(d->dev, img3); g_api.FreeMemory(d->dev, mem3);
                return nullptr;
            }
            if (img3) g_api.DestroyResource(d->dev, img3);
            if (mem3) g_api.FreeMemory(d->dev, mem3);
            dlog("shadow: tex3d FAIL ptr=%p fmt=%x %ux%ux%u ok=%d", tb->ptr, tb->tformat, w3, h3, d3, ok3);
        }
    }
    uint32_t w = 0, h = 0, rowbytes = 0; int obpp = 0; MlnFormat fmt = MLN_FORMAT_UNDEFINED; int mode = 0, bc = 0;
    uint8_t *tight = ds_load_tight(tb, &w, &h, &rowbytes, &fmt, &mode, &obpp, &bc);
    if (!tight) return nullptr;
    (void)obpp; (void)bc;
    D *d = &g_ds.ctx;
    // b620: guest mip chain (BOTW textures carry 4..11 levels).  The old path uploaded level 0 only into a
    // single-level image, so minified samples read raw level-0 texels: alpha-tested foliage produced per-texel
    // speckle holes and grass/terrain aliased.  Decode every level and upload the whole chain (the VK path does the
    // same in mln_vk.c b222).
    uint32_t nlv = 1;
    uint8_t *lvd[DS_IMG_MAX_LEVELS]; uint32_t lvw[DS_IMG_MAX_LEVELS], lvh[DS_IMG_MAX_LEVELS], lvrb[DS_IMG_MAX_LEVELS];
    lvd[0] = tight; lvw[0] = w; lvh[0] = h; lvrb[0] = rowbytes;
    if (tb->levels > 1 && tb->layers <= 1 && tb->depth <= 1 && tb->target != 2) {
        uint32_t cap = tb->levels;
        if (cap > DS_IMG_MAX_LEVELS) cap = DS_IMG_MAX_LEVELS;
        for (uint32_t lv = 1; lv < cap; lv++) {
            uint32_t w2 = 0, h2 = 0, rb2 = 0; int ob2 = 0, md2 = 0, bc2 = 0; MlnFormat f2 = MLN_FORMAT_UNDEFINED;
            uint8_t *t2 = ds_load_tight(tb, &w2, &h2, &rb2, &f2, &md2, &ob2, &bc2, lv);
            uint32_t ew = (w >> lv) ? (w >> lv) : 1, eh = (h >> lv) ? (h >> lv) : 1;
            if (!t2 || f2 != fmt || w2 != ew || h2 != eh) { if (t2) free(t2); break; }
            lvd[nlv] = t2; lvw[nlv] = w2; lvh[nlv] = h2; lvrb[nlv] = rb2; nlv++;
        }
    }
    dlog("shadow: texup#%u begin ptr=%p fmt=%x->%d mode=%d %ux%ux%u flags=%x target=%u stride=%u lin=%d lv=%u/%u", g_ds.stat_tex_up + 1, tb->ptr, tb->tformat,
         (int)fmt, mode, w, h, tb->depth, tb->flags, tb->target, tb->stride, (tb->flags & 0x50) != 0 || tb->target == 10, nlv, tb->levels);
    MlnDeviceMemory mem = nullptr; MlnResourceView view = nullptr;
    MlnResource img = ds_make_image(w, h, fmt, MLN_IMAGE_USAGE_SAMPLED_BIT | MLN_IMAGE_USAGE_TRANSFER_DST_BIT,
                                    MLN_IMAGE_ASPECT_COLOR_BIT, &mem, &view, nlv, 1);
    int ok = 0;
    if (img && view) {
        if (nlv > 1) {
            MlnResourceView vf = ds_make_tex_view_mips(img, fmt, nlv);
            if (vf) view = vf;  // full-mip view for sampling (level-0 view from ds_make_image stays unused)
        }
        // b715: deferred + batched in ds_tex_flush(); LARECOMP_MLN_DIRECT_TXSYNC=1 falls back to the old synchronous
        // per-texture upload (two submit+wait each) for A/B on device.
        static int txsync = -1;
        if (txsync < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_TXSYNC"); txsync = (e && *e && atoi(e)) ? 1 : 0; }
        ok = txsync ? ds_upload_image_mips(d, img, nlv, lvd, lvw, lvh, lvrb) : ds_tex_stage(img, nlv, lvd, lvw, lvh, lvrb);
    }
    for (uint32_t lv = 1; lv < nlv; lv++) free(lvd[lv]);
    // b715: the content hash is only ever read back by ds_refresh_tex() for CPU-written (dyn) textures; for the
    // ~1300 static game textures the FNV-64 pass over the full level 0 (up to 4 MB each) was pure waste.
    int isdyn = ((tb->flags & 0x10) != 0 && tb->depth <= 1) ? 1 : 0;
    uint64_t thash = (ok && isdyn) ? ds_fnv64(tight, (uint64_t)rowbytes * h) : 0;
    free(tight);
    if (!ok || !img || !view) {
        dlog("shadow: texup FAIL ptr=%p fmt=%x %ux%u ok=%d", tb->ptr, tb->tformat, w, h, ok);
        if (img) g_api.DestroyResource(d->dev, img);
        if (mem) g_api.FreeMemory(d->dev, mem);
        return nullptr;
    }
    if (g_ds.ntexs == g_ds.captexs) {
        uint32_t nc = g_ds.captexs ? g_ds.captexs * 2 : 32;
        DTex *nt = (DTex *)realloc(g_ds.texs, (size_t)nc * sizeof(DTex));
        if (!nt) { g_api.DestroyResource(d->dev, img); g_api.FreeMemory(d->dev, mem); return nullptr; }
        g_ds.texs = nt; g_ds.captexs = nc;
    }
    DTex *e = &g_ds.texs[g_ds.ntexs++];
    memset(e, 0, sizeof *e);
    e->key = tb->ptr; e->img = img; e->mem = mem; e->view = view; e->w = w; e->h = h; e->fmt = fmt;
    e->levels = nlv;
    e->tformat = tb->tformat; e->nswzv = 0; e->swzbaked = (mode == -2) ? 1 : 0;
    e->hash = thash; e->dyn = (uint8_t)isdyn;
    if (e->dyn) {  // b512: arm page-write tracking on the guest storage of this CPU-written texture
        const TFormatInfo *fi2 = nvn_format_info(tb->tformat);
        uint32_t bpb2 = (fi2 && fi2->bpb) ? fi2->bpb : 1;
        uint64_t rb02 = (uint64_t)tb->width * bpb2;
        uint64_t pitch2 = (tb->stride && tb->stride >= rb02) ? (uint64_t)tb->stride : rb02;
        uint64_t len2 = tb->height > 1 ? pitch2 * (tb->height - 1) + rb02 : rb02;
        if (tb->data_size && len2 > tb->data_size) len2 = tb->data_size;
        e->track_addr = tb->data_addr; e->track_len = len2;
        uint32_t now2 = 0;
        int q = vk_pages_changed(e->track_addr, e->track_len, 0xFFFFFFFFu, &now2);
        e->wgen = q >= 0 ? now2 : 0;
        dlog("shadow: dyntrack ptr=%p addr=%llx len=%llu wgen=%u q=%d", tb->ptr, (unsigned long long)e->track_addr,
             (unsigned long long)e->track_len, e->wgen, q);
    }
    g_ds.stat_tex_up++;
    dlog("shadow: texup#%u ptr=%p fmt=%x->%d mode=%d %ux%u ok hash=%016llx dyn=%u lv=%u ms=%.2f", g_ds.stat_tex_up, tb->ptr, tb->tformat, (int)fmt, mode, w, h,
         (unsigned long long)thash, (unsigned)e->dyn, nlv, (double)(ds_now_ns() - tu0) / 1e6);
    return e;
}

// NVN component swizzle (0=zero,1=one,2..5=rgba) -> Maleoon MlnComponentSwizzle (ZERO=1,ONE=2,R=3,G=4,B=5,A=6)
static int ds_fmt_alpha_one(uint32_t f) {
    return f == 0x19 || f == 0x37 || f == 0x6D || f == 0x71 || f == 0x76 || f == 0x98 || f == 0x9A || f == 0x9B;
}
// b481: array view (2D_ARRAY, layerCount 1) of an existing layer-1 image.  The font FS (28d0b545) declares
// sampler2DArray; on Maleoon a 2D view bound to an array sampler reads zero (every glyph is discarded by its
// "tex.a <= 0" test).  The Vulkan MLN path fixed the same thing in b98 (vk_tex_arr_view).  Optional component swizzle
// c4 in NVN encoding (0 zero, 1 one, 2..5 rgba); null = identity.
static MlnResourceView ds_make_view_arr(MlnResource img, MlnFormat fmt, const uint8_t *c4, uint32_t layers = 1,
                                        uint32_t levels = 1, MlnImageAspectFlags aspect = MLN_IMAGE_ASPECT_COLOR_BIT) {
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivd.format = fmt;
    if (c4) {
        ivd.components.r = (MlnComponentSwizzle)(c4[0] + 1);
        ivd.components.g = (MlnComponentSwizzle)(c4[1] + 1);
        ivd.components.b = (MlnComponentSwizzle)(c4[2] + 1);
        ivd.components.a = (MlnComponentSwizzle)(c4[3] + 1);
    }
    // b661: depth/stencil images need a DEPTH aspect array view (a COLOR-aspect view over a depth-only image is
    // invalid; the 3-layer 896x896 shadow map sampled through it read garbage -> shadow factor far too dark)
    ivd.subresourceRange.aspectMask = aspect;
    ivd.subresourceRange.levelCount = levels ? levels : 1;
    ivd.subresourceRange.layerCount = layers ? layers : 1;
    DS_STEP("CreateImageView arr img=%p fmt=%d", (void *)img, (int)fmt);
    MlnResourceView v = g_api.CreateImageResourceView(g_ds.ctx.dev, &ivd);
    static int nlog;
    if (v && nlog < 16) { nlog++; dlog("shadow: arrview img=%p fmt=%d swz=%d layers=%u levels=%u asp=%x", (void *)img, (int)fmt, c4 ? 1 : 0, layers, levels, (unsigned)aspect); }
    return v;
}

static MlnResourceView ds_img_mips_view(DImg *im) {
    if (!im || !im->img) return im ? im->view : nullptr;
    if (im->is3d) return im->view;  // b654: a 3D RT is sampled through its 3D view (all slices)
    if (im->levels <= 1) return im->view;
    if (im->view_mips) return im->view_mips;
    D *d = &g_ds.ctx;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = im->img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = im->fmt;
    ivd.subresourceRange.aspectMask = im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.baseMipLevel = 0;
    ivd.subresourceRange.levelCount = im->levels;
    ivd.subresourceRange.baseArrayLayer = 0;
    ivd.subresourceRange.layerCount = 1;
    MlnResourceView v = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!v) {
        dlog("shadow: mips view create failed img=%p levels=%u", (void *)im->key, im->levels);
        return im->view;
    }
    im->view_mips = v;
    dlog("shadow: mipsview D%d %ux%u fmt=%d levels=%u v=%p", (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, im->levels, (void *)v);
    return v;
}

static MlnResourceView ds_img_array_view(DImg *im) {
    if (!im || !im->img) return im ? im->view : nullptr;
    if (im->view_arr) return im->view_arr;
    // b576: the array view must cover every layer and mip of the image (was layerCount=1, so sampling layer>0 or
    // mip>0 on a rendered array texture read out of bounds).
    MlnResourceView v = ds_make_view_arr(im->img, im->fmt, nullptr, im->layers, im->levels,
                                         im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT);
    if (v) im->view_arr = v;
    return v ? v : im->view;
}

// b607: CUBE view over a 6-layer (cubemap) RT image, covering all mips.  Bound when the shader samples through a
// samplerCube: a 2D view on a cube sampler is undefined on Maleoon (same fix as mln_vk.c viewType CUBE).
static MlnResourceView ds_img_cube_view(DImg *im) {
    if (!im || !im->img) return im ? im->view : nullptr;
    if (im->view_cube) return im->view_cube;
    if (!im->cube_ok || im->layers < 6) { static int nc; if (nc < 4) { nc++; dlog("shadow: cubeview unavailable D%d %ux%u lv=%u ly=%u cube_ok=%u", (int)(im - g_ds.imgs), im->w, im->h, im->levels, im->layers, (unsigned)im->cube_ok); } return im->view_mips ? im->view_mips : im->view; }
    D *d = &g_ds.ctx;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = im->img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_CUBE;
    ivd.format = im->fmt;
    ivd.subresourceRange.aspectMask = im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.baseMipLevel = 0;
    ivd.subresourceRange.levelCount = im->levels ? im->levels : 1;
    ivd.subresourceRange.baseArrayLayer = 0;
    ivd.subresourceRange.layerCount = 6;
    MlnResourceView v = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!v) {
        dlog("shadow: cube view create failed D%d %ux%u fmt=%d lv=%u", (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, im->levels);
        return im->view_mips ? im->view_mips : im->view;
    }
    im->view_cube = v;
    dlog("shadow: cubeview D%d %ux%u fmt=%d lv=%u ly=%u v=%p", (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, im->levels, im->layers, (void *)v);
    return v;
}

// b712: CUBE_ARRAY view (all cube faces + all mips) for a samplerCubeArray binding (TEXTYPE_CUBE_ARRAY=5).
// The bind path used to give samplerCubeArray the 2D_ARRAY view (txarr covered both 4 and 5) — on Maleoon a cube
// sampler read through a 2D_ARRAY view returns 0: the sky/env cubemap prefilter chain (fs 992cbb1b -> D77, then the
// cube blur fs 47dedcdc -> D76/D86 mip levels) produced nothing, so every cubemap mip level above 0 stayed 0 and the
// ambient LUT (12x1, fs 2781f18f, textureLod(cube, dir, 3.0)) sampled black -> the shadow term went pitch black.
static MlnResourceView ds_img_cubearr_view(DImg *im) {
    if (!im || !im->img) return im ? im->view : nullptr;
    if (im->view_cubearr) return im->view_cubearr;
    if (!im->cube_ok || im->layers < 6) return im->view_cube ? im->view_cube : (im->view_mips ? im->view_mips : im->view);
    // b713: VK parity — mln_vk.c samples a samplerCubeArray binding over a target-8 texture through the CUBE view
    // (vt->view / vk_tex_swz_view, viewType CUBE); a 6-layer (single cube) image is exactly that case.  The
    // CUBE_ARRAY view type (b712) is only used for real cube arrays (layers > 6): creating it on this driver and
    // sampling through it hung the device in the b712 run.
    if (im->layers == 6) { im->view_cubearr = ds_img_cube_view(im); return im->view_cubearr; }
    D *d = &g_ds.ctx;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = im->img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    ivd.format = im->fmt;
    ivd.subresourceRange.aspectMask = im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.baseMipLevel = 0;
    ivd.subresourceRange.levelCount = im->levels ? im->levels : 1;
    ivd.subresourceRange.baseArrayLayer = 0;
    ivd.subresourceRange.layerCount = im->layers ? im->layers : 6;
    MlnResourceView v = g_api.CreateImageResourceView(d->dev, &ivd);
    if (!v) {
        dlog("shadow: cubearr view create failed D%d %ux%u fmt=%d lv=%u ly=%u -> cube view", (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, im->levels, im->layers);
        return im->view_cube ? im->view_cube : (im->view_mips ? im->view_mips : im->view);
    }
    im->view_cubearr = v;
    dlog("shadow: cubearrview D%d %ux%u fmt=%d lv=%u ly=%u v=%p", (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, im->levels, im->layers, (void *)v);
    return v;
}

// b658: fine bisect for the RT sampling swizzle.  LARECOMP_MLN_DIRECT_RTSWZSKIP="0,41" never swizzles those D images,
// LARECOMP_MLN_DIRECT_RTSWZONLY="0,41" swizzles only those (both comma separated D indexes from the rtimg log).
struct DsIdxList { int init, n; int v[64]; };
static int ds_idxlist_has(struct DsIdxList *l, const char *env, int idx) {
    if (!l->init) {
        l->init = 1;
        const char *e = getenv(env);
        if (e && *e) {
            char b[512];
            snprintf(b, sizeof b, "%s", e);
            for (char *p = strtok(b, ","); p && l->n < 64; p = strtok(NULL, ",")) l->v[l->n++] = atoi(p);
        }
    }
    for (int i = 0; i < l->n; i++) if (l->v[i] == idx) return 1;
    return 0;
}

// b660: vtype matches the view the sampling path chose before the swizzle is applied (0 = plain 2D / 3D for is3d
// images, 1 = 2D_ARRAY for a sampler2DArray binding, 2 = CUBE).  The swizzle view used to always be a plain 2D view:
// the 1024x1024x8-layer R16 terrain heightmap array (D88) is rendered as an RT and sampled through sampler2DArray with
// swz (2,0,0,1); replacing its 2D_ARRAY view by a 2D view made the array sampling read garbage -> far terrain drawn
// as giant vertical spikes (b656..b659, bisected to D88's swizzled view with LARECOMP_MLN_DIRECT_RTSWZSKIP=88).
static MlnResourceView ds_rt_swz_view(DImg *im, const DShadowTex *tb, MlnResourceView base, int vtype = 0) {
    // b647: RT images sampled with guest view components (tb->swz). The direct path used the plain image view, so a
    // 0x3d snapshot (2-bit alpha) was sampled RGBA with alpha~0.66 while the guest view is (R,G,B,ONE) -> the
    // blurred-backdrop blend (SRC_ALPHA) stayed only 2/3 opaque and the old menu text bled through.
    if (!im || !im->img || !tb) return base;
    {   // b714: cached env probe (this used to call getenv() on every RT-sampled texture binding)
        static int off = -1;
        if (off < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_RTSWZOFF"); off = (e && *e && atoi(e)) ? 1 : 0; }
        if (off) return base;  // b657 bisect toggle: pre-b648 RT sampling (no view swizzle)
    }
    // b658: mln_vk.c vk_tex_swz_view() returns the base view for anything but colour aspect (depth/stencil images
    // cannot take a component mapping).  D61 is a X8_D24 depth RT sampled by a shader with swz (2,0,0,1).
    if (im->aspect != MLN_IMAGE_ASPECT_COLOR_BIT) return base;
    {
        static struct DsIdxList skip, only; static int skip_inited;
        int idx = (int)(im - g_ds.imgs);
        if (!skip_inited) { skip_inited = 1; ds_idxlist_has(&only, "LARECOMP_MLN_DIRECT_RTSWZONLY", -1); }
        if (ds_idxlist_has(&skip, "LARECOMP_MLN_DIRECT_RTSWZSKIP", idx)) return base;
        if (only.n > 0 && !ds_idxlist_has(&only, "LARECOMP_MLN_DIRECT_RTSWZONLY", idx)) return base;
    }
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = tb->swz[i] <= 5 ? (uint8_t)tb->swz[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) { c[0] = 2; c[1] = 3; c[2] = 4; c[3] = 5; }
    if (ds_fmt_alpha_one(tb->tformat)) for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
    if (c[0] == 2 && c[1] == 3 && c[2] == 4 && c[3] == 5) return base;
    // b657: the 64-entry cache filled up in gameplay and never evicted -> D59 (the 32x32x16 R8 volume, sampled with
    // swz (2,0,0,1) by thousands of draws) missed on every lookup and CreateImageResourceView ran 160k times in one
    // run (slow + leaking views).  Bigger ring cache, always stores.
    static struct { void *img; uint32_t sig; MlnResourceView v; } cache[1024]; static int n; static int wr;
    uint32_t sig = (uint32_t)c[0] | ((uint32_t)c[1] << 4) | ((uint32_t)c[2] << 8) | ((uint32_t)c[3] << 12) | ((uint32_t)im->levels << 16) | ((uint32_t)im->is3d << 24) | ((uint32_t)vtype << 25);
    for (int i = 0; i < n; i++) if (cache[i].img == (void *)im->img && cache[i].sig == sig) return cache[i].v;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = im->img;
    {   // b658 probe: the swz view always covers level0..levels / layer 0..N, dropping a bound mip/layer slice view
        static int slicelog;
        if (base != im->view && base != im->view_mips && base != im->view_arr && base != im->view_cube && base != im->view_cubearr && slicelog < 16) {
            slicelog++;
            dlog("shadow: rtswz-over-slice D%d %ux%ux%u fmt=%d swz=(%u,%u,%u,%u)", (int)(im - g_ds.imgs), im->w, im->h, im->d3, (int)im->fmt, c[0], c[1], c[2], c[3]);
        }
    }
    ivd.viewType = vtype == 1 ? MLN_IMAGE_VIEW_TYPE_2D_ARRAY : vtype == 2 ? MLN_IMAGE_VIEW_TYPE_CUBE : vtype == 3 ? MLN_IMAGE_VIEW_TYPE_CUBE_ARRAY : (im->is3d ? MLN_IMAGE_VIEW_TYPE_3D : MLN_IMAGE_VIEW_TYPE_2D);  // b654/b660/b712
    ivd.format = im->fmt;
    ivd.components.r = (MlnComponentSwizzle)(c[0] + 1);
    ivd.components.g = (MlnComponentSwizzle)(c[1] + 1);
    ivd.components.b = (MlnComponentSwizzle)(c[2] + 1);
    ivd.components.a = (MlnComponentSwizzle)(c[3] + 1);
    ivd.subresourceRange.aspectMask = im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.levelCount = im->levels ? im->levels : 1;
    ivd.subresourceRange.layerCount = vtype == 1 ? (im->layers ? im->layers : 1) : (vtype == 3 ? (im->layers ? im->layers : 6) : (vtype == 2 ? 6 : 1));
    MlnResourceView v = g_api.CreateImageResourceView(g_ds.ctx.dev, &ivd);
    if (!v) { dlog("shadow: rtswz view create failed D%d is3d=%d fmt=%d", (int)(im - g_ds.imgs), (int)im->is3d, (int)im->fmt); return base; }
    if (n < 1024) { cache[n].img = (void *)im->img; cache[n].sig = sig; cache[n].v = v; n++; wr = n % 1024; }
    else { cache[wr].img = (void *)im->img; cache[wr].sig = sig; cache[wr].v = v; wr = (wr + 1) % 1024; }
    static int rswlog;
    if (rswlog < 512) { rswlog++; dlog("shadow: rtswz D%d %ux%ux%u lv=%u fmt=%d swz=(%u,%u,%u,%u)->(%u,%u,%u,%u) v=%p", (int)(im - g_ds.imgs), im->w, im->h, im->d3, im->levels, (int)im->fmt,
         tb->swz[0], tb->swz[1], tb->swz[2], tb->swz[3], c[0], c[1], c[2], c[3], (void *)v); }
    return v;
}

static MlnResourceView ds_tex_view_swz(DTex *t, const DShadowTex *tb, int arr) {
    if (t->swzbaked) {
        if (!arr) return t->view;
        if (t->view_arr) return t->view_arr;
        MlnResourceView av = ds_make_view_arr(t->img, t->fmt, nullptr, 1, t->levels ? t->levels : 1);  // b620: all mips
        if (av) t->view_arr = av;
        return av ? av : t->view;
    }
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = tb->swz[i] <= 5 ? (uint8_t)tb->swz[i] : (uint8_t)(2 + i);
    if (!(c[0] || c[1] || c[2] || c[3])) { c[0] = 2; c[1] = 3; c[2] = 4; c[3] = 5; }  // never set: identity
    if (ds_fmt_alpha_one(tb->tformat))
        for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;  // alpha not stored: swizzled alpha reads as one
    const uint32_t ident = 0x10000u | 2u | (3u << 4) | (4u << 8) | (5u << 12);
    uint32_t sig = 0x10000u | c[0] | ((uint32_t)c[1] << 4) | ((uint32_t)c[2] << 8) | ((uint32_t)c[3] << 12);
    if (!arr && sig == ident) return t->view;
    if (arr) sig |= 0x80000000u;
    for (uint32_t i = 0; i < t->nswzv; i++)
        if (t->swzv[i].sig == sig) return t->swzv[i].view;
    MlnImageViewDescriptor ivd{};
    ivd.imageResource = t->img;
    ivd.viewType = arr ? MLN_IMAGE_VIEW_TYPE_2D_ARRAY : MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = t->fmt;
    ivd.components.r = (MlnComponentSwizzle)(c[0] + 1);
    ivd.components.g = (MlnComponentSwizzle)(c[1] + 1);
    ivd.components.b = (MlnComponentSwizzle)(c[2] + 1);
    ivd.components.a = (MlnComponentSwizzle)(c[3] + 1);
    ivd.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.levelCount = t->levels ? t->levels : 1;  // b620: full guest mip chain (was 1)
    ivd.subresourceRange.layerCount = 1;
    DS_STEP("CreateImageView swz img=%p fmt=%d arr=%d", (void *)t->img, (int)t->fmt, arr);
    MlnResourceView v = g_api.CreateImageResourceView(g_ds.ctx.dev, &ivd);
    if (!v) return t->view;
    if (t->nswzv < 8) { t->swzv[t->nswzv].sig = sig; t->swzv[t->nswzv].view = v; t->nswzv++; }
    dlog("shadow: texview ptr=%p fmt=%x swz=(%u,%u,%u,%u)->(%u,%u,%u,%u) arr=%d v=%p", t->key, t->tformat,
         tb->swz[0], tb->swz[1], tb->swz[2], tb->swz[3], c[0], c[1], c[2], c[3], arr, (void *)v);
    return v;
}

static int ds_fix_mask(void) {
    static int fix = -1;
    if (fix < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_FIX"); fix = (e && *e) ? atoi(e) : 0; }
    return fix;
}

// b479: the GLSL file name / LARECOMP_MLN_GLSLDBG key of a shader = FNV-1a over code+0x30..+0x230, high 32 bits
// (same as mln_shader.c mln_save_glsl / glsl_dbg_patch).  Lets the shadow's pair printout be matched to its .glsl.
static uint32_t ds_code_key8(uint64_t code) {
    if (!code) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)(code + 0x30);
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 0x200; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return (uint32_t)(h >> 32);
}

// b479: viewport/scissor are per-draw dynamic state (declared on the program, values carried in the state set).
static const MlnDynamicState *ds_dyn_state(void) {
    // b597: BLEND_CONSTANTS added — the bloom upsample pass c602d85d blends with CONSTANT_COLOR (0x61) against
    // per-draw blend constants (0 / 0.5 / 1).  Without the dynamic declaration the state-set constants were ignored
    // and the pass read (0,0,0,0), zeroing D207 mip1..3 on every frame.
    // b602: DEPTH_BIAS / DEPTH_BIAS_ENABLE added — NVN polygon offset (DShadowState.offset_*) was never applied at
    // all in the direct renderer (state-set bias was declared off on every draw), so shadow-map / decal passes lost
    // their bias and leaked/acne'd against the depth buffer.
    // b639: those two are now OPT-IN (LARECOMP_MLN_DIRECT_BIASDYN=1).  Declaring them dynamic on every program while
    // never writing a DEPTH_BIAS / DEPTH_BIAS_ENABLE value into any state set left the driver reading garbage bias
    // state: screenshots regressed exactly at the first build with this change (b601 foliage good -> b602_nobias/b607
    // foliage cut into speckle holes, though NO_BIAS=1 zeroes our own bias factors, the dynamic declaration stays).
    static MlnDynamicStateType types[5];
    static MlnDynamicState st;
    static int init;
    if (!init) {
        init = 1;
        uint32_t n = 3;
        types[0] = MLN_DYNAMIC_STATE_TYPE_VIEWPORT;
        types[1] = MLN_DYNAMIC_STATE_TYPE_SCISSOR;
        types[2] = MLN_DYNAMIC_STATE_TYPE_BLEND_CONSTANTS;
        const char *e = getenv("LARECOMP_MLN_DIRECT_BIASDYN");
        if (e && *e && atoi(e)) {
            types[3] = MLN_DYNAMIC_STATE_TYPE_DEPTH_BIAS;
            types[4] = MLN_DYNAMIC_STATE_TYPE_DEPTH_BIAS_ENABLE;
            n = 5;
        }
        memset(&st, 0, sizeof st);
        st.dynamicStateCount = n;
        st.dynamicStateTypes = types;
    }
    return &st;
}

static int ds_mrt1_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_MRT1"); v = (e && *e && atoi(e)) ? 1 : 0; }
    return v;
}
static DPipe *ds_get_pipe(const MlnShaderPair *sp, const DShadowKey *k, MlnFormat *cfmt, uint32_t ncf, MlnFormat dfmt) {
    if (!sp || !k || !sp->vs_spv || !sp->fs_spv) return nullptr;
    uint64_t kh = k->hash ^ ((uint64_t)(uintptr_t)sp * 0x9E3779B97F4A7C15ull);
    for (uint32_t i = 0; i < ncf; i++) kh = kh * 1315423911u ^ (uint64_t)cfmt[i];
    kh = kh * 1315423911u ^ (uint64_t)dfmt;
    static int32_t g_pipe_ht[DD_PIPE_HT];   // b524: pipe index+1, 0 = empty
    uint64_t ph = kh * 0x9E3779B97F4A7C15ull; ph ^= ph >> 29;
    uint32_t ph0 = (uint32_t)ph & (DD_PIPE_HT - 1);
    for (uint32_t i2 = 0; i2 < DD_PIPE_HT; i2++) {
        int32_t ent = g_pipe_ht[(ph0 + i2) & (DD_PIPE_HT - 1)];
        if (!ent) break;
        DPipe *q = g_ds.pipes[ent - 1];
        if (q->sp == sp && q->khash == kh) return q;
    }
    if (g_ds.npipes >= DD_MAX_PIPES) return nullptr;
    if (!g_ds.pipes) {
        g_ds.cappipes = DD_MAX_PIPES;
        g_ds.pipes = (DPipe **)calloc(g_ds.cappipes, sizeof(DPipe *));
        if (!g_ds.pipes) return nullptr;
    }
    DPipe *p = (DPipe *)calloc(1, sizeof(DPipe));
    if (!p) return nullptr;
    p->sp = sp; p->khash = kh;
    p->vs_texsz_fix = sp->vs_texsz_fix;
    p->fs_texsz_fix = sp->fs_texsz_fix;
    D *d = &g_ds.ctx;
    // binding layouts from pair descriptor table
    uint32_t maxset = 0;
    for (uint32_t s = 0; s < 4; s++) if (sp->desc_cnt[s]) maxset = s;
    p->nlayouts = maxset + 1;
    for (uint32_t s = 0; s < p->nlayouts; s++) {
        uint32_t cnt = sp->desc_cnt[s];
        if (cnt > 64) cnt = 64;
        for (uint32_t i = 0; i < cnt; i++) {
            const MlnShaderBind *b = &sp->desc_b[sp->desc_off[s] + i];
            MlnBindingSlot *sl = &p->slots[s][i];
            sl->slot = b->binding;
            sl->type = (MlnBindingType)b->type;
            sl->slotCount = 1;
            uint32_t stg = 0;
            for (int j = 0; j < sp->vs_nbinds; j++)
                if (sp->vs_binds[j].set == b->set && sp->vs_binds[j].binding == b->binding)
                    stg |= MLN_SHADER_STAGE_VERTEX_BIT;
            for (int j = 0; j < sp->fs_nbinds; j++)
                if (sp->fs_binds[j].set == b->set && sp->fs_binds[j].binding == b->binding)
                    stg |= MLN_SHADER_STAGE_FRAGMENT_BIT;
            sl->stageFlags = stg ? stg : (MLN_SHADER_STAGE_VERTEX_BIT | MLN_SHADER_STAGE_FRAGMENT_BIT);
        }
        MlnBindingLayoutDescriptor bld{};
        bld.bindingCount = cnt;
        bld.bindings = cnt ? p->slots[s] : nullptr;
        bld.bindingFlags = cnt ? p->flags[s] : nullptr;
        p->layouts[s] = g_api.CreateBindingLayout(d->dev, &bld);
    }
    {
        static int ll = 0;
        if (ll < 8) {
            ll++;
            char lb[1024]; int lo2 = 0; lb[0] = 0;
            for (uint32_t s = 0; s < p->nlayouts; s++) {
                uint32_t cnt = sp->desc_cnt[s]; if (cnt > 64) cnt = 64;
                for (uint32_t i = 0; i < cnt; i++) {
                    MlnBindingSlot *sl = &p->slots[s][i];
                    lo2 += snprintf(lb + lo2, sizeof lb - (size_t)lo2, " %u/t%u/sf%x/c%u", sl->slot, (unsigned)sl->type,
                                    (unsigned)sl->stageFlags, sl->slotCount);
                }
            }
            dlog("shadow: layout sp=%p lay=%p slots=%s", (void *)sp, (void *)p->layouts[0], lb);
        }
    }
    MlnProgramInterfaceDescriptor pid{};
    pid.bindingLayoutCount = p->nlayouts;
    pid.bindingLayouts = p->layouts;
    p->pi = g_api.CreateProgramInterface(d->dev, &pid);
    if (!p->pi) { dlog("shadow: program interface failed sp=%p nlayouts=%u", (void *)sp, p->nlayouts); p->failed = 1; }
    // shader stages
    MlnShaderDescriptor sds[2]{};
    MlnShaderStageState stages[2]{};
    sds[0].sourceSize = (size_t)sp->vs_spv_n * 4u;
    sds[0].source = sp->vs_spv;
    sds[1].sourceSize = (size_t)sp->fs_spv_n * 4u;
    sds[1].source = sp->fs_spv;
    stages[0].stage = MLN_SHADER_STAGE_VERTEX_BIT;
    stages[0].shaderDescriptor = &sds[0];
    stages[0].name = "main";
    stages[1].stage = MLN_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].shaderDescriptor = &sds[1];
    stages[1].name = "main";
    // vertex input from key
    MlnVertexInputBindingState vib[DS_SHADOW_VBS]{};
    MlnVertexInputAttributeState via[DS_SHADOW_ATTRIBS]{};
    uint32_t nvb = 0, nva = 0;
    uint32_t stream_used = 0;
    for (uint32_t i = 0; i < k->attrib_count && i < DS_SHADOW_ATTRIBS; i++) {
        uint32_t s = k->attrib_stream[i];
        if (s < DS_SHADOW_VBS && k->attrib_format[i] && vk_mln_vertex_format(k->attrib_format[i]) != 0)
            stream_used |= 1u << s;
    }
    for (uint32_t s = 0; s < k->stream_count && s < DS_SHADOW_VBS; s++) {
        if (!(stream_used & (1u << s))) continue;
        vib[nvb].binding = s;
        vib[nvb].stride = k->stream_stride[s];
        vib[nvb].inputRate = k->stream_divisor[s] ? MLN_VERTEX_INPUT_RATE_INSTANCE : MLN_VERTEX_INPUT_RATE_VERTEX;
        vib[nvb].divisor = k->stream_divisor[s];
        nvb++;
    }
    for (uint32_t i = 0; i < k->attrib_count && i < DS_SHADOW_ATTRIBS; i++) {
        if (!k->attrib_format[i] || k->attrib_stream[i] >= DS_SHADOW_VBS) continue;
        uint32_t vf = vk_mln_vertex_format(k->attrib_format[i]);
        if (vf == 0) continue;
        via[nva].location = i;
        via[nva].binding = k->attrib_stream[i];
        via[nva].format = (MlnFormat)vf;
        via[nva].offset = k->attrib_offset[i] >= 0 ? (uint32_t)k->attrib_offset[i] : 0u;
        nva++;
    }
    MlnVertexInputState vis{};
    vis.vertexBindingStateCount = nvb;
    vis.vertexBindingStates = vib;
    vis.vertexAttributeStateCount = nva;
    vis.vertexAttributeStates = via;
    MlnInputAssemblyState ia{};
    ia.topology = (MlnPrimitiveTopology)k->topology;
    ia.primitiveRestartEnable = k->prim_restart ? MLN_TRUE : MLN_FALSE;
    { int fx = ds_fix_mask(); if (fx & 16) { ia.topology = MLN_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; ia.primitiveRestartEnable = MLN_FALSE; } }
    MlnViewport vp{};
    vp.width = 1920.0f; vp.height = 1080.0f; vp.maxDepth = 1.0f;
    MlnRect2D sc{};
    sc.size.width = 1920; sc.size.height = 1080;
    MlnViewportState vps{};
    vps.viewportCount = 1; vps.viewports = &vp; vps.scissorCount = 1; vps.scissors = &sc;
    MlnRasterizationState rs{};
    rs.polygonMode = k->poly_mode == 1 ? MLN_POLYGON_MODE_LINE : MLN_POLYGON_MODE_FILL;
    rs.cullMode = k->cull == 1 ? MLN_CULL_MODE_FRONT_BIT : k->cull == 2 ? MLN_CULL_MODE_BACK_BIT : MLN_CULL_MODE_NONE_BIT;
    { const char *e = getenv("LARECOMP_MLN_DIRECT_NOCULL"); if (e && *e && atoi(e)) rs.cullMode = MLN_CULL_MODE_NONE_BIT; }
    { int fx = ds_fix_mask(); if (fx & 1) rs.cullMode = MLN_CULL_MODE_NONE_BIT; if (fx & 4) rs.frontFace = MLN_FRONT_FACE_COUNTER_CLOCKWISE; if (fx & 8) rs.polygonMode = MLN_POLYGON_MODE_FILL; if (fx & 128) rs.depthClampEnable = MLN_FALSE; }
    {
        bool ccw = k->front_face == 1;
        bool flip_y = (mlnShimWindowOrigin() == 0);
        rs.frontFace = (ccw != flip_y) ? MLN_FRONT_FACE_COUNTER_CLOCKWISE : MLN_FRONT_FACE_CLOCKWISE;
    }
    rs.lineWidth = 1.0f;
    rs.depthClampEnable = k->depth_clamp ? MLN_TRUE : MLN_FALSE;
    rs.depthClipEnable = MLN_TRUE;
    rs.depthBiasEnable = MLN_FALSE;
    rs.rasterizerDiscardEnable = k->raster_discard ? MLN_TRUE : MLN_FALSE;
    MlnMultisampleState ms{};
    ms.rasterizationSamples = MLN_SAMPLE_COUNT_1_BIT;
    ms.alphaToCoverageEnable = k->alpha_to_coverage ? MLN_TRUE : MLN_FALSE;
    MlnDepthStencilState ds{};
    ds.depthTestEnable = k->depth_test ? MLN_TRUE : MLN_FALSE;
    ds.depthWriteEnable = k->depth_write ? MLN_TRUE : MLN_FALSE;
    ds.depthCompareOp = ds_compare(k->depth_func);
    {   // b625: EQUAL -> LEQUAL relaxation probe for z-prepass + EQUAL main-pass pipelines (LARECOMP_MLN_DIRECT_EQUALFIX=<hex8,...> or 1)
        static char ef[256]; static int efi = -1;
        if (efi < 0) { efi = 0; const char *e = getenv("LARECOMP_MLN_DIRECT_EQUALFIX"); if (e && *e) { snprintf(ef, sizeof ef, "%s", e); efi = 1; } }
        if (efi && ds.depthCompareOp == MLN_COMPARE_OP_EQUAL) {
            int hit = (ef[0] == '1' && ef[1] == 0);
            if (!hit) { char tok[16]; snprintf(tok, sizeof tok, "%08x", ds_code_key8(sp->fs_code)); if (strstr(ef, tok)) hit = 1; }
            if (hit) {
                ds.depthCompareOp = MLN_COMPARE_OP_LESS_OR_EQUAL;
                static int el;
                if (el < 12) { el++; dlog("shadow: equalfix fs=%08x -> LEQUAL", ds_code_key8(sp->fs_code)); }
            }
        }
    }
    {   // b637: LARECOMP_MLN_DIRECT_DEPTHFIX=<hex8,...|1> disables the depth test for EQUAL-test pipelines
        // (z-prepass + EQUAL G-buffer fill).  Isolates "prepass depth != main depth" holes from shading problems.
        static char dfx[256]; static int dfxi = -1;
        if (dfxi < 0) { dfxi = 0; const char *e = getenv("LARECOMP_MLN_DIRECT_DEPTHFIX"); if (e && *e) { snprintf(dfx, sizeof dfx, "%s", e); dfxi = 1; } }
        if (dfxi && ds.depthCompareOp == MLN_COMPARE_OP_EQUAL) {
            int hit = (dfx[0] == '1' && dfx[1] == 0);
            if (!hit) { char tok[16]; snprintf(tok, sizeof tok, "%08x", ds_code_key8(sp->fs_code)); if (strstr(dfx, tok)) hit = 1; }
            if (hit) {
                ds.depthTestEnable = MLN_FALSE;
                static int dfl;
                if (dfl < 12) { dfl++; dlog("shadow: depthfix fs=%08x -> test off", ds_code_key8(sp->fs_code)); }
            }
        }
    }
    {   // b554 experiment: deferred lighting fullscreen passes use EQUAL against an 8-bit-quantised depth copy;
    // force their depth test to ALWAYS to see whether the lighting shaders themselves produce a correct picture.
        static int la = -1;
        if (la < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_LIGHTALWAYS"); la = (e && *e) ? atoi(e) : 0; }
        if (la) {
            uint32_t fk = ds_code_key8(sp->fs_code);
            bool m12 = (fk == 0xb481157au || fk == 0x0d9a9bacU);
            bool m3 = (fk == 0x0f68c27dU);
            bool m4 = (fk == 0x5b0d2fccU);
            bool m2 = (fk == 0xaaed7dc1u || fk == 0xff81794dU || fk == 0x3e0b11fbU);
            int hit = (la == 1 && (m12 || m3 || m4 || m2)) || (la == 2 && (m12 || m3)) ||
                      (la == 3 && m12) || (la == 4 && m3) || (la == 5 && m4) || (la == 6 && m2);
            if (hit) {
                ds.depthCompareOp = MLN_COMPARE_OP_ALWAYS;
                static int lal = 0;
                if (lal < 20) { lal++; dlog("shadow: lightalways la=%d fk=%08x", la, fk); }
            }
        }
    }
    ds.stencilTestEnable = k->stencil_test ? MLN_TRUE : MLN_FALSE;
    ds.front.failOp = ds_stencil_op(k->front_fail);
    ds.front.passOp = ds_stencil_op(k->front_zpass);
    ds.front.depthFailOp = ds_stencil_op(k->front_zfail);
    ds.front.compareOp = ds_compare(k->front_func);
    ds.front.compareMask = k->stencil_read_mask; ds.front.writeMask = k->stencil_write_mask; ds.front.reference = k->stencil_ref;
    ds.back.failOp = ds_stencil_op(k->back_fail);
    ds.back.passOp = ds_stencil_op(k->back_zpass);
    ds.back.depthFailOp = ds_stencil_op(k->back_zfail);
    ds.back.compareOp = ds_compare(k->back_func);
    ds.back.compareMask = k->stencil_read_mask; ds.back.writeMask = k->stencil_write_mask; ds.back.reference = k->stencil_ref;
    if (dfmt == MLN_FORMAT_UNDEFINED) {
        // no depth attachment: Vulkan ignores depth/stencil state, native Maleoon writes no color when depthWrite is set
        ds.depthTestEnable = MLN_FALSE;
        ds.depthWriteEnable = MLN_FALSE;
        ds.stencilTestEnable = MLN_FALSE;
    }
    MlnColorBlendAttachmentState cba[MLN_MAX_COLOR_ATTACH]{};
    uint32_t nc = k->color_count ? k->color_count : 1;
    if (nc > MLN_MAX_COLOR_ATTACH) nc = MLN_MAX_COLOR_ATTACH;
    if (ds_mrt1_on() && nc > 1) nc = 1;
    if (ncf >= 2 && k->color_count != ncf) { static int mm = 0; if (mm < 12) { mm++; dlog("shadow: pipe cc-mismatch sp=%p kcc=%u ncf=%u", (void *)sp, (unsigned)k->color_count, (unsigned)ncf); } }
    for (uint32_t t = 0; t < nc; t++) {
        cba[t].blendEnable = ((k->blend_enable_mask >> t) & 1) ? MLN_TRUE : MLN_FALSE;
        cba[t].srcColorBlendFactor = ds_blend_factor(k->blend[t].src_c);
        cba[t].dstColorBlendFactor = ds_blend_factor(k->blend[t].dst_c);
        cba[t].colorBlendOp = ds_blend_op(k->blend[t].op_c);
        cba[t].srcAlphaBlendFactor = ds_blend_factor(k->blend[t].src_a);
        cba[t].dstAlphaBlendFactor = ds_blend_factor(k->blend[t].dst_a);
        cba[t].alphaBlendOp = ds_blend_op(k->blend[t].op_a);
        cba[t].colorWriteMask = (MlnColorComponentFlags)k->write_mask[t];
    }
    MlnColorBlendState cb{};
    cb.attachmentCount = nc; cb.attachments = cba;
    cb.logicOpEnable = (k->logic_op != 0 && k->logic_op != 3) ? MLN_TRUE : MLN_FALSE;
    cb.logicOp = ds_logic_op(k->logic_op);
    if (ds_simple_on() || ds_noblend_on()) {
        ia.topology = MLN_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        ia.primitiveRestartEnable = MLN_FALSE;
        rs.polygonMode = MLN_POLYGON_MODE_FILL;
        rs.cullMode = MLN_CULL_MODE_NONE_BIT;
        rs.frontFace = MLN_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.depthClampEnable = MLN_FALSE;
        rs.rasterizerDiscardEnable = MLN_FALSE;
        rs.depthBiasEnable = MLN_FALSE;
        ms.alphaToCoverageEnable = MLN_FALSE;
        ds.depthTestEnable = MLN_FALSE; ds.depthWriteEnable = MLN_FALSE; ds.stencilTestEnable = MLN_FALSE;
        ds.front.failOp = ds.front.passOp = ds.front.depthFailOp = MLN_STENCIL_OP_KEEP;
        ds.back.failOp = ds.back.passOp = ds.back.depthFailOp = MLN_STENCIL_OP_KEEP;
        cb.logicOpEnable = MLN_FALSE;
        for (uint32_t t = 0; t < nc; t++) { cba[t].blendEnable = MLN_FALSE; cba[t].colorWriteMask = (MlnColorComponentFlags)0xF; }
    }
    if (ds_copyblend_on()) {
        cb.logicOpEnable = MLN_FALSE;
        for (uint32_t t = 0; t < nc; t++) {
            cba[t].blendEnable = MLN_TRUE;
            cba[t].srcColorBlendFactor = MLN_BLEND_FACTOR_ONE; cba[t].dstColorBlendFactor = MLN_BLEND_FACTOR_ZERO;
            cba[t].srcAlphaBlendFactor = MLN_BLEND_FACTOR_ONE; cba[t].dstAlphaBlendFactor = MLN_BLEND_FACTOR_ZERO;
            cba[t].colorBlendOp = MLN_BLEND_OP_ADD; cba[t].alphaBlendOp = MLN_BLEND_OP_ADD;
        }
    }
    // b645: mirror mln_vk b249/b10blend (LARECOMP_MLN_B10BLEND) on the direct path. On A2B10G10R10 targets a
    // blend-OFF write loses alpha on this driver (the 320x180 blur snapshot copy comes out alpha 0, so the
    // frozen backdrop drawn with SRC_ALPHA is fully transparent and the previous sharp title/menu layers
    // stay visible -> save-list screen looks un-blurred with ghost text + a too-bright old background).
    // Force an identity blend (ONE/ZERO, identical math) so alpha survives. Default ON;
    // LARECOMP_MLN_DIRECT_B10BLEND=0 disables.
    if (nc > 0) {
        static int b10b = -1;
        if (b10b < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_B10BLEND"); b10b = (e && *e && !atoi(e)) ? 0 : 1; }
        if (b10b) {
            for (uint32_t t = 0; t < nc; t++) {
                MlnFormat tf = (t < ncf) ? cfmt[t] : (ncf ? cfmt[0] : MLN_FORMAT_UNDEFINED);
                if (!cba[t].blendEnable && tf == MLN_FORMAT_A2B10G10R10_UNORM_PACK32) {
                    static int b10b_log = 0;
                    if (b10b_log++ < 6) dlog("direct b10blend: forced ONE/ZERO blend on 0x3d target t=%u", t);
                    cba[t].blendEnable = MLN_TRUE;
                    cba[t].srcColorBlendFactor = MLN_BLEND_FACTOR_ONE; cba[t].dstColorBlendFactor = MLN_BLEND_FACTOR_ZERO;
                    cba[t].colorBlendOp = MLN_BLEND_OP_ADD;
                    cba[t].srcAlphaBlendFactor = MLN_BLEND_FACTOR_ONE; cba[t].dstAlphaBlendFactor = MLN_BLEND_FACTOR_ZERO;
                    cba[t].alphaBlendOp = MLN_BLEND_OP_ADD;
                }
            }
        }
    }
    MlnRenderingState rstate{};
    rstate.colorAttachmentCount = nc;
    rstate.colorAttachmentFormats = cfmt;
    rstate.depthAttachmentFormat = dfmt;
    rstate.stencilAttachmentFormat = (dfmt == MLN_FORMAT_D32_SFLOAT_S8_UINT || dfmt == MLN_FORMAT_D24_UNORM_S8_UINT) ? dfmt : MLN_FORMAT_UNDEFINED;
    MlnGraphicsProgramState gps{};
    gps.stageCount = 2; gps.stages = stages;
    gps.vertexInputState = &vis;
    gps.inputAssemblyState = &ia;
    gps.viewportState = &vps;
    gps.rasterizationState = &rs;
    gps.multisampleState = &ms;
    gps.depthStencilState = &ds;
    gps.colorBlendState = &cb;
    gps.renderState = &rstate;
    gps.programInterface = p->pi;
    // b479: viewport/scissor are per-draw (state set kp->vpd/kp->scd). Without declaring them DYNAMIC in the program,
    // the driver ignores the state-set values and uses the program's static dummy viewport (1920x1080) for every draw:
    // all sub-1080p scopes (480x300, 320x180, ...) rendered their quad at 1920x1080 coords -> clipped away -> RT read
    // back all zero. Only 1920x1080 RT0 / scopes whose content landed in the top-left corner survived.
    {
        gps.dynamicState = ds_dyn_state();
    }
    {
        static int nocache = -1;
        if (nocache < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_NOCACHE"); nocache = (e && *e && atoi(e)) ? 1 : 0; }
        p->prog = g_api.CreateGraphicsProgram(d->dev, nocache ? nullptr : d->cache, &gps);
    }
    if (p->prog) { g_ds.stat_prog_ok++; } else { g_ds.stat_prog_fail++; p->failed = 1; }
    if (ncf >= 2) { static int mp = 0; if (mp < 12) { mp++; dlog("shadow: mrtpipe sp=%p ncf=%u cf0=%d cf1=%d cc=%u prog=%p", (void *)sp, (unsigned)ncf, (int)cfmt[0], (int)cfmt[1], (unsigned)k->color_count, (void *)p->prog); } }
    if (ncf == 2 && cfmt[0] == MLN_FORMAT_B10G11R11_UFLOAT_PACK32 && cfmt[1] == MLN_FORMAT_B10G11R11_UFLOAT_PACK32) {
        static int p4n = 0;
        if (p4n < 6) {
            p4n++;
            dlog("shadow: p480 sp=%p vk=%08x fk=%08x spv=%u/%u nvb=%u nva=%u vb0=%u/%u/%u a0=%d/%u/%d/%u a1=%d/%u/%d/%u",
                 (const void *)sp, ds_code_key8(sp->vs_code), ds_code_key8(sp->fs_code), sp->vs_spv_n, sp->fs_spv_n,
                 nvb, nva, vib[0].binding, vib[0].stride, (unsigned)vib[0].inputRate,
                 (int)via[0].location, (unsigned)via[0].binding, (int)via[0].format, (unsigned)via[0].offset,
                 (int)via[1].location, (unsigned)via[1].binding, (int)via[1].format, (unsigned)via[1].offset);
            dlog("shadow: p480b sp=%p wm=%x,%x be=%x cc=%u prog=%p pi=%p lay=%p d=%u/t%u,%u/t%u,%u/t%u",
                 (const void *)sp, k->write_mask[0], k->write_mask[1], k->blend_enable_mask, k->color_count,
                 (void *)p->prog, (void *)p->pi, (void *)p->layouts[0],
                 (unsigned)sp->desc_b[0].binding, (unsigned)sp->desc_b[0].type,
                 sp->desc_cnt[0] > 1 ? (unsigned)sp->desc_b[1].binding : 0u, sp->desc_cnt[0] > 1 ? (unsigned)sp->desc_b[1].type : 0u,
                 sp->desc_cnt[0] > 2 ? (unsigned)sp->desc_b[2].binding : 0u, sp->desc_cnt[0] > 2 ? (unsigned)sp->desc_b[2].type : 0u);
            dlog("shadow: p480c sp=%p kh=%llx k=%llx ff=%u cu=%u dt=%u dw=%u st=%u lop=%u topo=%u pr=%u rd=%u a2c=%u dc=%u pm=%u ncf=%u df=%u a0f=%u a1f=%u",
                 (const void *)sp, (unsigned long long)kh, (unsigned long long)k->hash, (unsigned)k->front_face, (unsigned)k->cull,
                 (unsigned)k->depth_test, (unsigned)k->depth_write, (unsigned)k->stencil_test, (unsigned)k->logic_op,
                 (unsigned)k->topology, (unsigned)k->prim_restart, (unsigned)k->raster_discard, (unsigned)k->alpha_to_coverage,
                 (unsigned)k->depth_clamp, (unsigned)k->poly_mode, (unsigned)ncf, (unsigned)dfmt,
                 (unsigned)k->attrib_format[0], (unsigned)k->attrib_format[1]);
        }
    }
    g_ds.pipes[g_ds.npipes++] = p;
    for (uint32_t i2 = 0; i2 < DD_PIPE_HT; i2++) {
        uint32_t hi = (ph0 + i2) & (DD_PIPE_HT - 1);
        if (!g_pipe_ht[hi]) { g_pipe_ht[hi] = (int32_t)g_ds.npipes; break; }
    }
    {   // LARECOMP_MLN_DIRECT_SPVDUMP: dump each distinct shader pair's SPIR-V for offline inspection
        static int spvd = -1;
        if (spvd < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SPVDUMP"); spvd = (e && *e && atoi(e)) ? 1 : 0; }
        if (spvd) {
            const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
            if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
            char path[512];
            snprintf(path, sizeof path, "%s/spv_%p_vs.spv", dir, (void *)sp);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(sp->vs_spv, 4, sp->vs_spv_n, f); fclose(f); }
            snprintf(path, sizeof path, "%s/spv_%p_fs.spv", dir, (void *)sp);
            f = fopen(path, "wb");
            if (f) { fwrite(sp->fs_spv, 4, sp->fs_spv_n, f); fclose(f); }
            dlog("shadow: spvdump pair=%p vs=%u fs=%u vc=%llx fc=%llx vk=%08x fk=%08x", (void *)sp, sp->vs_spv_n, sp->fs_spv_n,
                 (unsigned long long)sp->vs_code, (unsigned long long)sp->fs_code, ds_code_key8(sp->vs_code), ds_code_key8(sp->fs_code));
        }
    }
    return p;
}

// b509: render-target cache.  A scope's RT is a pure function of its attachment views, load ops and clear values;
// the shadow used to create + destroy one MlnRenderTarget per scope per frame.
struct DRtCacheEnt { uint64_t hash; MlnRenderTarget rt; };
static DRtCacheEnt *g_rtc;
static uint32_t g_rtc_n, g_rtc_cap;

// Build a scope RT from the bound textures + snapshotted clear state.
static MlnRenderTarget ds_scope_make_rt(void) {
    DScope *s = &g_ds.sc;
    D *d = &g_ds.ctx;
    MlnAttachmentDescriptor atts[DD_MAX_COLOR]{};
    uint32_t nc = s->ncolor;
    if (nc > DD_MAX_COLOR) nc = DD_MAX_COLOR;
    if (ds_mrt1_on() && nc > 1) nc = 1;
    for (uint32_t i = 0; i < nc; i++) {
        DImg *im = ds_find_img(s->color[i]);
        if (!im || !im->view) {
            if (s->color[i]) return nullptr;
            // b580: sparse MRT - the scope binds a hole at slot i (detached attachment; Vulkan-style
            // VK_FORMAT_UNDEFINED).  Before this the whole scope failed RT creation and was dropped:
            // pass 66 (173 sky/atmosphere draws into the G-buffer incl. c5/c7) and pass 36 (4 draws into c5)
            // never ran, which is why the scene stayed dark/green and the sky had no base fill.
            memset(&atts[i], 0, sizeof atts[i]);
            atts[i].imageResourceView = nullptr;
            atts[i].imageLayout = MLN_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            atts[i].loadOp = MLN_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[i].storeOp = MLN_ATTACHMENT_STORE_OP_DONT_CARE;
            continue;
        }
        MlnResourceView av = ds_img_fmt_view(im, s->color_lv[i], s->color_ly[i], s->cf[i]);  // b576: mip/layer slice view; b655: format-override view (sRGB twin)
        if (!av) return nullptr;
        atts[i].imageResourceView = av;
        atts[i].imageLayout = (ds_fix_mask() & 256) ? MLN_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : MLN_IMAGE_LAYOUT_GENERAL;
        static int dbg_clear = -1;
        if (dbg_clear < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_DEBUG_CLEAR"); dbg_clear = (e && *e && atoi(e)) ? 1 : 0; }
        atts[i].loadOp = (s->color_clear[i] || dbg_clear) ? MLN_ATTACHMENT_LOAD_OP_CLEAR : MLN_ATTACHMENT_LOAD_OP_LOAD;
        atts[i].storeOp = MLN_ATTACHMENT_STORE_OP_STORE;
        for (int k = 0; k < 4; k++) atts[i].clearValue.color.f[k] = s->clear_color[i][k];
        if (dbg_clear) {
            atts[i].clearValue.color.f[0] = 0.25f + 0.1f * (float)i;
            atts[i].clearValue.color.f[1] = 0.75f;
            atts[i].clearValue.color.f[2] = 0.25f;
            atts[i].clearValue.color.f[3] = 1.0f;
        }
    }
    MlnAttachmentDescriptor datt{};
    if (s->depth) {
        DImg *di = ds_find_img(s->depth);
        if (di && di->view) {
            datt.imageResourceView = ds_img_slice_view(di, s->depth_lv, s->depth_ly);
            if (!datt.imageResourceView) return nullptr;
            datt.imageLayout = MLN_IMAGE_LAYOUT_GENERAL;
            datt.loadOp = s->depth_clear ? MLN_ATTACHMENT_LOAD_OP_CLEAR : MLN_ATTACHMENT_LOAD_OP_LOAD;
            datt.storeOp = MLN_ATTACHMENT_STORE_OP_STORE;
            datt.clearValue.depthStencil.depth = s->clear_depth;
            datt.clearValue.depthStencil.stencil = s->clear_stencil;
        }
    }
    MlnRenderTargetDescriptor rtd{};
    rtd.renderArea.size.width = s->w;
    rtd.renderArea.size.height = s->h;
    rtd.layerCount = 1;
    rtd.colorCount = nc;
    rtd.colors = nc ? atts : nullptr;
    rtd.depth = (s->depth && datt.imageResourceView) ? &datt : nullptr;
    uint64_t h = 1469598103934665603ull;
#define DS_RTH(v) do { h ^= (uint64_t)(v); h *= 1099511628211ull; } while (0)
    DS_RTH(s->w); DS_RTH(s->h); DS_RTH(nc);
    for (uint32_t i = 0; i < nc; i++) {
        DS_RTH((uintptr_t)atts[i].imageResourceView);
        DS_RTH((uint32_t)atts[i].loadOp); DS_RTH((uint32_t)atts[i].imageLayout);
        uint32_t bits[4];
        memcpy(bits, atts[i].clearValue.color.f, sizeof bits);
        for (int k = 0; k < 4; k++) DS_RTH(bits[k]);
    }
    DS_RTH((uintptr_t)datt.imageResourceView); DS_RTH((uint32_t)datt.loadOp); DS_RTH((uint32_t)datt.imageLayout);
    {
        uint32_t b[4] = {0, 0, 0, 0};
        memcpy(b, &datt.clearValue, sizeof(b) < sizeof(datt.clearValue) ? sizeof(b) : sizeof(datt.clearValue));
        for (int k = 0; k < 4; k++) DS_RTH(b[k]);
    }
#undef DS_RTH
    for (uint32_t i = 0; i < g_rtc_n; i++)
        if (g_rtc[i].hash == h) return g_rtc[i].rt;
    MlnRenderTarget rt = g_api.CreateRenderTarget(d->dev, &rtd);
    if (!rt) {
        static int rtf;
        if (rtf < 12) { rtf++; dlog("shadow: rtcreate fail %ux%u nc=%u d=%d v0=%p v1=%p", s->w, s->h, nc, rtd.depth ? 1 : 0,
                                     nc ? (void *)atts[0].imageResourceView : nullptr, nc > 1 ? (void *)atts[1].imageResourceView : nullptr); }
        return nullptr;
    }
    if (g_rtc_n == g_rtc_cap) {
        uint32_t ncap = g_rtc_cap ? g_rtc_cap * 2 : 128;
        DRtCacheEnt *nr = (DRtCacheEnt *)realloc(g_rtc, (size_t)ncap * sizeof *nr);
        if (nr) { g_rtc = nr; g_rtc_cap = ncap; }
    }
    if (g_rtc_n < g_rtc_cap) { g_rtc[g_rtc_n].hash = h; g_rtc[g_rtc_n].rt = rt; g_rtc_n++; }
    return rt;
}

// b714: "log once per pointer" set.  ds_fill_binding_set used to do `static void *seen[N]; for (z<n) if (seen[z]==ptr)`
// on every texture binding (the 400-entry tex# list alone is up to 400 compares per binding); same log-once semantics,
// O(1) probe on a fixed 1024-slot pointer hash.  cap = maximum number of entries ever logged (0 slots left = no more logs).
struct DsSeenSet { uintptr_t *ht; int n; int cap; };
static int ds_seen_new(struct DsSeenSet *s, const void *p) {
    if (!s->ht || s->n >= s->cap) return 0;
    uint32_t h = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u) >> 22;  // 10 bits
    for (int z = 0; z < 64; z++) {
        uint32_t i = (h + (uint32_t)z) & 1023u;
        if (s->ht[i] == (uintptr_t)p) return 0;
        if (!s->ht[i]) { s->ht[i] = (uintptr_t)p; s->n++; return 1; }
    }
    s->n = s->cap;  // table jammed (load <= 40% by construction): stop logging
    return 0;
}
// b714: per-entry MlnWriteBindingSet init (replaces the `writes[64] = {}` 64-entry zero-init on every call)
static void ds_bs_write_init(MlnWriteBindingSet *w, MlnBindingSet bs, uint32_t rb, MlnBindingType ty) {
    w->extensionCount = 0; w->extensions = nullptr;
    w->dstSet = bs; w->dstBinding = rb; w->dstArrayElement = 0;
    w->bindingCount = 1; w->bindingType = ty;
    w->imageDescriptor = nullptr; w->bufferDescriptor = nullptr; w->texelBufferResourceView = nullptr;
    w->inlineUniformDescriptor = nullptr; w->accelerationStructure = nullptr;
}

// b509: split into fill (writes all descriptors into an existing set) + create, so the plan cache can reuse a
// persistent binding set and refresh its contents every frame (MlnUpdateBindingSets only).
static void ds_fill_binding_set(MlnBindingSet bs, DPipe *p, uint32_t seti, const DShadowState *st, uint32_t *errs) {
    D *d = &g_ds.ctx;
    if (!p->layouts[seti] || !p->sp->desc_cnt[seti]) return;
    uint32_t cnt = p->sp->desc_cnt[seti];
    if (cnt > 64) cnt = 64;
    static MlnBindingBufferDescriptor bufs[64];
    static MlnBindingImageDescriptor imgs[64];
    static MlnWriteBindingSet writes[64];  // b714: init each entry via ds_bs_write_init (was `= {}` -> 64-entry zero-init per call); single-threaded caller like the bufs/imgs scratch above
    uint32_t nw = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        const MlnShaderBind *b = &p->sp->desc_b[p->sp->desc_off[seti] + i];
        static int bslog;
        int logme = bslog < 12;
        uint32_t ty = b->type;
        uint32_t rb = b->binding;
        uint32_t sb = rb & 127u;  // translated FS bindings are +128; semantic NVN binding is low 7 bits
        int stg = p->sp->desc_stg[p->sp->desc_off[seti] + i];
        int slot = stg ? 1 : 0;  // state tables are indexed by stage (0=VS, 1=FS), not descriptor set
        int kind = 0;  // 0 skip, 1 buffer, 2 image
        if (ty == 6 || ty == 7 || ty == 8 || ty == 9) {
            int is_ssbo = (ty == 7 || ty == 9);
            MlnResource r = g_ds.dummy_buf;
            MlnDeviceSize range = 64;
            uint64_t boff = 0;
            if (is_ssbo) {
                if (sb < DS_SHADOW_SSBO_SLOTS) {
                    const DShadowBuf *ub = &st->ssbo[slot][sb];
                    if (ub->valid && ub->addr) {
                        uint32_t sz = ub->size ? ub->size : 256;
                        if (sz > 65536) sz = 65536;
                        MlnResource sr; uint32_t srng; uint64_t soff = 0;
                        if (ds_snap_buf(ub->addr, sz, MLN_BUFFER_USAGE_STORAGE_BUFFER_BIT, &sr, &srng, &soff)) { r = sr; range = srng; boff = soff; }
                    }
                } else if (sb == 22) {
                    range = 4096;  // GMiss zero stand-in
                } else if (sb == 21 && g_dgmem.gfast_res) {
                    r = g_dgmem.gfast_res;
                    range = g_dgmem.gfast_bytes;  // GFast: this draw's copy of the stages' heap ranges (ds_gmem_prepare)
                    boff = g_dgmem.gfast_off;
                } else if (sb == 17 || sb == 20 || sb == 21) {
                    range = 65536;  // GMem / GMap / GFast zero stand-ins (capped to dummy size)
                }
            } else {
                if ((rb == 100 && p->vs_texsz_fix) || (rb == 228 && p->fs_texsz_fix)) {
                    // b619: DsTexSz table for the rewritten VS tsize helpers: real sizes of the VS texture units
                    // b663: DsTexSzF (FS binding 228) for the rewritten FS helpers: width/height/layers of the FS units
                    //       (the shadow-array layer clamp and texel math in the defer-lighting FS use them)
                    uint32_t tsz[64];
                    memset(tsz, 0, sizeof tsz);
                    int fstg = (rb == 228);
                    uint32_t ntx = fstg ? p->sp->fs_ntex : p->sp->vs_ntex;
                    for (uint32_t ti = 0; ti < 16; ti++) {
                        if (ti >= ntx) break;
                        const MlnShaderTexSrc *tx = fstg ? &p->sp->fs_tex[ti] : &p->sp->vs_tex[ti];
                        if (tx->bindless) continue;
                        uint32_t tslot = tx->slot != 0xffff ? (uint32_t)tx->slot : ti;
                        if (tslot >= DS_SHADOW_TEX_SLOTS) continue;
                        const DShadowTex *tb = &st->tex[fstg ? 1 : 0][tslot];
                        if (!tb->valid) tb = &st->tex[fstg ? 0 : 1][tslot];
                        if (tb->valid) {
                            tsz[ti * 4 + 0] = tb->width; tsz[ti * 4 + 1] = tb->height;
                            tsz[ti * 4 + 2] = tb->layers ? tb->layers : 1;
                            static int shl = -1; static int shn_log;
                            if (shl < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SHTRACE"); shl = (e && *e) ? atoi(e) : 0; }
                            if (shl && shn_log < 64) { shn_log++; dlog("shadow: texsz%s fs=%08x ti=%u slot=%u %ux%ux%u lv=%u", fstg ? "FS" : "VS",
                                ds_code_key8(p->sp->fs_code), ti, tslot, tb->width, tb->height, tb->layers, tb->levels); }
                        }
                    }
                    MlnResource tr = nullptr;
                    uint64_t toff = ds_arena_alloc((uint32_t)sizeof tsz, &tr);
                    uint8_t *tm = (toff != UINT64_MAX && tr) ? ds_arena_ptr(tr, toff) : nullptr;
                    if (tm) { memcpy(tm, tsz, sizeof tsz); r = tr; range = (uint32_t)sizeof tsz; boff = toff; }
                    else range = 64;
                } else if (sb == 18 && g_ds.rscale_ok) {
                    r = g_ds.rscale.res;
                    range = g_ds.rscale.size;
                } else if (sb == 1) {
                    uint32_t sz = stg ? p->sp->fs_const_size : p->sp->vs_const_size;
                    uint64_t ca = stg ? p->sp->fs_const_addr : p->sp->vs_const_addr;
                    if (sz < 16) sz = 16;
                    if (sz > 65536) sz = 65536;
                    if (ca) {
                        if (g_trace_tex) {
                            const float *fc = (const float *)(uintptr_t)ca;
                            dlog("shadow: bigcb1 fs=%08x sb=1 sz=%u f0..3=%.6g %.6g %.6g %.6g", ds_code_key8(p->sp->fs_code), sz, fc[0], fc[1], fc[2], fc[3]);
                        }
                        MlnResource sr; uint32_t srng; uint64_t soff = 0;
                        if (ds_snap_buf(ca, sz, MLN_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &sr, &srng, &soff)) { r = sr; range = srng; boff = soff; }
                    }
                } else if (sb == 20 && g_dgmem.gmap_res) {
                    r = g_dgmem.gmap_res;
                    range = (uint32_t)sizeof g_dgmap_tab;  // GMap table of this draw's GFast copy
                    boff = g_dgmem.gmap_off;
                } else if (sb == 0) {
                    // driver constant buffer: the stage's storage-buffer table (Vulkan vk_desc_bind_inner b==0)
                    const uint32_t *cbsz = stg ? p->sp->fs_cbuf_size : p->sp->vs_cbuf_size;
                    uint32_t sz = cbsz[0] ? cbsz[0] : 256;
                    if (sz > 0x800) sz = 0x800;
                    if (sz < 16) sz = 16;
                    MlnResource cr = nullptr;
                    uint64_t coff = ds_arena_alloc(sz, &cr);
                    uint8_t *cm = (cr && coff != UINT64_MAX) ? ds_arena_ptr(cr, coff) : nullptr;
                    if (cr && cm) {
                        memset(cm, 0, sz);
                        uint32_t base = 0x110 + 0x100 * (stg ? 4 : 0);
                        for (int q = 0; q < 16; q++) {
                            uint32_t off = base + 16u * (uint32_t)q;
                            if (off + 12 > sz) break;
                            const DShadowBuf *sb2 = &st->ssbo[slot][q];
                            uint32_t *e = (uint32_t *)(cm + off);
                            uint64_t a = sb2->valid ? sb2->addr : 0;
                            e[0] = (uint32_t)a; e[1] = (uint32_t)(a >> 32); e[2] = sb2->valid ? sb2->size : 0;
                        }
                        r = cr; range = sz; boff = coff;
                    } else range = 256;
                } else if (sb == 19) {
                    range = 32;  // Tint zeros
                } else if (sb == 23) {
                    range = 1040;  // CBPATCH window table zeros
                } else if (sb == 17 || sb == 20 || sb == 21) {
                    range = 65536;
                } else if (sb == 22) {
                    range = 4096;
                } else if (sb >= 3 && sb < 3 + DS_SHADOW_UNI_SLOTS) {
                    const DShadowBuf *ub = &st->uni[slot][sb - 3];
                    {
                        static int lcb = -2; static char lfs[64]; static int ln;
                        if (lcb == -2) { const char *e = getenv("LARECOMP_MLN_DIRECT_LOG_CB"); lcb = (e && *e) ? 1 : 0; if (lcb) snprintf(lfs, sizeof lfs, "%s", e); }
                        if (lcb && g_ds_capture_now && ln < 12) {
                            uint32_t fk = ds_code_key8(p->sp->fs_code);
                            char tok[16]; snprintf(tok, sizeof tok, "%08x", fk);
                            if (strstr(lfs, tok) && ub->valid && ub->addr && ub->size >= 128 && stg == 1) {
                                const float *fu = (const float *)(uintptr_t)ub->addr;
                                ln++;
                                dlog("shadow: logcb fs=%08x sb=%u size=%u f0..7=%.4g %.4g %.4g %.4g %.4g %.4g %.4g %.4g f8..15=%.4g %.4g %.4g %.4g %.4g %.4g %.4g %.4g f24..27=%.4g %.4g %.4g %.4g",
                                     fk, sb, ub->size, fu[0], fu[1], fu[2], fu[3], fu[4], fu[5], fu[6], fu[7],
                                     fu[8], fu[9], fu[10], fu[11], fu[12], fu[13], fu[14], fu[15],
                                     fu[24], fu[25], fu[26], fu[27]);
                                dlog("shadow: logcb_blc fs=%08x blc=%.4g %.4g %.4g %.4g", fk, st->blend_const[0], st->blend_const[1], st->blend_const[2], st->blend_const[3]);
                            }
                        }
                    }
                    if (ub->valid && ub->addr) {
                        // b623: probe the foliage alpha-test threshold cb7[38][1] (float index 153 of the 624-byte FS block)
                        if (stg == 1 && ub->size == 624) {
                            static uint64_t cbseen[16]; static int cbn;
                            int known = 0;
                            for (int z = 0; z < cbn; z++) if (cbseen[z] == ub->addr) { known = 1; break; }
                            if (!known && cbn < 16) {
                                cbseen[cbn++] = ub->addr;
                                const float *fu = (const float *)(uintptr_t)ub->addr;
                                dlog("shadow: cb624 fs=%08x addr=%llx f152=%.6g f153=%.6g f154=%.6g f155=%.6g",
                                     ds_code_key8(p->sp->fs_code), (unsigned long long)ub->addr,
                                     (double)fu[152], (double)fu[153], (double)fu[154], (double)fu[155]);
                            }
                        }
                        uint32_t sz = ub->size ? ub->size : 256;
                        if (sz > 65536) sz = 65536;
                        if (sz < 16) sz = 16;
                        MlnResource sr; uint32_t srng; uint64_t soff = 0;
                        if (ds_snap_buf(ub->addr, sz, MLN_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &sr, &srng, &soff)) { r = sr; range = srng; boff = soff; }
                    }
                }
            }
            if (r == g_ds.dummy_buf && range > 65536) range = 65536;
            bufs[i].bufferResource = r;
            bufs[i].offset = boff;
            bufs[i].range = range;
            ds_bs_write_init(&writes[nw], bs, rb, (MlnBindingType)ty);  // b714
            writes[nw].bufferDescriptor = &bufs[i];
            nw++;
            kind = 1;
            if (g_trace_tex) dlog("shadow: bigbuf set=%u bind=%u sb=%u ty=%u range=%u res=%p dummy=%d", seti, rb, sb, ty, range, (void *)r, r == g_ds.dummy_buf);
        } else if (ty == 0 || ty == 1 || ty == 2) {  // sampler / combined / sampled image
            MlnResourceView v = g_ds.white_view;
            MlnSampler smp = g_ds.sampler;
            uint32_t ti = sb >= 32 ? sb - 32 : sb;
            uint32_t tslot = ti;
            const MlnShaderTexSrc *tx = nullptr;
            const DShadowTex *tbx = nullptr;
            const char *tsrc = "white";
            int txarr = 0;  // b481: shader samples this binding through an array sampler (TEXTYPE_2D_ARRAY=4)
            int txcube = 0;  // b607: samplerCube binding (TEXTYPE_CUBE=3) -> needs a real CUBE view on Maleoon
            int txcubearr = 0;  // b712: samplerCubeArray binding (TEXTYPE_CUBE_ARRAY=5) -> needs a CUBE_ARRAY view on Maleoon
            if (sb >= 32 && ti < MLN_SHADER_MAX_TEX) {
                tx = stg ? p->sp->fs_tex : p->sp->vs_tex;
                uint32_t ntx = stg ? p->sp->fs_ntex : p->sp->vs_ntex;
                if (ti < ntx) {
                    if (tx[ti].slot != 0xffff) tslot = tx[ti].slot;
                    if (tx[ti].type == 4) txarr = 1;
                    if (tx[ti].type == 5) txcubearr = 1;
                    if (tx[ti].type == 3) txcube = 1;
                    if (tx[ti].bindless) { g_ds.stat_miss_tex++; tslot = 0xffff; }
                }
            }
            if (tslot < DS_SHADOW_TEX_SLOTS) {
                const DShadowTex *tb = &st->tex[slot][tslot];
                if (!tb->valid) tb = &st->tex[slot ^ 1][tslot];
                if (tb->valid && tb->ptr) {
                    tbx = tb;
                    smp = ds_sampler_for(tb);
                    static uintptr_t seen_t_ht[1024]; static struct DsSeenSet seen_t = { nullptr, 0, 400 };
                    if (!seen_t.ht) seen_t.ht = seen_t_ht;
                    if (ds_seen_new(&seen_t, tb->ptr)) {  // b714: was a linear scan over up to 400 pointers per binding
                        dlog("shadow: tex#%d ptr=%p fmt=%x %dx%dx%d lv=%u ly=%u stride=%u flags=%x target=%u data=%llx sz=%llu swz=%u,%u,%u,%u vm=%x vfmt=%x smp=%u/%u/%u wrap=%u/%u/%u lod=%g..%g",
                             seen_t.n, tb->ptr, tb->tformat, tb->width, tb->height, tb->depth, tb->levels, tb->layers,
                             tb->stride, tb->flags, tb->target, (unsigned long long)tb->data_addr, (unsigned long long)tb->data_size,
                             tb->swz[0], tb->swz[1], tb->swz[2], tb->swz[3], tb->view_mask, tb->view_format,
                             tb->smp_mag_filter, tb->smp_min_filter, tb->smp_mip_filter, tb->smp_wrap_s, tb->smp_wrap_t, tb->smp_wrap_r,
                             tb->smp_lod_min, tb->smp_lod_max);
                    }
                    DImg *im = ds_find_img(tb->ptr);
                    DTex *utx = nullptr;
                    if (im && im->view) {
                        tsrc = "rt";
                        /*DP*/
                        static uintptr_t seen_rt_ht[1024]; static struct DsSeenSet seen_rt = { nullptr, 0, 24 };
                        if (!seen_rt.ht) seen_rt.ht = seen_rt_ht;
                        if (ds_seen_new(&seen_rt, tb->ptr)) dlog("shadow: rtbind ptr=%p rt=%p data=%llx %dx%d", tb->ptr, im->key, (unsigned long long)im->data_addr, im->w, im->h);  // b714
                        uint32_t vlv = 0;  // b548: sample the bound mip view of an RT image, not always level 0
                        if ((tb->view_mask & 1) && tb->view_level_min > 0) vlv = (uint32_t)tb->view_level_min;
                        if (im->is3d) {  // b654: 3D RT (8x8x8 colour LUT) -> its 3D view for a sampler3D binding
                            v = im->view;
                            static int n3d;
                            if (n3d < 8) { n3d++; dlog("shadow: rt3d sample D%d %ux%ux%u fmt=%d txtype=%d v=%p (base 3D view)", (int)(im - g_ds.imgs), im->w, im->h, im->d3, (int)im->fmt, tx ? (int)tx[ti].type : -1, (void *)v); }
                        } else if (txcubearr) v = ds_img_cubearr_view(im);  // b712: samplerCubeArray over a cubemap RT
                        else if (txcube) v = ds_img_cube_view(im);  // b607: samplerCube over a 6-layer sky/env cubemap
                        else if (txarr) v = ds_img_array_view(im);  // b576: full 2D_ARRAY view (all layers + mips)
                        else {
                            uint32_t vly = (tb->view_mask & 2) ? (uint32_t)(tb->view_layer_min > 0 ? tb->view_layer_min : 0) : 0;
                            v = (vly || vlv) ? ds_img_slice_view(im, vlv, vly) : ds_img_mips_view(im);  // b587: full-mip view
                        }
                        v = ds_rt_swz_view(im, tbx, v, txcubearr ? (im->layers > 6 ? 3 : 2) : (txarr ? 1 : (txcube ? 2 : 0)));  // b647/b660/b712/b713: guest view components, same view type as the bind
                        if (g_trace_tex)  // b576: full texture + RT-image description for the rt-sampled binding
                            dlog("shadow: logktex ptr=%p tfmt=%x vfmt=%x %dx%dx%d tlv=%u tlay=%u tgt=%u str=%u flg=%x vm=%x vly=%d..%d vlv=%d..%d | D%d %ux%u fmt=%d ilv=%u ilay=%u asp=%x data=%llx sz=%llu v=%p arr=%d use_vlv=%u",
                                 tbx->ptr, tbx->tformat, tbx->view_format, tbx->width, tbx->height, tbx->depth, tbx->levels, tbx->layers,
                                 tbx->target, tbx->stride, tbx->flags, tbx->view_mask, tbx->view_layer_min, tbx->view_layer_max,
                                 tbx->view_level_min, tbx->view_level_max, (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt,
                                 im->levels, im->layers, (unsigned)im->aspect, (unsigned long long)im->data_addr, (unsigned long long)im->data_size,
                                 (void *)v, txarr, vlv);
                        {   // b596: LARECOMP_MLN_DIRECT_RTVIEW=<fs8>:<mode>  0=base view 1=mips view(default) >=2=slice level (mode-2)
                            static int rtv_init = -1; static char rtv_fs[16]; static int rtv_mode;
                            if (rtv_init < 0) { rtv_init = 0; const char *e = getenv("LARECOMP_MLN_DIRECT_RTVIEW"); if (e && *e) { const char *c = strchr(e, ':'); if (c && c - e < 16 && c[1]) { memcpy(rtv_fs, e, (size_t)(c - e)); rtv_fs[c - e] = 0; rtv_mode = atoi(c + 1); rtv_init = 1; } } }
                            if (rtv_init == 1) {
                                char tok[16]; snprintf(tok, sizeof tok, "%08x", ds_code_key8(p->sp->fs_code));
                                if (!strcmp(tok, rtv_fs)) {
                                    if (rtv_mode == 0) v = im->view;
                                    else if (rtv_mode >= 2) v = ds_img_level_view(im, (uint32_t)(rtv_mode - 2));
                                    dlog("shadow: rtview fs=%s mode=%d D%d lv=%u -> %p (base=%p mips=%p)", rtv_fs, rtv_mode, (int)(im - g_ds.imgs), im->levels, (void *)v, (void *)im->view, (void *)im->view_mips);
                                }
                            }
                        }
                        if (g_trace_tex)
                            dlog("shadow: bigsmp fs=%08x sb=%u tsrc=%s ptr=%p %ux%u lv=%u vm=%x mag=%u min=%u mip=%u wrap=%u/%u/%u lmin=%g lmax=%g bias=%g cmp=%u vlv=%u",
                                 ds_code_key8(p->sp->fs_code), sb, tsrc, tbx->ptr, tbx->width, tbx->height, tbx->levels, tbx->view_mask,
                                 (unsigned)tbx->smp_mag_filter, (unsigned)tbx->smp_min_filter, (unsigned)tbx->smp_mip_filter,
                                 (unsigned)tbx->smp_wrap_s, (unsigned)tbx->smp_wrap_t, (unsigned)tbx->smp_wrap_r,
                                 tbx->smp_lod_min, tbx->smp_lod_max, tbx->smp_lod_bias, (unsigned)tbx->smp_compare, vlv);
                    } else if (tb->data_addr) {
                        DImg *alias = nullptr;
                        for (uint32_t k = 0; k < g_ds.nimgs; k++) {
                            DImg *c = &g_ds.imgs[k];
                            if (c->is_rt && c->data_addr == tb->data_addr && c->w == tb->width && c->h == tb->height) { alias = c; break; }
                        }
                        if (alias && alias->view) {
                            tsrc = "alias";
                            static uintptr_t seen_al_ht[1024]; static struct DsSeenSet seen_al = { nullptr, 0, 24 };
                            if (!seen_al.ht) seen_al.ht = seen_al_ht;
                            if (ds_seen_new(&seen_al, tb->ptr)) dlog("shadow: rtalias ptr=%p rt=%p data=%llx %dx%d fmt=%x", tb->ptr, alias->key, (unsigned long long)alias->data_addr, alias->w, alias->h, tb->tformat);  // b714
                            uint32_t vlv = 0;
                            if ((tb->view_mask & 1) && tb->view_level_min > 0) vlv = (uint32_t)tb->view_level_min;
                            if (txcubearr) v = ds_img_cubearr_view(alias);
                            else if (txcube) v = ds_img_cube_view(alias);
                            else if (txarr) v = ds_img_array_view(alias);
                            else {
                                uint32_t vly = (tb->view_mask & 2) ? (uint32_t)(tb->view_layer_min > 0 ? tb->view_layer_min : 0) : 0;
                                v = (vly || vlv) ? ds_img_slice_view(alias, vlv, vly) : ds_img_mips_view(alias);
                            }
                        } else {
                            for (uint32_t k = 0; k < g_ds.nimgs; k++) {
                                DImg *c = &g_ds.imgs[k];
                                if (c->is_rt && c->data_addr == tb->data_addr && (c->w != tb->width || c->h != tb->height)) {
                                    static uintptr_t seen_dm_ht[1024]; static struct DsSeenSet seen_dm = { nullptr, 0, 16 };
                                    if (!seen_dm.ht) seen_dm.ht = seen_dm_ht;
                                    if (ds_seen_new(&seen_dm, tb->ptr)) dlog("shadow: rtalias-dim ptr=%p rt=%p data=%llx rt=%dx%d tex=%ux%u fmt=%x", tb->ptr, c->key, (unsigned long long)c->data_addr, c->w, c->h, tb->width, tb->height, tb->tformat);  // b714
                                    break;
                                }
                            }
                            {
                                static uintptr_t seen_g_ht[1024]; static struct DsSeenSet seen_g = { nullptr, 0, 24 };
                                if (!seen_g.ht) seen_g.ht = seen_g_ht;
                                if (ds_seen_new(&seen_g, tb->ptr)) dlog("shadow: texguest ptr=%p fmt=%x %dx%d data=%llx sz=%llu", tb->ptr, tb->tformat, tb->width, tb->height, (unsigned long long)tb->data_addr, (unsigned long long)tb->data_size);  // b714
                            }
                            if ((utx = ds_get_tex(tb)) != nullptr) { v = ds_tex_view_swz(utx, tb, txarr); tsrc = "guest"; }
                            else { g_ds.stat_miss_tex++; tsrc = "guestfail"; }
                        }
                    } else if ((utx = ds_get_tex(tb)) != nullptr) { v = ds_tex_view_swz(utx, tb, txarr); tsrc = "guest"; }
                    else { g_ds.stat_miss_tex++; tsrc = "guestfail"; }
                } else tsrc = "invalid";
            }
            {   // LARECOMP_MLN_DIRECT_PROBETEX: A/B swap one sampled image for the solid-colour probe
                int pm = ds_probetex_mode();
                if (pm && g_ds.probe_view && tbx) {
                    int want = ((pm & 1) && !strcmp(tsrc, "guest")) || ((pm & 2) && !strcmp(tsrc, "rt"));
                    // b496: PROBEONCE=1 replaces only the very first rt-sampled bind (tests whether a
                    // pipeline-written rt can be sampled by the NEXT pass)
                    static int once_used;
                    const char *eo = getenv("LARECOMP_MLN_DIRECT_PROBEONCE");
                    if (eo && *eo && atoi(eo)) { if (once_used) want = 0; else { if (want) once_used = 1; } }
                    if (want) { v = g_ds.probe_view; tsrc = "probe"; }
                }
            }
            {   // b661 shadow trace (LARECOMP_MLN_DIRECT_SHTRACE=1): first binding of each (fs,sb,src) that samples a
                // depth RT or a multi-layer/896 image, with the NVN tex/sampler state, the resolved view and the compare op
                static int shtr = -1;
                if (shtr < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SHTRACE"); shtr = (e && *e) ? atoi(e) : 0; }
                if (shtr && tbx) {  // b714: ds_find_img() only when the trace is on (was an unconditional lookup per binding)
                    DImg *sim = ds_find_img(tbx->ptr);
                    if ((sim && (sim->is_depth || sim->w == 896 || sim->h == 896 || sim->layers > 1)) ||
                        tbx->layers > 1 || tbx->height == 896 || tbx->width == 896) {
                    static uint64_t shseen[128]; static int shn;
                    uint32_t fk8 = ds_code_key8(p->sp->fs_code);
                    uint64_t kk = ((uint64_t)fk8 << 32) ^ ((uint64_t)(sb & 127) << 24) ^ ((uint64_t)(txarr ? 1 : 0) << 20) ^
                                  ((uint64_t)(txcube ? 1 : 0) << 21) ^ (uint64_t)(unsigned char)tsrc[0] ^ ((uint64_t)(unsigned char)tsrc[1] << 8);
                    int fnd = 0;
                    for (int z = 0; z < shn; z++) if (shseen[z] == kk) { fnd = 1; break; }
                    if (!fnd && shn < 128) {
                        shseen[shn++] = kk;
                        uint32_t scmp = 0;
                        for (uint32_t z = 0; z < g_ds_nsmps; z++) if (g_ds_smps[z].s == smp) { scmp = g_ds_smps[z].k.cmp; break; }
                        dlog("shadow: shtrace fs=%08x sb=%u txtype=%d arr=%d cube=%d tsrc=%s view=%p smp=%p scmp=%u sop=%d | tb ptr=%p fmt=%x vf=%x %ux%ux%u lv=%u lay=%u tgt=%u vm=%x vly=%d..%d vlv=%d..%d swz=%u,%u,%u,%u smp=%u/%u/%u wrap=%u/%u/%u lod=%g..%g bias=%g cmp=%u brd=%08x,%08x,%08x,%08x | sim D%d %ux%u fmt=%d depth=%d lay=%u lv=%u asp=%x d3=%u",
                             fk8, sb, (tx && ti < MLN_SHADER_MAX_TEX) ? (int)tx[ti].type : -1, txarr, txcube, tsrc, (void *)v,
                             (void *)smp, scmp, (int)ds_cmp_op((uint8_t)scmp),
                             tbx->ptr, tbx->tformat, tbx->view_format, tbx->width, tbx->height, tbx->depth, tbx->levels, tbx->layers,
                             tbx->target, tbx->view_mask, tbx->view_layer_min, tbx->view_layer_max, tbx->view_level_min, tbx->view_level_max,
                             tbx->swz[0], tbx->swz[1], tbx->swz[2], tbx->swz[3],
                             tbx->smp_mag_filter, tbx->smp_min_filter, tbx->smp_mip_filter, tbx->smp_wrap_s, tbx->smp_wrap_t, tbx->smp_wrap_r,
                             tbx->smp_lod_min, tbx->smp_lod_max, tbx->smp_lod_bias, (unsigned)tbx->smp_compare,
                             tbx->smp_border[0], tbx->smp_border[1], tbx->smp_border[2], tbx->smp_border[3],
                             sim ? (int)(sim - g_ds.imgs) : -1, sim ? sim->w : 0, sim ? sim->h : 0, sim ? (int)sim->fmt : -1,
                             sim ? (int)sim->is_depth : -1, sim ? sim->layers : 0, sim ? sim->levels : 0,
                             sim ? (unsigned)sim->aspect : 0u, sim ? sim->d3 : 0);
                    }
                    }
                }
            }
            {   // b664: SHTRACE>=2 dumps EVERY binding of the four shadow-lighting FS keys (inputs inventory)
                static int fsin = -1;
                if (fsin < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SHTRACE"); fsin = (e && *e) ? atoi(e) : 0; }
                if (fsin >= 2) {
                    uint32_t fk8b = ds_code_key8(p->sp->fs_code);
                    // b665: also inventory the deferred-lighting / shadow-blur / forward FS that consume D170 (448x448x3 R16),
                    // the far-shadow (2000x1600) and the cubemap probes.
                    if (fk8b == 0x8c42c9bcu || fk8b == 0x6e5c0c0eu || fk8b == 0x2a77d31au || fk8b == 0x74206931u ||
                        fk8b == 0xaaed7dc1u || fk8b == 0xff81794du || fk8b == 0x3e0b11fbu || fk8b == 0x0f2db3c5u ||
                        fk8b == 0xd78314e0u || fk8b == 0x96e5acd9u ||
                        fk8b == 0xb481157au || fk8b == 0x0d9a9bacu || fk8b == 0x0f68c27du || fk8b == 0x5b0d2fccu ||
                        fk8b == 0xf607b5abu || fk8b == 0x83398146u || fk8b == 0xa8fbe986u || fk8b == 0xec9c39a5u ||
                        fk8b == 0x88504546u || fk8b == 0x966dae9au || fk8b == 0x513a7bc2u || fk8b == 0xe1079104u ||
                        fk8b == 0x93be9efeu || fk8b == 0x003bf0cbu) {
                        static uint32_t fsinseen[256]; static int fsinn;
                        uint32_t kk2 = (fk8b << 6) ^ (uint32_t)(sb & 63) ^ (uint32_t)((tsrc[0] == 'g' ? 1 : tsrc[0] == 'r' ? 2 : 3) << 12);
                        int fnd2 = 0;
                        for (int z = 0; z < fsinn; z++) if (fsinseen[z] == kk2) { fnd2 = 1; break; }
                        if (!fnd2 && fsinn < 256) {
                            fsinseen[fsinn++] = kk2;
                            if (!tbx) {
                                dlog("shadow: fsin fs=%08x vs=%08x sb=%u ty=%u tslot=%d txtype=%d arr=%d cube=%d tsrc=%s (no tb)",
                                     fk8b, ds_code_key8(p->sp->vs_code), sb, ty, (int)tslot,
                                     (tx && ti < MLN_SHADER_MAX_TEX) ? (int)tx[ti].type : -1, txarr, txcube, tsrc);
                            } else {
                            DImg *sim2 = ds_find_img(tbx->ptr);
                            dlog("shadow: fsin fs=%08x vs=%08x sb=%u ty=%u tslot=%d txtype=%d arr=%d cube=%d tsrc=%s view=%p smp=%p | tb ptr=%p fmt=%x vf=%x %ux%ux%u lv=%u lay=%u tgt=%u vly=%d..%d vlv=%d..%d swz=%u,%u,%u,%u mag=%u min=%u mip=%u wrap=%u/%u/%u cmp=%u brd=%08x,%08x,%08x,%08x | sim D%d %ux%u fmt=%d depth=%d lay=%u lv=%u",
                                 fk8b, ds_code_key8(p->sp->vs_code), sb, ty, (int)tslot,
                                 (tx && ti < MLN_SHADER_MAX_TEX) ? (int)tx[ti].type : -1, txarr, txcube, tsrc, (void *)v, (void *)smp,
                                 tbx->ptr, tbx->tformat, tbx->view_format, tbx->width, tbx->height, tbx->depth, tbx->levels, tbx->layers,
                                 tbx->target, tbx->view_layer_min, tbx->view_layer_max, tbx->view_level_min, tbx->view_level_max,
                                 tbx->swz[0], tbx->swz[1], tbx->swz[2], tbx->swz[3],
                                 tbx->smp_mag_filter, tbx->smp_min_filter, tbx->smp_mip_filter,
                                 tbx->smp_wrap_s, tbx->smp_wrap_t, tbx->smp_wrap_r, (unsigned)tbx->smp_compare,
                                 tbx->smp_border[0], tbx->smp_border[1], tbx->smp_border[2], tbx->smp_border[3],
                                 sim2 ? (int)(sim2 - g_ds.imgs) : -1, sim2 ? sim2->w : 0, sim2 ? sim2->h : 0, sim2 ? (int)sim2->fmt : -1,
                                 sim2 ? (int)sim2->is_depth : -1, sim2 ? sim2->layers : 0, sim2 ? sim2->levels : 0);
                            }
                        }
                    }
                }
            }
            imgs[i].sampler = smp;
            imgs[i].imageResourceView = v;
            /*DP*/
            imgs[i].imageLayout = MLN_IMAGE_LAYOUT_GENERAL;
            ds_bs_write_init(&writes[nw], bs, rb, (ty == 1) ? MLN_BINDING_TYPE_COMBINED_IMAGE_SAMPLER
                                                            : (ty == 2 ? MLN_BINDING_TYPE_SAMPLED_IMAGE : MLN_BINDING_TYPE_SAMPLER));  // b714
            writes[nw].imageDescriptor = &imgs[i];
            nw++;
            kind = 2;
            if (g_trace_tex || (g_ds_capture_now && g_ds.sc.w == 480 && g_ds.sc.h == 272)) dlog("shadow: bigbind set=%u bind=%u sb=%u ty=%u stg=%d ntx=%u ptr=%p %dx%d fmt=%x data=%llx src=%s arr=%d txtype=%d txslot=%d view=%p smp=%p", seti, rb, sb, ty, stg, (unsigned)(stg ? p->sp->fs_ntex : p->sp->vs_ntex), tbx ? tbx->ptr : nullptr, tbx ? tbx->width : 0, tbx ? tbx->height : 0, tbx ? tbx->tformat : 0, tbx ? (unsigned long long)tbx->data_addr : 0ull, tsrc, txarr, (tx && ti < MLN_SHADER_MAX_TEX) ? (int)tx[ti].type : -1, (int)tslot, (void *)v, (void *)smp);
            if (logme) dlog("shadow: bs set=%u bind=%u(sb=%u) ty=%u img view=%p white=%d", seti, rb, sb, ty, (void *)v,
                            v == g_ds.white_view);
        } else {
            g_ds.stat_unsupported++;
        }
        if (logme && kind == 1)
            dlog("shadow: bs set=%u bind=%u(sb=%u) ty=%u buf=%p range=%llu", seti, rb, sb, ty, (void *)bufs[i].bufferResource,
                 (unsigned long long)bufs[i].range);
        if (logme) bslog++;
    }
    if (nw) {
        // b714: the crash-trace string ("fill.UBS ...", up to 440 bytes via one snprintf per binding + one more in
        // mlnVkSetLastDbg) used to be built on EVERY binding set of EVERY draw.  It only matters when a driver crash
        // inside UpdateBindingSets has to be located -> opt-in via LARECOMP_MLN_DIRECT_BSDBG=1.
        static int bsdbg = -1;
        if (bsdbg < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_BSDBG"); bsdbg = (e && *e && atoi(e)) ? 1 : 0; }
        if (bsdbg) {
            char db[440]; int o = 0;
            o += snprintf(db + o, sizeof db - (size_t)o, "fill.UBS set=%u nw=%u", seti, nw);
            for (uint32_t z = 0; z < nw && o < 360; z++) {
                if (writes[z].bufferDescriptor)
                    o += snprintf(db + o, sizeof db - (size_t)o, " | b%u t%d buf=%p+%llu/%llu", writes[z].dstBinding,
                                  (int)writes[z].bindingType, (void *)writes[z].bufferDescriptor->bufferResource,
                                  (unsigned long long)writes[z].bufferDescriptor->offset,
                                  (unsigned long long)writes[z].bufferDescriptor->range);
                else if (writes[z].imageDescriptor)
                    o += snprintf(db + o, sizeof db - (size_t)o, " | b%u t%d img=%p smp=%p", writes[z].dstBinding,
                                  (int)writes[z].bindingType, (void *)writes[z].imageDescriptor->imageResourceView,
                                  (void *)writes[z].imageDescriptor->sampler);
            }
            mlnVkSetLastDbg(db);
        }
        uint64_t ubs0 = ds_now_ns();
        g_api.UpdateBindingSets(d->dev, nw, writes, 0, nullptr);
        g_ds_t_bsupd_ns += ds_now_ns() - ubs0;
    }
}

// b643: binding-set pool for the old (per-draw) path.  b642 split showed ds = 38.9ms of which DestroyBindingSet
// is 25.3ms (~6.5us/set) and CreateBindingSet 7.3ms (~1.9us/set): every draw creates 1 BS and the frame end
// destroys it after QueueWaitIdle.  A binding set is only a (layout, seti) container whose contents are rewritten
// every frame by ds_fill_binding_set (UpdateBindingSets, 6ms), so keep them alive in a per-(layout,seti) free
// list and recycle across frames.  Semantics identical: still refilled fresh before each use.
#define DS_BSPOOL_KEYS 2048
#define DS_BSPOOL_STACK 256
struct DsBsPoolSlot { const void *layout; uint32_t seti; uint32_t n; MlnBindingSet bs[DS_BSPOOL_STACK]; };
static DsBsPoolSlot g_bspool[DS_BSPOOL_KEYS];
static int g_bspool_on = -1;
static uint64_t g_bspool_hit, g_bspool_miss, g_bspool_put, g_bspool_ovf;
static int ds_bspool_on(void) {
    if (g_bspool_on < 0) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_BSPOOL");
        g_bspool_on = (e && *e && atoi(e) == 0) ? 0 : 1;
    }
    return g_bspool_on;
}
static uint32_t ds_bspool_hash(const void *layout, uint32_t seti) {
    return (uint32_t)((((uintptr_t)layout >> 4) * 2654435761u) ^ (seti * 40503u)) & (DS_BSPOOL_KEYS - 1);
}
static MlnBindingSet ds_bspool_take(const void *layout, uint32_t seti) {
    if (!ds_bspool_on() || !layout) return nullptr;
    uint32_t h = ds_bspool_hash(layout, seti);
    for (uint32_t k = 0; k < 64; k++) {
        DsBsPoolSlot *s = &g_bspool[(h + k) & (DS_BSPOOL_KEYS - 1)];
        if (!s->layout) break;
        if (s->layout == layout && s->seti == seti) {
            if (s->n) { g_bspool_hit++; return s->bs[--s->n]; }
            break;
        }
    }
    g_bspool_miss++;
    return nullptr;
}
static int ds_bspool_give(const void *layout, uint32_t seti, MlnBindingSet bs) {
    // returns 1 when stored (caller must NOT destroy), 0 when the pool is full/off (caller destroys)
    if (!ds_bspool_on() || !layout || !bs) return 0;
    uint32_t h = ds_bspool_hash(layout, seti);
    for (uint32_t k = 0; k < 64; k++) {
        DsBsPoolSlot *s = &g_bspool[(h + k) & (DS_BSPOOL_KEYS - 1)];
        if (!s->layout) {
            s->layout = layout; s->seti = seti; s->n = 0;
            s->bs[s->n++] = bs; g_bspool_put++;
            return 1;
        }
        if (s->layout == layout && s->seti == seti) {
            if (s->n < DS_BSPOOL_STACK) { s->bs[s->n++] = bs; g_bspool_put++; return 1; }
            g_bspool_ovf++;
            return 0;
        }
    }
    g_bspool_ovf++;
    return 0;
}

static MlnBindingSet ds_make_binding_set(DPipe *p, uint32_t seti, const DShadowState *st, uint32_t *errs, DCmdKeep *kp) {
    D *d = &g_ds.ctx;
    if (!p->layouts[seti] || !p->sp->desc_cnt[seti]) return nullptr;
    uint64_t crt0 = ds_now_ns();
    MlnBindingSet bs = ds_bspool_take(p->layouts[seti], seti);
    if (!bs) bs = g_api.CreateBindingSet(d->dev, p->layouts[seti], seti);
    g_ds_t_bscrt_ns += ds_now_ns() - crt0;
    if (!bs) { (*errs)++; return nullptr; }
    if (kp) kp->setlay[seti] = p->layouts[seti];
    uint64_t fil0 = ds_now_ns();
    ds_fill_binding_set(bs, p, seti, st, errs);
    g_ds_t_bsfill_ns += ds_now_ns() - fil0;
    return bs;
}

static void ds_peekscope_maybe(void);
static int ds_pip_trace_on(uint64_t seq);
static void ds_frame_submit(void);
static int ds_plan_og_cached(MlnObjectGroup og);

// b549: a clear-only scope (clear issued, then the render target is switched without a draw in between) used to be
// dropped: ds_scope_submit() bailed out on !has_draw, so its loadOp=CLEAR never reached the GPU.  The guest relies
// on those clears (the UI / character targets are cleared this way every frame -> old frames were never erased,
// producing the layered "ghost" trails on screen).  Submit a MlnClearObjectGroup pass on the scope's RT instead.
static int ds_clear_only_submit(DScope *s) {
    D *d = &g_ds.ctx;
    static int cl_log;
    if (!g_api.CreateClearObjectGroup) return 0;
    MlnClearAttachment ca[DD_MAX_COLOR + 1];
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->ncolor && i < DD_MAX_COLOR; i++) {
        if (!s->color_clear[i]) continue;
        memset(&ca[n], 0, sizeof ca[n]);
        ca[n].aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        ca[n].colorAttachment = i;
        for (int k = 0; k < 4; k++) ca[n].clearValue.color.f[k] = s->clear_color[i][k];
        n++;
    }
    if (s->depth && s->depth_clear) {
        memset(&ca[n], 0, sizeof ca[n]);
        ca[n].aspectMask = MLN_IMAGE_ASPECT_DEPTH_BIT;
        ca[n].colorAttachment = 0;
        ca[n].clearValue.depthStencil.depth = s->clear_depth;
        ca[n].clearValue.depthStencil.stencil = s->clear_stencil;
        n++;
    }
    if (!n) return 0;
    MlnRenderTarget rt = ds_scope_make_rt();  // loadOp=CLEAR for the cleared attachments (hash includes the values)
    if (!rt) {
        if (cl_log < 8) { cl_log++; dlog("shadow: clronly rt fail %ux%u ncol=%u cf0=%d", s->w, s->h, s->ncolor, (int)s->cf[0]); }
        return 0;
    }
    MlnClearRect rc{};
    rc.rect.origin.x = 0; rc.rect.origin.y = 0;
    rc.rect.size.width = s->w; rc.rect.size.height = s->h;
    rc.baseArrayLayer = 0; rc.layerCount = 1;
    MlnClearObjectGroupDescriptor cgd{};
    cgd.attachmentCount = n; cgd.attachments = ca;
    cgd.rectCount = 1; cgd.rects = &rc;
    MlnObjectGroup og = g_api.CreateClearObjectGroup(d->dev, &cgd);
    if (!og) {
        if (cl_log < 8) { cl_log++; dlog("shadow: clronly og fail %ux%u natt=%u ncol=%u", s->w, s->h, n, s->ncolor); }
        return 0;
    }
    MlnGraphicsDataGraphDescriptor ggd{};
    ggd.objectGroupCount = 1; ggd.objectGroups = &og; ggd.renderTarget = rt;
    MlnDataGraph dg = g_api.CreateGraphicsDataGraph(d->dev, &ggd);
    if (!dg) {
        g_api.DestroyObjectGroup(d->dev, og);
        if (cl_log < 8) { cl_log++; dlog("shadow: clronly dg fail %ux%u", s->w, s->h); }
        return 0;
    }
    if (cl_log < 12 || ds_pip_trace_on((uint64_t)g_ds.cur_frame)) {
        cl_log++;
        dlog("shadow: clronly sub %ux%u ncol=%u cf0=%d natt=%u clr0=%d c0=(%.2f,%.2f,%.2f,%.2f) dclr=%d rt=%p",
             s->w, s->h, s->ncolor, (int)s->cf[0], n, (int)s->color_clear[0], s->clear_color[0][0], s->clear_color[0][1],
             s->clear_color[0][2], s->clear_color[0][3], (int)s->depth_clear, (void *)rt);
    }
    if (g_ds_batch) {
        if (g_npasses + 1 > DS_MAX_PASSES) ds_frame_submit();
        MlnObjectGroup *ogc = (MlnObjectGroup *)malloc(sizeof(MlnObjectGroup));
        if (!ogc) { g_api.DestroyDataGraph(d->dev, dg); g_api.DestroyObjectGroup(d->dev, og); return 0; }
        ogc[0] = og;
        DPass *p = &g_passes[g_npasses++];
        memset(p, 0, sizeof *p);
        p->dg = dg; p->rt = rt; p->ogs = ogc; p->nogs = 1; p->owns_ogs = 1;
        return 1;
    }
    ds_arena_flush();
    g_ds.pass_id++;
    MlnPassNodeDescriptor pn{};
    pn.passId = g_ds.pass_id;
    MlnSchedulingGraphDescriptor sgd{};
    sgd.passNodeCount = 1; sgd.passNodes = &pn;
    MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d->dev, &sgd);
    if (!sg) { g_api.DestroyDataGraph(d->dev, dg); g_api.DestroyObjectGroup(d->dev, og); g_ds.stat_sub_fail++; return 0; }
    MlnDataGraphSubmitDescriptor dgs{};
    dgs.dataGraph = dg; dgs.passId = g_ds.pass_id;
    MlnSchedulingGraphSubmitDescriptor sgs{};
    sgs.schedulingGraph = sg; sgs.dataGraphCount = 1; sgs.dataGraphs = &dgs;
    MlnSubmitDescriptor sd{};
    sd.schedulingGraphCount = 1; sd.schedulingGraphs = &sgs;
    MlnStatus stq = g_api.QueueSubmit(d->queue, &sd);
    MlnStatus wtq = g_api.QueueWaitIdle(d->queue);
    g_api.DestroySchedulingGraph(d->dev, sg);
    g_api.DestroyDataGraph(d->dev, dg);
    g_api.DestroyObjectGroup(d->dev, og);
    if (stq != MLN_STATUS_SUCCESS || wtq != MLN_STATUS_SUCCESS) { g_ds.stat_sub_fail++; return 0; }
    g_ds.stat_scopes_sub++;
    return 1;
}

// b567: content-addressed scope probe: LARECOMP_MLN_DIRECT_PEEKAT="<fs8>,<fs8>,..." — when a scope that contains a
// draw with one of these fs key8s is about to run: flush the pending batch, clear the scope's colour targets to a
// magenta sentinel, let the scope run (queued as usual), then flush and dump (tag "pa<idx>").  Unlike PEEKSCOPE (a
// position based rel number that shifts with the frame's scope composition) this always lands on the same pass.
static int g_peekat_fs[8], g_peekat_n = -1, g_peekat_pending = -1;
static uint32_t g_scope_fsk[48], g_scope_fsk_n;
static uint32_t g_scope_ndraws;  // b579: draws in the open scope (scope summary log)
static int ds_peekat_match(void);
static void ds_peekat_clear_targets(DScope *sc);
static void ds_peekat_maybe_dump(void);

static void ds_scope_submit(void) {
    DScope *s = &g_ds.sc;
    D *d = &g_ds.ctx;
    if (!g_ds.sc_open) return;
    ds_tex_flush();  // b715: upload the textures this scope's draws staged, before its data graph is submitted
    g_ds.stat_scopes++;
    if (!s->has_draw) {
        if (s->depth_clear || s->color_clear[0]) {
            g_ds.stat_nodraw_clear++;
            ds_clear_only_submit(s);  // b549: do not drop a clear-only scope
        }
        g_ds.sc_open = 0;
        ds_peekscope_maybe();
        return;
    }
    if (!g_ds_batch_init) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_BATCH");
        g_ds_batch = (e && *e && atoi(e) == 0) ? 0 : 1;  /* b723: default one SG per frame (batch); re-verified 2027-01-02 on b722: gameplay 5.3fps@1080p, title/savelist correct (31.5/35.8fps). LARECOMP_MLN_DIRECT_BATCH=0 = per-scope submit */
        g_ds_batch_init = 1;
    }
    uint64_t ts0 = ds_now_ns();
    {
        int pk = g_ds_capture_now ? ds_peekat_match() : -1;
        if (pk >= 0) {
            if (g_ds_batch && g_npasses) ds_frame_submit();
            dlog("shadow: peekat idx=%d fs=%08x scope=%u %ux%u ncol=%u", pk, (unsigned)g_peekat_fs[pk], g_ds.stat_scopes, s->w, s->h, s->ncolor);
            {   // b570: LARECOMP_MLN_DIRECT_PEEKAT_NOCLR=1 skips the magenta sentinel clear, so the dump is the
                // real accumulated frame content at this scope boundary (no feedback pollution for the pass).
                const char *nc = getenv("LARECOMP_MLN_DIRECT_PEEKAT_NOCLR");
                if (nc && *nc && *nc != '0') dlog("shadow: peekat noclear idx=%d", pk);
                else ds_peekat_clear_targets(s);
            }
            g_peekat_pending = pk;
        }
    }
    MlnRenderTarget rt = ds_scope_make_rt();
    if (g_ds_capture_now) {  // b579: one-line inventory of every scope in the captured frame
        static int ssum = -1;
        if (ssum < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SCOPE_SUM"); ssum = (e && *e && atoi(e)) ? 1 : 0; }
        if (ssum) {
            char fb[400]; int fp = 0; fb[0] = 0;
            for (uint32_t j = 0; j < g_scope_fsk_n && j < 48 && fp < (int)sizeof fb - 16; j++)
                fp += snprintf(fb + fp, sizeof fb - fp, "%08x,", g_scope_fsk[j]);
            dlog("shadow: ssum sco=%u %ux%u ncol=%u df=%d nogs=%u nd=%u dclr=%d dkey=%p rt=%p nfs=%u fs=%s",
                 g_ds.stat_scopes, s->w, s->h, s->ncolor, (int)s->df, s->nogs, g_scope_ndraws, (int)s->depth_clear, (void *)s->depth,
                 (void *)rt, g_scope_fsk_n, fb);
        }
    }
    if (s->cube_flag) {  // b711: cubemap-target scope summary (CUBELOG) — fs keys / draw count / clear for the cube-scope chains
        static int csum = -1, csum_n;
        if (csum < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_CUBELOG"); csum = (e && *e && atoi(e)) ? 1 : 0; }
        if (csum && csum_n < 1500) {
            csum_n++;
            char fb[200]; int fp = 0; fb[0] = 0;
            for (uint32_t j = 0; j < g_scope_fsk_n && j < 16 && fp < (int)sizeof fb - 16; j++) fp += snprintf(fb + fp, sizeof fb - fp, "%08x,", g_scope_fsk[j]);
            dlog("shadow: cubesum sco=%u D%d lv=%u ly=%u %ux%u nd=%u nogs=%u clr=%u fs=%s", g_ds.stat_scopes, (int)s->cube_d,
                 s->cube_lv, s->cube_ly, s->w, s->h, g_scope_ndraws, s->nogs, (unsigned)s->color_clear[0], fb);
        }
    }
    if (g_ds.stat_scopes <= 16 || (g_ds.stat_scopes % 20) == 0 || (ds_fix_mask() & 1024) || ((int)s->cf[0] == 64 && s->w < 1920) ||
        ds_pip_trace_on((uint64_t)g_ds.cur_frame))  // b745: full per-scope trace in the PIPE_TRACE window
        dlog("shadow: scope#%u %ux%u ncol=%u clear0=%d c0=(%.2f,%.2f,%.2f,%.2f) depth=%p dclear=%d dval=%.5g dlv=%u dly=%u nogs=%u cf0=%d df=%d rt=%p",
             g_ds.stat_scopes, s->w, s->h, s->ncolor, (int)s->color_clear[0], s->clear_color[0][0], s->clear_color[0][1],
             s->clear_color[0][2], s->clear_color[0][3], s->depth, (int)s->depth_clear, (double)s->clear_depth, s->depth_lv, s->depth_ly,
             s->nogs, (int)s->cf[0], (int)s->df, (void *)rt);
    if (!rt) { g_ds.stat_bad_rt++; goto cleanup; }
    if (s->nogs == 0) { g_ds.stat_bad_rt++; if (s->depth_clear || s->color_clear[0]) { g_ds.stat_nodraw_clear++; ds_clear_only_submit(s); } goto cleanup; }  // b552: all draws dropped by skipfs -> still honour the scope's clear
    {
        // barrier OGs: colour attachment write -> shader read; cached per attachment image (b509)
        MlnObjectGroup bogs[DD_MAX_COLOR];
        uint32_t nbog = 0;
        for (uint32_t ci = 0; ci < s->ncolor && nbog < DD_MAX_COLOR; ci++) {
            DImg *im = ds_find_img(s->color[ci]);
            if (!im || !im->img) continue;
            if (!im->barrier_og)
                im->barrier_og = (void *)make_barrier_og(d, im->img, MLN_IMAGE_LAYOUT_GENERAL, MLN_IMAGE_LAYOUT_GENERAL,
                                                         MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT, MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT,
                                                         MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, MLN_ACCESS_SHADER_READ_BIT,
                                                         im->levels, im->aspect ? im->aspect : MLN_IMAGE_ASPECT_COLOR_BIT);
            if (im->barrier_og) bogs[nbog++] = (MlnObjectGroup)im->barrier_og;
        }
        if (s->w == 480 && s->h == 272 && s->ncolor >= 2) { static int bgd = 0; if (bgd < 8) { bgd++; dlog("shadow: bog480 nc=%u nbog=%u b0=%p b1=%p", s->ncolor, nbog, (void *)bogs[0], (void *)bogs[1]); } }
        // b730: batched mode merges the scope's trailing barrier OGs into its own graphics DG: one pass node per scope
        // instead of a separate barrier pass node behind an ALL_COMMANDS->ALL_COMMANDS edge (130 -> 65 nodes at title).
        static int barm = -1;
        if (barm < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_BARMERGE"); barm = (e && *e && atoi(e) == 0) ? 0 : 1; }
        uint32_t nbar = (g_ds_batch && barm) ? nbog : 0;
        MlnObjectGroup *merg = nullptr;
        if (nbar) {
            merg = (MlnObjectGroup *)malloc((s->nogs + nbar) * sizeof(MlnObjectGroup));
            if (merg) {
                memcpy(merg, s->ogs, s->nogs * sizeof(MlnObjectGroup));
                memcpy(merg + s->nogs, bogs, nbar * sizeof(MlnObjectGroup));
            } else nbar = 0;
        }
        MlnGraphicsDataGraphDescriptor ggd{};
        ggd.objectGroupCount = merg ? (s->nogs + nbar) : s->nogs;
        ggd.objectGroups = merg ? merg : s->ogs;
        ggd.renderTarget = rt;
        MlnDataGraph dg = g_api.CreateGraphicsDataGraph(d->dev, &ggd);
        if (!dg) { free(merg); g_ds.stat_sub_fail++; goto cleanup; }
        if (s->w == 480 && s->h == 272 && s->ncolor >= 2) { static int dgd = 0; if (dgd < 12) { dgd++; dlog("shadow: sg480 %ux%u nc=%u dg=%p og0=%p nogs=%u dgsz=%u", s->w, s->h, s->ncolor, (void *)dg, (void *)s->ogs[0], s->nogs, (unsigned)sizeof(ggd)); } }
        if (g_ds_batch) {
            uint32_t need = (nbog && !nbar) ? 2 : 1;
            if (g_npasses + need > DS_MAX_PASSES) ds_frame_submit();
            if (nbar) {
                DPass *p = &g_passes[g_npasses++];
                memset(p, 0, sizeof *p);
                p->dg = dg; p->rt = rt; p->ogs = merg; p->nogs = s->nogs; p->owns_ogs = 1;  // nogs = owned draw OGs; the merged tail is cached barrier OGs (not destroyed, freed with ogs)
            } else {
                MlnObjectGroup *ogcopy = (MlnObjectGroup *)malloc(s->nogs * sizeof(MlnObjectGroup));
                if (!ogcopy) { g_api.DestroyDataGraph(d->dev, dg); g_ds.stat_sub_fail++; goto cleanup; }
                memcpy(ogcopy, s->ogs, s->nogs * sizeof(MlnObjectGroup));
                DPass *p = &g_passes[g_npasses++];
                memset(p, 0, sizeof *p);
                p->dg = dg; p->rt = rt; p->ogs = ogcopy; p->nogs = s->nogs; p->owns_ogs = 1;
                if (nbog) {
                    MlnTransferDataGraphDescriptor tgd{};
                    tgd.objectGroupCount = nbog;
                    tgd.objectGroups = bogs;
                    MlnDataGraph bdg = g_api.CreateTransferDataGraph(d->dev, &tgd);
                    if (bdg) {
                        MlnObjectGroup *bc = (MlnObjectGroup *)malloc(nbog * sizeof(MlnObjectGroup));
                        DPass *bp = &g_passes[g_npasses++];
                        memset(bp, 0, sizeof *bp);
                        bp->dg = bdg; bp->is_barrier = 1;
                        if (bc) { memcpy(bc, bogs, nbog * sizeof(MlnObjectGroup)); bp->ogs = bc; bp->nogs = nbog; }
                        bp->owns_ogs = 0;  // cached barrier OGs: never destroyed here
                    }
                }
            }
            s->nogs = 0; s->has_draw = 0; g_ds.sc_open = 0;
            g_ds_t_scope_ns += ds_now_ns() - ts0;
            ds_peekscope_maybe();  // b551: in batch mode this is the only place the scope end is seen
            ds_peekat_maybe_dump();
            return;
        }
        // non-batched fallback: submit + wait per scope (pre-b509 behaviour)
        ds_arena_flush();
        g_ds.pass_id++;
        // b722: fold the scope's barrier pass (colour write -> shader read) into the SAME SchedulingGraph as the
        // graphics pass node instead of a second QueueSubmit + QueueWaitIdle per scope (measured ~45 ms/frame at 720p:
        // 57 extra submit+wait round trips).  LARECOMP_MLN_DIRECT_BAROLD=1 restores the two-submit path.
        static int barold = -1;
        if (barold < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_BAROLD"); barold = (e && *e && atoi(e)) ? 1 : 0; }
        MlnPassNodeDescriptor pn2[2]{};
        MlnPassNodeDependencyDescriptor bdep{};
        MlnDataGraphSubmitDescriptor dgs[2]{};
        uint32_t npn = 1;
        MlnDataGraph bdg = nullptr;
        pn2[0].passId = g_ds.pass_id;
        dgs[0].dataGraph = dg; dgs[0].passId = g_ds.pass_id;
        if (nbog && !barold) {
            MlnTransferDataGraphDescriptor tgd{};
            tgd.objectGroupCount = nbog;
            tgd.objectGroups = bogs;
            bdg = g_api.CreateTransferDataGraph(d->dev, &tgd);
            if (bdg) {
                bdep.passId = g_ds.pass_id;
                bdep.depResourceCount = 0;
                bdep.srcStage = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
                bdep.dstStage = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
                g_ds.pass_id++;
                pn2[1].passId = g_ds.pass_id;
                pn2[1].depCount = 1;
                pn2[1].depPasses = &bdep;
                dgs[1].dataGraph = bdg; dgs[1].passId = g_ds.pass_id;
                npn = 2;
            }
        }
        MlnSchedulingGraphDescriptor sgd{};
        sgd.passNodeCount = npn; sgd.passNodes = pn2;
        uint64_t pst0 = ds_now_ns();  // b720: per-scope submit breakdown (sg/qs/wt/ds buckets)
        MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d->dev, &sgd);
        uint64_t pst_sg = ds_now_ns();
        if (!sg) { g_api.DestroyDataGraph(d->dev, dg); if (bdg) g_api.DestroyDataGraph(d->dev, bdg); g_ds.stat_sub_fail++; goto cleanup; }
        MlnSchedulingGraphSubmitDescriptor sgs{};
        sgs.schedulingGraph = sg; sgs.dataGraphCount = npn; sgs.dataGraphs = dgs;
        MlnSubmitDescriptor sd{};
        sd.schedulingGraphCount = 1; sd.schedulingGraphs = &sgs;
        MlnStatus stq = g_api.QueueSubmit(d->queue, &sd);
        uint64_t pst_qs = ds_now_ns();
        MlnStatus wtq = g_api.QueueWaitIdle(d->queue);
        uint64_t pst_wt = ds_now_ns();
        g_api.DestroySchedulingGraph(d->dev, sg);
        g_api.DestroyDataGraph(d->dev, dg);
        if (bdg) g_api.DestroyDataGraph(d->dev, bdg);
        uint64_t pst_ds = ds_now_ns();
        g_ds_t_sg_ns += pst_sg - pst0; g_ds_t_qs_ns += pst_qs - pst_sg; g_ds_t_wt_ns += pst_wt - pst_qs; g_ds_t_ds_ns += pst_ds - pst_wt;
        g_ds_t_submit_ns += pst_ds - pst0;
        if (stq != MLN_STATUS_SUCCESS || wtq != MLN_STATUS_SUCCESS) {
            if (g_ds.stat_sub_fail < 8) dlog("shadow: scope submit fail scope=%u ogs=%u st=%d wait=%d", g_ds.stat_scopes, s->nogs, (int)stq, (int)wtq);
            g_ds.stat_sub_fail++;
        } else {
            // barrier still on the old path when BAROLD=1 or the transfer DG could not be created
            if (nbog && !bdg) { g_ds.pass_id++; uint64_t pst_b0 = ds_now_ns(); submit_objects(d, bogs, nbog, true, g_ds.pass_id); g_ds_t_submit_ns += ds_now_ns() - pst_b0; }
            g_ds.stat_scopes_sub++;
        }
    }
cleanup:
    {
        uint64_t d0 = ds_now_ns();
        for (uint32_t i = 0; i < s->nogs; i++) if (s->ogs[i] && !ds_plan_og_cached(s->ogs[i])) g_api.DestroyObjectGroup(d->dev, s->ogs[i]);
        g_ds_t_dsog_ns += ds_now_ns() - d0;
        if (!g_ds_batch) {
            // b720: per-scope submit waits right after this scope, so its binding sets are idle -> recycle them into
            // the pool now and reset the keeps list (the batched path does the same in ds_frame_submit).  Before this,
            // the per-scope path never recycled: bspool always missed (CreateBindingSet every set: bscrt 23 ms/f) and
            // g_ds.nkeeps grew without bound.
            uint64_t b0 = ds_now_ns();
            for (uint32_t ki = 0; ki < g_ds.nkeeps; ki++) {
                DCmdKeep *k2 = &g_ds.keeps[ki];
                for (uint32_t si = 0; si < 4; si++) if (k2->sets[si]) {
                    if (!ds_bspool_give(k2->setlay[si], si, k2->sets[si])) g_api.DestroyBindingSet(d->dev, k2->sets[si]);
                    k2->sets[si] = nullptr;
                }
            }
            g_ds.nkeeps = 0;
            g_ds_t_dsbs_ns += ds_now_ns() - b0;
        }
    }
    s->nogs = 0; s->has_draw = 0; g_ds.sc_open = 0;
    g_ds_t_scope_ns += ds_now_ns() - ts0;
    ds_peekscope_maybe();
    ds_peekat_maybe_dump();
}

// ---- b731: frame pipeline (async submit + 1-frame delayed present) ----
// Goal: stop paying QueueWaitIdle inside every submitted frame.  Frame f is lowered on the CPU into slot s = f&1
// (arena, DCmdKeeps, readback buffer).  ds_frame_submit() then only queues the frame's SchedulingGraph and signals a
// Maleoon timeline (no wait); the graph also carries a trailing transfer pass that copies the final window texture
// into slot s's host-cached readback buffer.  mlnVkPresent() then shows the PREVIOUS frame (f-1): wait its timeline
// (normally already signalled while frame f was lowered) -> invalidate -> convert -> upload/XEG/present through
// Vulkan.  The slot's objects (SchedulingGraph, DataGraphs, ObjectGroups, binding sets, arena) are retired / recycled
// at the start of frame f+2, after its timeline completed.  Capture (g_ds_capture_now), LARECOMP_MLN_DIRECT_PIPE=0,
// batch=0 or a missing timeline API fall back to the synchronous path.
struct DPipRb {
    MlnResource res;
    MlnDeviceMemory mem;
    void *map;
    uint64_t bytes;
};
struct DPipQEnt { uint64_t seq; uint32_t w, h, rbslot; int kind; void *key; void *img; };
struct DPipFrame {
    uint8_t used;
    uint8_t ok;
    uint64_t seq;
    MlnSchedulingGraph sg;
    uint32_t npasses;
    DPass passes[DS_MAX_PASSES];
};
static struct {
    int inited;
    int on;            // -1 unknown, 0 off, 1 on
    MlnTimeline tl;
    uint64_t seq;
    uint64_t last_sig; // b746: last timeline value actually signalled by a successful SG submit (GPU wait chain)
    int cur_slot;      // slot currently bound for lowering (selected at frame epoch start; -1 after a pipe submit)
    int next_slot;     // slot to use for the next frame epoch
    int keep_slot;     // slot g_ds.keeps is currently bound to (-1 = none)
    int no_early;      // driver rejected the per-pass early signal descriptor (passIds/stageMasks) -> whole-frame signal
    uint8_t submitted; // a pipe submit happened in the current mlnDirectShadowFrameEnd call (skip arena reset)
    DPipFrame fr[DS_PIP_SLOTS];
    DCmdKeep *keeps[DS_PIP_SLOTS];
    uint32_t capkeeps[DS_PIP_SLOTS], nkeeps[DS_PIP_SLOTS];
    DPipRb rb[DS_PIP_SLOTS];
    DPipQEnt q[8];
    int qh, qn;
    void *present_tex;
    void *recent[2];   // b741: the last two window textures the guest presented (recent[0] = latest)
    uint64_t stat_retire_ns, stat_pwait_ns, stat_poll_ns, stat_inv_ns;
    uint32_t stat_retire_n, stat_pwait_n, stat_pres, stat_drop, stat_ovf, stat_timeout, stat_body_n, stat_csub_fail;
    uint64_t last_copy_fseq;  // fseq whose present-readback copy was already submitted (b737)
} g_pip;
static int ds_present_gamma_on(void);

static void ds_pip_init_fields(void) {
    if (g_pip.inited) return;
    g_pip.inited = 1;
    g_pip.on = -1;
    g_pip.cur_slot = -1;
    g_pip.next_slot = 0;
    g_pip.keep_slot = -1;
}

static int ds_pipe_on(void) { return g_pip.inited && g_pip.on == 1; }

// b744 debug: LARECOMP_MLN_PIPE_TRACE=<seqStart> logs present/submit pointer+wr_frame trace for 600 frames.
static int ds_pip_trace_on(uint64_t seq) {
    static long tr = -2;
    if (tr == -2) { const char *e = getenv("LARECOMP_MLN_PIPE_TRACE"); tr = (e && *e) ? atol(e) : -1; }
    return tr >= 0 && seq >= (uint64_t)tr && seq < (uint64_t)tr + 600;
}

static void ds_pip_bind_slot(int s) {
    if (g_pip.keep_slot == s) return;
    if (g_pip.keep_slot >= 0) {
        g_pip.keeps[g_pip.keep_slot] = g_ds.keeps;
        g_pip.capkeeps[g_pip.keep_slot] = g_ds.capkeeps;
    }
    g_ds.keeps = g_pip.keeps[s];
    g_ds.capkeeps = g_pip.capkeeps[s];
    g_ds.nkeeps = 0;
    g_pip.keep_slot = s;
}
static void ds_pip_unbind_keeps(void) {
    if (g_pip.keep_slot < 0) return;
    g_pip.keeps[g_pip.keep_slot] = g_ds.keeps;
    g_pip.capkeeps[g_pip.keep_slot] = g_ds.capkeeps;
    g_ds.keeps = nullptr;
    g_ds.capkeeps = 0;
    g_ds.nkeeps = 0;
    g_pip.keep_slot = -1;
}

// Wait until timeline >= seq.  Busy-poll first (the GPU usually finishes while the CPU lowers the next frame), then
// block in MlnWaitForTimelines (bounded), and as a last resort QueueWaitIdle so a broken timeline can never wedge.
static int ds_pip_wait_seq(uint64_t seq, int for_present) {
    D *d = &g_ds.ctx;
    if (!g_pip.tl || !d->dev) return 0;
    uint64_t t0 = ds_now_ns();
    uint64_t v = 0, v0 = 0;
    if (for_present && g_api.GetTimelineValue) g_api.GetTimelineValue(d->dev, g_pip.tl, &v0);
    for (int it = 0; it < 4000; it++) {
        v = 0;
        if (g_api.GetTimelineValue && g_api.GetTimelineValue(d->dev, g_pip.tl, &v) == MLN_STATUS_SUCCESS && v >= seq) {
            uint64_t dt = ds_now_ns() - t0;
            if (for_present) {
                g_pip.stat_pwait_ns += dt; g_pip.stat_pwait_n++;
                if ((g_pip.stat_pwait_n & 63) == 1)
                    dlog("shadow: pipe pw#%u seq=%llu v0=%llu v=%llu wait=%.2fms",
                         g_pip.stat_pwait_n, (unsigned long long)seq, (unsigned long long)v0,
                         (unsigned long long)v, (double)dt / 1e6);
            }
            else { g_pip.stat_retire_ns += dt; g_pip.stat_retire_n++; }
            return 1;
        }
        if (it < 50) sched_yield();
        else usleep(20);
    }
    if (g_api.WaitForTimelines) {
        MlnTimelineWaitDescriptor wd{};
        wd.timelineCount = 1;
        wd.timelines = &g_pip.tl;
        wd.values = &seq;
        uint64_t t1 = ds_now_ns();
        MlnStatus st = g_api.WaitForTimelines(d->dev, &wd, 100000000ull);  // 100 ms
        if (st == MLN_STATUS_SUCCESS) {
            uint64_t dt = ds_now_ns() - t1;
            if (for_present) { g_pip.stat_pwait_ns += dt; g_pip.stat_pwait_n++; }
            else { g_pip.stat_retire_ns += dt; g_pip.stat_retire_n++; }
            return 1;
        }
        g_pip.stat_timeout++;
        if (g_pip.stat_timeout <= 4)
            dlog("shadow: pipe timeline wait slow seq=%llu val=%llu st=%d (%s) -> QueueWaitIdle",
                 (unsigned long long)seq, (unsigned long long)v, (int)st, for_present ? "present" : "retire");
    }
    if (g_api.QueueWaitIdle && d->queue) g_api.QueueWaitIdle(d->queue);
    return 0;
}

static void ds_pip_retire_slot(int s) {
    DPipFrame *f = &g_pip.fr[s];
    if (!f->used) return;
    D *d = &g_ds.ctx;
    if (f->sg) g_api.DestroySchedulingGraph(d->dev, f->sg);
    for (uint32_t i = 0; i < f->npasses; i++) {
        DPass *p = &f->passes[i];
        if (p->owns_ogs && p->ogs) {
            uint64_t d0 = ds_now_ns();
            for (uint32_t k = 0; k < p->nogs; k++)
                if (p->ogs[k] && !ds_plan_og_cached(p->ogs[k])) g_api.DestroyObjectGroup(d->dev, p->ogs[k]);
            g_ds_t_dsog_ns += ds_now_ns() - d0;
        }
        if (p->ogs) free(p->ogs);
        if (p->dg) { uint64_t g0 = ds_now_ns(); g_api.DestroyDataGraph(d->dev, p->dg);
                     g_ds_t_dsdg_ns += ds_now_ns() - g0; }
    }
    f->npasses = 0;
    f->sg = nullptr;
    f->used = 0;
    if (g_pip.keeps[s]) {
        uint64_t b0 = ds_now_ns();
        for (uint32_t ki = 0; ki < g_pip.nkeeps[s]; ki++) {
            DCmdKeep *k2 = &g_pip.keeps[s][ki];
            for (uint32_t si = 0; si < 4; si++) if (k2->sets[si]) {
                if (!ds_bspool_give(k2->setlay[si], si, k2->sets[si])) g_api.DestroyBindingSet(d->dev, k2->sets[si]);
                k2->sets[si] = nullptr;
            }
        }
        g_ds_t_dsbs_ns += ds_now_ns() - b0;
        g_pip.nkeeps[s] = 0;
    }
}

static void ds_pip_drain_all(void) {
    for (int s = 0; s < DS_PIP_SLOTS; s++) {
        if (g_pip.keep_slot == s) ds_pip_unbind_keeps();
        if (g_pip.fr[s].used) {
            ds_pip_wait_seq(g_pip.fr[s].seq, 0);
            ds_pip_retire_slot(s);
        }
    }
}

// Called once per frame epoch (start of mlnDirectShadowBeginFrame's new-frame branch).  Makes the one-time decision
// whether the pipeline is on, picks the frame's slot, retires the slot's previous (2-frames-old) frame and resets
// that slot's arena.  Returns 1 when the pipeline handled the arena reset for this epoch.
static int ds_pip_begin_frame(void) {
    (void)ds_pip_drain_all;  // kept for teardown / debugging drain
    ds_pip_init_fields();
    if (g_pip.on < 0) {
        if (!g_ds_always) { g_pip.on = 0; return 0; }
        if (!ds_ensure_ctx()) return 0;
        int v = 1;
        const char *e = getenv("LARECOMP_MLN_DIRECT_PIPE");
        if (e && *e && atoi(e) == 0) v = 0;
        if (v && !(g_ds_batch && g_ds.ctx.dev && g_api.CreateTimeline && g_api.WaitForTimelines && g_api.GetTimelineValue))
            v = 0;
        MlnTimeline tl = nullptr;
        if (v) {
            MlnTimelineDescriptor td{};
            td.type = MLN_TIMELINE_TYPE_COUNTER;
            td.initialValue = 0;
            tl = g_api.CreateTimeline(g_ds.ctx.dev, &td);
            if (!tl) v = 0;
        }
        g_pip.tl = tl;
        g_pip.on = v;
        dlog("shadow: pipe %s timeline=%p", v ? "on" : "off", (void *)tl);
    }
    if (g_pip.on != 1) return 0;
    if (g_pip.cur_slot < 0) {
        int s = g_pip.next_slot;
        if (g_pip.fr[s].used) {
            ds_pip_wait_seq(g_pip.fr[s].seq, 0);
            ds_pip_retire_slot(s);
        }
        g_pip.cur_slot = s;
        ds_pip_bind_slot(s);
        g_arena_slot = s;
    }
    ds_arena_reset();
    return 1;
}

static int ds_pip_rb_ensure(int s, uint64_t bytes) {
    DPipRb *r = &g_pip.rb[s];
    if (r->res && r->bytes >= bytes) return 1;
    if (r->res) {
        // grow: only safe while nothing is queued/in flight; otherwise skip the copy this frame (sync present)
        int busy = g_pip.qn;
        for (int k = 0; k < DS_PIP_SLOTS; k++) if (g_pip.fr[k].used) busy = 1;
        if (busy) return 0;
        D *d = &g_ds.ctx;
        if (r->map && g_api.UnmapMemory) {
            MlnMemoryUnmapDescriptor um{};
            um.memory = r->mem;
            g_api.UnmapMemory(d->dev, &um);
        }
        if (r->res) g_api.DestroyResource(d->dev, r->res);
        if (r->mem) g_api.FreeMemory(d->dev, r->mem);
        r->res = nullptr; r->mem = nullptr; r->map = nullptr; r->bytes = 0;
    }
    D *d = &g_ds.ctx;
    MlnBufferDescriptor bd{};
    bd.size = bytes;
    bd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
    r->res = g_api.CreateBufferResource(d->dev, &bd);
    if (!r->res) return 0;
    {   // b742 A/B: uncached coherent readback memory instead of HOST_CACHED (+ invalidate)
        static int unc = -1;
        if (unc < 0) { const char *e = getenv("LARECOMP_MLN_PIPE_RB_UNCACHED"); unc = (e && *e && atoi(e)) ? 1 : 0; }
        r->mem = unc ? alloc_resource_mem(d, r->res, true, nullptr) : alloc_resource_mem_cached(d, r->res, nullptr);
    }
    if (!r->mem) { g_api.DestroyResource(d->dev, r->res); r->res = nullptr; return 0; }
    MlnMemoryMapDescriptor mm{};
    mm.memory = r->mem; mm.offset = 0; mm.size = bytes;
    if (g_api.MapMemory(d->dev, &mm, &r->map) != MLN_STATUS_SUCCESS || !r->map) {
        g_api.DestroyResource(d->dev, r->res); g_api.FreeMemory(d->dev, r->mem);
        r->res = nullptr; r->mem = nullptr; r->map = nullptr;
        return 0;
    }
    r->bytes = bytes;
    dlog("shadow: pipe rb[%d] %.1fMB res=%p map=%p", s, (double)bytes / 1048576.0, (void *)r->res, r->map);
    return 1;
}

static int ds_pip_make_copy_ogs(DImg *im, DPipRb *rb, MlnObjectGroup out[3]) {
    D *d = &g_ds.ctx;
    const uint32_t w = im->w, h = im->h;
    MlnImageMemoryBarrier imb{};
    imb.srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
    imb.srcAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    imb.dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
    imb.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
    imb.oldLayout = MLN_IMAGE_LAYOUT_GENERAL;
    imb.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    imb.imageResource = im->img;
    imb.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    imb.subresourceRange.levelCount = 1;
    imb.subresourceRange.layerCount = 1;
    MlnImageMemoryBarrier imb2 = imb;
    imb2.srcAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
    imb2.dstAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    imb2.oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    imb2.newLayout = MLN_IMAGE_LAYOUT_GENERAL;
    MlnBarrierObjectGroupDescriptor b1d{};
    b1d.imageMemoryBarrierCount = 1; b1d.imageMemoryBarriers = &imb;
    MlnBarrierObjectGroupDescriptor b2d{};
    b2d.imageMemoryBarrierCount = 1; b2d.imageMemoryBarriers = &imb2;
    MlnBufferImageCopyRegion reg{};
    reg.bufferRowLength = w; reg.bufferImageHeight = h;
    reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageSize.width = w; reg.imageSize.height = h; reg.imageSize.depth = 1;
    MlnCopyImageToBufferDescriptor cib{};
    cib.srcImageResource = im->img; cib.dstBufferResource = rb->res; cib.regionCount = 1; cib.regions = &reg;
    MlnTransferCommandDescriptor tc{};
    tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER; tc.data.copyImageToBufferDesc = &cib;
    MlnTransferObjectGroupDescriptor td{};
    td.commandCount = 1; td.commands = &tc;
    out[0] = g_api.CreateBarrierObjectGroup(d->dev, &b1d);
    out[1] = g_api.CreateTransferObjectGroup(d->dev, &td);
    out[2] = g_api.CreateBarrierObjectGroup(d->dev, &b2d);
    if (out[0] && out[1] && out[2]) return 1;
    for (int i = 0; i < 3; i++) if (out[i]) g_api.DestroyObjectGroup(d->dev, out[i]);
    out[0] = out[1] = out[2] = nullptr;
    return 0;
}

static void ds_pip_q_push(const DPipQEnt *e) {
    if (g_pip.qn >= 8) {
        g_pip.qh = (g_pip.qh + 1) & 7;
        g_pip.qn--;
        g_pip.stat_ovf++;
    }
    g_pip.q[(g_pip.qh + g_pip.qn) & 7] = *e;
    g_pip.qn++;
}

// b738: frame passes + a trailing readback copy pass (of g_pip.present_tex, the texture the guest presented at the
// previous present) scheduled LAST in the same SG chain (safe order, no cross-submission dependency), one whole-SG
// timeline signal (fseq).  The queue entry pushed here is consumed by the NEXT frame's present (Pipelined pops the
// oldest entry, so while entry f is queued behind entry f-1 the presenter waits for f-1: one whole frame of GPU time).
static void ds_frame_submit_pipe(void) {
    ds_tex_flush();
    if (!g_npasses) return;
    D *d = &g_ds.ctx;
    ds_arena_flush();
    uint64_t t0 = ds_now_ns();
    int s = g_pip.cur_slot;
    if (s < 0) { s = g_pip.next_slot; g_pip.cur_slot = s; ds_pip_bind_slot(s); g_arena_slot = s; }
    int rbs = -1;
    uint32_t rbw = 0, rbh = 0;
    int rbkind = 0;
    void *copy_tex = nullptr;  // b741: window texture this frame rendered into (copied by the trailing pass)
    void *copy_img = nullptr;  // b744 debug: MlnResource of copy_tex at submit time
    {
        // b741: copy the window texture THIS frame rendered into (wr_frame == cur_frame) as the last pass of this
        // frame's own SG, chained behind the passes that wrote it.  b738 copied g_pip.present_tex (the texture the
        // previous present asked for) = the texture the NEXT frame's SG renders into again (2-buffer swapchain):
        // consecutive submissions are not serialized by the driver, so the next SG's clear raced the copy pass and
        // the readback came back all-zero for single presented frames (the full-screen black flash).  Same-SG
        // render->copy has an explicit node dependency, and the texture is not written again until frame f+2, which
        // ds_pip_begin_frame only submits after this slot's SG (f) has signalled.
        void *ptex = nullptr;
        DImg *pim = nullptr;
        {
            void *cand[3] = {g_pip.recent[0], g_pip.recent[1], g_pip.present_tex};
            const int trc = ds_pip_trace_on(g_pip.seq + 1);
            for (int ci = 0; ci < 3 && !pim; ci++) {
                if (!cand[ci]) continue;
                DImg *im = ds_find_img(cand[ci]);
                if (trc) {
                    int di = (im && im->img) ? (int)(im - g_ds.imgs) : -1;
                    dlog("trc f=%u s=%llu c%d=%p D%d wr=%u rt=%d %ux%u", g_ds.cur_frame, (unsigned long long)(g_pip.seq + 1),
                         ci, cand[ci], di, im ? im->wr_frame : 0u, im ? (int)im->is_rt : 0, im ? im->w : 0u, im ? im->h : 0u);
                }
                if (im && im->is_rt && !im->is_depth && im->img && im->w && im->h && im->wr_frame == g_ds.cur_frame) {
                    ptex = cand[ci]; pim = im;
                }
            }
            if (!pim && g_pip.seq > 20 && (g_pip.seq & 1023) == 0)
                dlog("shadow: pipe nocopy seq=%llu frame=%u recent=%p,%p", (unsigned long long)g_pip.seq, g_ds.cur_frame,
                     g_pip.recent[0], g_pip.recent[1]);
        }
        if (pim && g_npasses < DS_MAX_PASSES) {
            uint64_t bytes = (uint64_t)pim->w * pim->h * 4;
            if (ds_pip_rb_ensure(s, bytes)) {
                MlnObjectGroup ogs[3];
                if (ds_pip_make_copy_ogs(pim, &g_pip.rb[s], ogs)) {
                    MlnTransferDataGraphDescriptor tgd{};
                    tgd.objectGroupCount = 3; tgd.objectGroups = ogs;
                    MlnDataGraph tdg = g_api.CreateTransferDataGraph(d->dev, &tgd);
                    MlnObjectGroup *ogc = tdg ? (MlnObjectGroup *)malloc(3 * sizeof(MlnObjectGroup)) : nullptr;
                    if (tdg && ogc) {
                        memcpy(ogc, ogs, 3 * sizeof(MlnObjectGroup));
                        DPass *p = &g_passes[g_npasses++];
                        memset(p, 0, sizeof *p);
                        p->dg = tdg; p->ogs = ogc; p->nogs = 3; p->owns_ogs = 1;
                        rbs = s; rbw = pim->w; rbh = pim->h; copy_tex = ptex; copy_img = pim->img;
                        const int pg_raw = ds_present_gamma_on();
                        rbkind = (int)pim->fmt * 2 + ((pg_raw && !pim->srgb_rt) ? 1 : 0);
                    } else {
                        if (tdg) g_api.DestroyDataGraph(d->dev, tdg);
                        for (int k = 0; k < 3; k++) g_api.DestroyObjectGroup(d->dev, ogs[k]);
                    }
                }
            }
        }
    }
    uint32_t n = g_npasses;
    static MlnPassNodeDescriptor pns[DS_MAX_PASSES];
    static MlnPassNodeDependencyDescriptor deps[DS_MAX_PASSES];
    static MlnDataGraphSubmitDescriptor dgs[DS_MAX_PASSES];
    uint64_t base = g_ds.pass_id;
    for (uint32_t j = 0; j < n; j++) {
        uint64_t pid = base + 1 + j;
        memset(&pns[j], 0, sizeof pns[j]);
        memset(&dgs[j], 0, sizeof dgs[j]);
        pns[j].passId = pid;
        if (j > 0) {
            memset(&deps[j], 0, sizeof deps[j]);
            deps[j].passId = pid - 1;
            deps[j].depResourceCount = 0;
            deps[j].srcStage = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
            deps[j].dstStage = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
            pns[j].depCount = 1;
            pns[j].depPasses = &deps[j];
        }
        dgs[j].dataGraph = g_passes[j].dg;
        dgs[j].passId = pid;
    }
    g_ds.pass_id = base + n;
    MlnSchedulingGraphDescriptor sgd{};
    sgd.passNodeCount = n;
    sgd.passNodes = pns;
    MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d->dev, &sgd);
    uint64_t tsg = ds_now_ns();
    g_ds_t_sg_ns += tsg - t0;
    int ok = 0;
    uint64_t tqs = tsg;
    uint64_t seq = 0;
    if (sg) {
        const uint64_t fseq = ++g_pip.seq;
        const uint64_t frame_val = fseq;
        MlnTimelineSubmitDescriptor ts{};
        ts.timeline = g_pip.tl;
        ts.value = frame_val;
        ts.passCount = 0;
        // b746: serialize this frame's SG behind the previous frame's SG on the GPU (wait its timeline value).
        // Consecutive submissions are not ordered by the driver, but frames render into the SAME intermediate RTs
        // (the 320x180/120x75/... scopes) and sample the previous frame's outputs, so overlapping frame SGs raced:
        // a frame occasionally sampled half/never-written targets -> whole presented texture read back 0 (the
        // full-screen black flash).  The wait is a GPU-side dependency; the CPU still does not block.
        MlnTimelineSubmitDescriptor tw{};
        tw.timeline = g_pip.tl;
        tw.value = g_pip.last_sig;
        MlnSchedulingGraphSubmitDescriptor sgs{};
        sgs.schedulingGraph = sg; sgs.dataGraphCount = n; sgs.dataGraphs = dgs;
        MlnSubmitDescriptor sd{};
        sd.schedulingGraphCount = 1; sd.schedulingGraphs = &sgs;
        sd.waitTimelineCount = g_pip.last_sig ? 1 : 0;
        sd.waitTimelines = &tw;
        sd.signalTimelineCount = 1;
        sd.signalTimelines = &ts;
        MlnStatus stq = g_api.QueueSubmit(d->queue, &sd);
        tqs = ds_now_ns();
        if (stq == MLN_STATUS_SUCCESS) {
            seq = frame_val;
            g_pip.last_sig = frame_val;  // b746: next SG waits on this value (frame-to-frame GPU serialization)
            DPipFrame *f = &g_pip.fr[s];
            f->used = 1; f->ok = 1; f->seq = frame_val; f->sg = sg; f->npasses = n;
            memcpy(f->passes, g_passes, n * sizeof(DPass));
            g_pip.nkeeps[s] = g_ds.nkeeps;
            g_pip.keeps[s] = g_ds.keeps;
            g_pip.capkeeps[s] = g_ds.capkeeps;
            g_pip.keep_slot = s;  // g_ds.keeps still points into slot s's array; the next epoch binds the other slot
            g_npasses = 0;
            g_pip.cur_slot = -1;
            g_pip.next_slot = s ^ 1;
            g_pip.submitted = 1;
            if (rbs >= 0) {
                DPipQEnt e{};
                e.seq = frame_val;
                e.w = rbw; e.h = rbh; e.rbslot = (uint32_t)rbs; e.kind = rbkind; e.key = copy_tex;  // b741: = texture the frame rendered
                e.img = copy_img;
                ds_pip_q_push(&e);
            }
            if (ds_pip_trace_on(frame_val))
                dlog("trs f=%u seq=%llu n=%u copy=%p pimg=%p slot=%d rbs=%d qn=%d", g_ds.cur_frame,
                     (unsigned long long)frame_val, n, copy_tex, copy_img, s, rbs, g_pip.qn);
            ok = 1;
            g_ds.stat_scopes_sub++;
            g_ds_frames_sub++;
        } else {
            if (g_ds.stat_sub_fail < 8)
                dlog("shadow: pipe submit fail passes=%u st=%d", n, (int)stq);
            g_ds.stat_sub_fail++;
        }
    } else {
        g_ds.stat_sub_fail++;
        if (g_ds.stat_sub_fail < 8) dlog("shadow: pipe sg create failed passes=%u", n);
    }
    uint64_t tds = ds_now_ns();
    if (ok) {
        g_ds_t_qs_ns += tqs - tsg;
        g_ds_t_submit_ns += tds - t0;
        static int plog;
        if (plog < 4 || (g_pip.seq & 255) == 0) {
            uint64_t v = 0;
            if (g_api.GetTimelineValue) g_api.GetTimelineValue(d->dev, g_pip.tl, &v);
            dlog("shadow: pipe submit#%d slot=%d passes=%u copy=%d seq=%llu tlval=%llu qs=%.2fms total=%.2fms rb=%d %ux%u qn=%d",
                 ++plog, s, n, rbs >= 0 ? (int)n - 1 : -1, (unsigned long long)seq, (unsigned long long)v,
                 (double)(tqs - tsg) / 1e6, (double)(tds - t0) / 1e6, rbs, rbw, rbh, g_pip.qn);
        }
        return;
    }
    // failure: synchronous cleanup like the old path (nothing was queued for this slot)
    if (sg) {
        if (g_api.QueueWaitIdle && d->queue) g_api.QueueWaitIdle(d->queue);
        g_api.DestroySchedulingGraph(d->dev, sg);
    }
    for (uint32_t i = 0; i < n; i++) {
        DPass *p = &g_passes[i];
        if (p->owns_ogs && p->ogs) {
            for (uint32_t k = 0; k < p->nogs; k++)
                if (p->ogs[k] && !ds_plan_og_cached(p->ogs[k])) g_api.DestroyObjectGroup(d->dev, p->ogs[k]);
        }
        if (p->ogs) free(p->ogs);
        if (p->dg) g_api.DestroyDataGraph(d->dev, p->dg);
        memset(p, 0, sizeof *p);
    }
    g_npasses = 0;
    g_ds_t_qs_ns += tqs - tsg;
    g_ds_t_wt_ns += tds - tqs;
    g_ds_t_submit_ns += tds - t0;
}

// b509: submit every pass collected for the current frame as ONE SchedulingGraph (pass nodes chained by explicit
// dependencies), then wait once and release the per-frame objects.  Called from mlnDirectShadowFrameEnd and from
// mlnDirectShadowEndFrame when batching is disabled the scope is submitted per scope instead.
static void ds_frame_submit(void) {
    if (ds_pipe_on() && !g_ds_capture_now) { ds_frame_submit_pipe(); return; }
    ds_tex_flush();  // b715: nothing staged by this frame may stay un-uploaded
    if (!g_npasses) return;
    D *d = &g_ds.ctx;
    ds_arena_flush();
    uint64_t t0 = ds_now_ns();
    uint32_t n = g_npasses;
    static MlnPassNodeDescriptor pns[DS_MAX_PASSES];
    static MlnPassNodeDependencyDescriptor deps[DS_MAX_PASSES];
    static MlnDataGraphSubmitDescriptor dgs[DS_MAX_PASSES];
    uint64_t base = g_ds.pass_id;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t pid = base + 1 + i;
        memset(&pns[i], 0, sizeof pns[i]);
        memset(&dgs[i], 0, sizeof dgs[i]);
        pns[i].passId = pid;
        if (i > 0) {
            memset(&deps[i], 0, sizeof deps[i]);
            deps[i].passId = pid - 1;
            deps[i].depResourceCount = 0;
            deps[i].srcStage = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
            deps[i].dstStage = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
            pns[i].depCount = 1;
            pns[i].depPasses = &deps[i];
        }
        dgs[i].dataGraph = g_passes[i].dg;
        dgs[i].passId = pid;
    }
    g_ds.pass_id = base + n;
    MlnSchedulingGraphDescriptor sgd{};
    sgd.passNodeCount = n;
    sgd.passNodes = pns;
    MlnSchedulingGraph sg = g_api.CreateSchedulingGraph(d->dev, &sgd);
    uint64_t tsg = ds_now_ns();
    g_ds_t_sg_ns += tsg - t0;
    int ok = 0;
    uint64_t tqs = tsg, twt = tsg, tds = tsg;
    if (sg) {
        MlnSchedulingGraphSubmitDescriptor sgs{};
        sgs.schedulingGraph = sg; sgs.dataGraphCount = n; sgs.dataGraphs = dgs;
        MlnSubmitDescriptor sd{};
        sd.schedulingGraphCount = 1; sd.schedulingGraphs = &sgs;
        MlnStatus stq = g_api.QueueSubmit(d->queue, &sd);
        tqs = ds_now_ns();
        MlnStatus wtq = g_api.QueueWaitIdle(d->queue);
        twt = ds_now_ns();
        g_api.DestroySchedulingGraph(d->dev, sg);
        if (stq != MLN_STATUS_SUCCESS || wtq != MLN_STATUS_SUCCESS) {
            if (g_ds.stat_sub_fail < 8) dlog("shadow: frame submit fail passes=%u st=%d wait=%d", n, (int)stq, (int)wtq);
            g_ds.stat_sub_fail++;
        } else { ok = 1; g_ds.stat_scopes_sub++; }
    } else {
        g_ds.stat_sub_fail++;
        if (g_ds.stat_sub_fail < 8) dlog("shadow: frame scheduling graph create failed passes=%u", n);
    }
    (void)ok;
    for (uint32_t i = 0; i < n; i++) {
        DPass *p = &g_passes[i];
        if (p->owns_ogs && p->ogs) {
            uint64_t d0 = ds_now_ns();
            for (uint32_t k = 0; k < p->nogs; k++) if (p->ogs[k] && !ds_plan_og_cached(p->ogs[k])) g_api.DestroyObjectGroup(d->dev, p->ogs[k]);
            g_ds_t_dsog_ns += ds_now_ns() - d0;
        }
        if (p->ogs) free(p->ogs);
        if (p->dg) { uint64_t g0 = ds_now_ns(); g_api.DestroyDataGraph(d->dev, p->dg); g_ds_t_dsdg_ns += ds_now_ns() - g0; }
        memset(p, 0, sizeof *p);
    }
    g_npasses = 0;
    // per-draw binding sets were created fresh every frame: destroy them now that the GPU is idle
    {
        uint64_t b0 = ds_now_ns();
        for (uint32_t ki = 0; ki < g_ds.nkeeps; ki++) {
            DCmdKeep *k2 = &g_ds.keeps[ki];
            for (uint32_t si = 0; si < 4; si++) if (k2->sets[si]) {
                // b643: recycle into the pool instead of destroying (see ds_bspool_give)
                if (!ds_bspool_give(k2->setlay[si], si, k2->sets[si])) g_api.DestroyBindingSet(d->dev, k2->sets[si]);
            }
        }
        g_ds_t_dsbs_ns += ds_now_ns() - b0;
    }
    tds = ds_now_ns();
    g_ds_t_qs_ns += tqs - tsg; g_ds_t_wt_ns += twt - tqs; g_ds_t_ds_ns += tds - twt;
    g_ds.nkeeps = 0;   // per-draw DCmdKeeps are only referenced by the submitted (now finished) objects
    g_ds_frames_sub++;
    g_ds_t_submit_ns += tds - t0;
}

// b506: lightweight inventory of render targets bound while the shadow is inactive (no rendering), so host logs
// reveal at which frame an RT (by guest address) was produced.  b508: also drives adaptive wake-up.
static int ds_rt_note(const DShadowRt *rt) {
    if (g_ds_adaptive < 0) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_ADAPTIVE");
        g_ds_adaptive = (e && *e && atoi(e)) ? 1 : 0;
        const char *ek = getenv("LARECOMP_MLN_DIRECT_ADAPTIVE_KEEP");
        g_ds_keep = (ek && *ek) ? atoi(ek) : 8;
    }
    if (!rt) return 0;
    static struct { const void *ptr; uint32_t fmt; uint32_t w, h; } seen[2048];
    static int nseen;
    int nw = 0;
    for (uint32_t i = 0; i < rt->color_count && i < 4; i++) {
        const DShadowTex *ct = &rt->color[i];
        if (!ct->valid || !ct->ptr) continue;
        int found = 0;
        for (int k = 0; k < nseen; k++) if (seen[k].ptr == ct->ptr) { found = 1; break; }
        if (found) continue;
        if (nseen < 2048) { seen[nseen].ptr = ct->ptr; seen[nseen].fmt = ct->format; seen[nseen].w = ct->width; seen[nseen].h = ct->height; nseen++; }
        nw++;
        if (!g_ds.active)
            dlog("shadow: rtinv frame=%u color=%u ptr=%p fmt=%x %ux%u data=%llx sz=%llu", g_ds.cur_frame, i, ct->ptr,
                 ct->format, ct->width, ct->height, (unsigned long long)ct->data_addr, (unsigned long long)ct->data_size);
    }
    if (nw && g_ds_adaptive) {
        uint32_t until = g_ds.cur_frame + (uint32_t)(g_ds_keep > 0 ? g_ds_keep : 0);
        if (until > g_ds_keepalive_until) g_ds_keepalive_until = until;
    }
    return nw;
}

#define DS_CAP_RT_MAX 64
static void *g_cap_rt_keys[DS_CAP_RT_MAX];
static uint32_t g_cap_rt_n;
static uint32_t g_cap_scope_base;  // b551: g_ds.stat_scopes at capture-frame start (peekscope numbers are relative to it)

static void ds_begin_render(const DShadowRt *rt) {
    int nw = ds_rt_note(rt);
    if (!g_ds.active || !g_ds.ctx_ok) {
        if (g_ds.active) return;  // active but device not ready
        if (!g_ds_adaptive) return;
        int want = nw || (g_ds_keepalive_until >= g_ds.cur_frame);
        if (!want) return;
        if (!ds_ensure_ctx()) return;
        g_ds.active = 1;
        if (nw) dlog("shadow: adaptive wake frame=%u", g_ds.cur_frame);
    }
    if (g_ds.sc_open) ds_scope_submit();
    DScope *s = &g_ds.sc;
    g_scope_fsk_n = 0;
    g_scope_ndraws = 0;
    memset(&s->color_clear, 0, sizeof s->color_clear);
    s->depth_clear = 0; s->has_draw = 0; s->nogs = 0; s->depth = nullptr; s->ncolor = 0;
    s->cube_flag = 0;
    s->w = 0; s->h = 0; s->depth_lv = 0; s->depth_ly = 0;
    if (!rt) { s->w = s->h = 0; g_ds.sc_open = 1; return; }
    s->ncolor = rt->color_count < DD_MAX_COLOR ? rt->color_count : DD_MAX_COLOR;
    for (uint32_t i = 0; i < s->ncolor; i++) {
        const DShadowTex *ct = &rt->color[i];
        s->color[i] = ct->ptr;
        s->color_lv[i] = 0;
        s->color_ly[i] = 0;
        DImg *im = ct->valid && ct->ptr ? ds_get_rt_img(ct->ptr, ct->format, ct->width, ct->height,
                                                         MLN_FORMAT_R8G8B8A8_UNORM, 0, ct->levels, ct->layers, ct->target, ct->depth) : nullptr;
        if (im) {
            im->wr_frame = g_ds.cur_frame;  // b741: this frame renders into this RT (used by the present-readback copy)
            if (!im->data_addr) {
                im->data_addr = ct->data_addr; im->data_size = ct->data_size;
                static int nrtlog;
                if (nrtlog < 512) { nrtlog++; dlog("shadow: rtimg D%d ptr=%p data=%llx sz=%llu %ux%u fmt=%d lv=%u d3=%u", (int)(im - g_ds.imgs), ct->ptr, (unsigned long long)ct->data_addr, (unsigned long long)ct->data_size, im->w, im->h, (int)im->fmt, im->levels, im->d3); }
            }
            // b548: a pass can target a mip (or layer) view of the texture - the bloom mip chain and UI mip chains
            // render each level through its own slice view.  Draw through the same level view and size the scope to
            // that level's extent instead of the base image (drawing every level at level 0 = nested quarter copies).
            uint32_t lv = 0;
            if ((ct->view_mask & 1) && ct->view_level_min > 0) lv = (uint32_t)ct->view_level_min;
            if (lv >= im->levels) {
                static int lvb; if (lvb < 8) { lvb++; dlog("shadow: rtatt lv out of range ptr=%p lv=%u levels=%u -> base", ct->ptr, lv, im->levels); }
                lv = 0;
            }
            s->color_lv[i] = lv;
            // b576: array textures - a pass bound through a layer view (setmask bit1) targets that array layer
            uint32_t ly = 0;
            if (ct->view_mask & 2) ly = (uint32_t)(ct->view_layer_min > 0 ? ct->view_layer_min : 0);
            uint32_t nly = im->is3d ? im->d3 : im->layers;  // b654: 3D RT slices are its depth
            if (ly >= nly) {
                static int lyb; if (lyb < 8) { lyb++; dlog("shadow: rtatt ly out of range ptr=%p ly=%u layers=%u d3=%u -> 0", ct->ptr, ly, im->layers, im->d3); }
                ly = 0;
            }
            s->color_ly[i] = ly;
            if (g_ds_capture_now && im->cube_ok)  // b607: cubemap RT face renders
                dlog("shadow: capcube sco=%llu ptr=%p lv=%u ly=%u mask=%x lay=%d..%d lvrange=%d..%d tgt=%u", (unsigned long long)g_ds.stat_scopes, ct->ptr, lv, ly, ct->view_mask, ct->view_layer_min, ct->view_layer_max, ct->view_level_min, ct->view_level_max, ct->target);
            {   // b709: whole-run cubemap target log — which (D, lv, ly) the guest renders over time (cubemap mips)
                static int cubelog, cuberun = -1;
                if (cuberun < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_CUBELOG"); cuberun = (e && *e && atoi(e)) ? 1 : 0; }
                if (cuberun && im->cube_ok && im->w == 64 && im->h == 64 && cubelog < 4000) {
                    cubelog++;
                    dlog("shadow: cubetgt sco=%llu D%d lv=%u ly=%u %ux%u", (unsigned long long)g_ds.stat_scopes, (int)(im - g_ds.imgs), lv, ly, im->w, im->h);
                }
                if (im->cube_ok && im->w == 64 && im->h == 64) { s->cube_flag = 1; s->cube_d = (int16_t)(im - g_ds.imgs); s->cube_lv = (uint16_t)lv; s->cube_ly = (uint16_t)ly; }
            }
            if (g_ds_capture_now && im->fmt == MLN_FORMAT_R16_UNORM && im->w == 1024 && im->h == 1024)  // b576 probe
                dlog("shadow: rt16 ptr=%p D%d %ux%u lv=%u ly=%u levels=%u layers=%u mask=%x lay=%d..%d vlv=%d..%d tgt=%u tlay=%u",
                     ct->ptr, (int)(im - g_ds.imgs), im->w, im->h, lv, ly, im->levels, im->layers, ct->view_mask,
                     ct->view_layer_min, ct->view_layer_max, ct->view_level_min, ct->view_level_max, ct->target, ct->layers);
            if (lv) {
                static int ml; if (ml < 24) { ml++; dlog("shadow: rtmip ptr=%p lv=%u levels=%u %ux%u -> %ux%u", ct->ptr, lv, im->levels, im->w, im->h, ds_level_extent(im->w, lv), ds_level_extent(im->h, lv)); }
            }
            uint32_t ew = ds_level_extent(im->w, lv), eh = ds_level_extent(im->h, lv);
            s->cf[i] = im->fmt; if (ew > s->w) { s->w = ew; s->h = eh; }
            // b655: NVN render-target view with a format override ("sRGB twin view", setmask&4): draw through a view
            // in that format and make the pipeline for it (HW sRGB encode on store), as mln_vk.c b108 does.  The
            // image itself keeps its own format; the override view is cached in the DImg (ds_img_fmt_view).
            {
                const char *fve = getenv("LARECOMP_MLN_DIRECT_FMTVIEWOFF");  // b657 bisect toggle: pre-b655 no format override
                int fvoff = (fve && *fve && atoi(fve)) ? 1 : 0;
                if (!fvoff && (ct->view_mask & 4) && ct->view_format) {
                    MlnFormat vf = ds_vkfmt(ct->view_format);
                    if (vf != im->fmt && vf != MLN_FORMAT_UNDEFINED) {
                        s->cf[i] = vf;
                        static int vlog;
                        if (vlog < 16) { vlog++; dlog("shadow: rtfmtview ptr=%p D%d %ux%u mask=%x vf=%x imfmt=%d -> cf=%d", ct->ptr, (int)(im - g_ds.imgs), im->w, im->h, ct->view_mask, ct->view_format, (int)im->fmt, (int)vf); }
                    }
                }
            }
            if (g_ds_capture_now) {
                int seen = 0;
                for (uint32_t q = 0; q < g_cap_rt_n; q++) if (g_cap_rt_keys[q] == ct->ptr) { seen = 1; break; }
                if (!seen && g_cap_rt_n < DS_CAP_RT_MAX) g_cap_rt_keys[g_cap_rt_n++] = ct->ptr;
            }
        }
        else if (ct->valid && ct->ptr) s->cf[i] = ct->format ? ds_vkfmt(ct->format) : MLN_FORMAT_R8G8B8A8_UNORM;
        else s->cf[i] = MLN_FORMAT_UNDEFINED;  // b580: sparse MRT hole
    }
    {   // b695 probe: LARECOMP_MLN_DIRECT_SWAPDUP=1 swaps the layer of two attachments that are the same guest texture
        // (array RT bound once per layer, e.g. D194 ly0+ly1).  If the contents follow the swap, the driver only keeps
        // one of the two same-image attachment views (MUST be split); if nothing changes, the shader output itself is 0.
        static int swd = -1;
        if (swd < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SWAPDUP"); swd = (e && *e && atoi(e)) ? 1 : 0; }
        if (swd) {
            for (uint32_t i = 0; i < s->ncolor; i++)
                for (uint32_t j = i + 1; j < s->ncolor; j++)
                    if (s->color[i] && s->color[i] == s->color[j] && s->color_ly[i] != s->color_ly[j]) {
                        uint32_t tl = s->color_ly[i]; s->color_ly[i] = s->color_ly[j]; s->color_ly[j] = tl;
                        dlog("shadow: swapdup i=%u j=%u ly -> %u,%u ptr=%p", i, j, s->color_ly[i], s->color_ly[j], s->color[i]);
                    }
        }
    }
    if (g_ds_capture_now) {  // b528: per-scope attachment detail for the captured frame (P0-2)
        char cbuf[360]; int cn = 0; cbuf[0] = 0;
        for (uint32_t i = 0; i < s->ncolor && cn < 300; i++) {
            DImg *im = s->color[i] ? ds_find_img(s->color[i]) : nullptr;
            cn += snprintf(cbuf + cn, sizeof cbuf - (size_t)cn, " [%u]%p->D%d_%ux%u_f%d_lv%u_ly%u", i, s->color[i],
                           im ? (int)(im - g_ds.imgs) : -1, im ? im->w : 0, im ? im->h : 0, im ? (int)im->fmt : -1,
                           s->color_lv[i], s->color_ly[i]);
        }
        dlog("shadow: capscope sco=%llu w=%u h=%u ncol=%u clr0=%d c0=(%.2f,%.2f,%.2f,%.2f) dclr=%d%s", (unsigned long long)g_ds.stat_scopes,
             s->w, s->h, s->ncolor, (int)s->color_clear[0], s->clear_color[0][0], s->clear_color[0][1], s->clear_color[0][2],
             s->clear_color[0][3], (int)s->depth_clear, cbuf);
    }
    s->depth = rt->has_depth ? rt->depth.ptr : nullptr;
    if (rt->has_depth) {
        const DShadowTex *dt = &rt->depth;
        DImg *di = dt->ptr ? ds_get_rt_img(dt->ptr, dt->format, dt->width, dt->height,
                                           MLN_FORMAT_D32_SFLOAT, 1, dt->levels, dt->layers) : nullptr;
        if (di) {
            uint32_t lv = 0;
            if ((dt->view_mask & 1) && dt->view_level_min > 0) lv = (uint32_t)dt->view_level_min;
            if (lv >= di->levels) lv = 0;
            s->depth_lv = lv;
            uint32_t ly = 0;
            if (dt->view_mask & 2) ly = (uint32_t)(dt->view_layer_min > 0 ? dt->view_layer_min : 0);
            if (ly >= di->layers) ly = 0;
            s->depth_ly = ly;
            s->df = di->fmt;
            uint32_t ew = ds_level_extent(di->w, lv), eh = ds_level_extent(di->h, lv);
            if (ew > s->w) { s->w = ew; s->h = eh; }
        }
        else s->df = dt->format ? ds_vkfmt(dt->format) : MLN_FORMAT_D32_SFLOAT;
    } else s->df = MLN_FORMAT_UNDEFINED;
    if (s->w == 0) s->w = 1920;
    if (s->h == 0) s->h = 1080;
    if (g_ds_capture_now) {  // b552: depth attachment identity for the captured frame's scopes
        DImg *di = s->depth ? ds_find_img(s->depth) : nullptr;
        dlog("shadow: capdepth sco=%llu %ux%u depth=%p D%d %ux%u fmt=%d df=%d dclear=%d dval=%.5f ncolor=%u",
             (unsigned long long)g_ds.stat_scopes, s->w, s->h, s->depth, di ? (int)(di - g_ds.imgs) : -1,
             di ? di->w : 0, di ? di->h : 0, di ? (int)di->fmt : -1, (int)s->df, (int)s->depth_clear,
             (double)s->clear_depth, s->ncolor);
    }
    g_ds.sc_open = 1;
}

static void ds_end_render(void) {
    if (!g_ds.active || !g_ds.ctx_ok) return;
    if (g_ds.sc_open) ds_scope_submit();
}

static void ds_clear_color(uint32_t index, const float color[4], uint32_t mask, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    (void)mask;
    if (!g_ds.active || !g_ds.ctx_ok || !g_ds.sc_open) return;
    DScope *s = &g_ds.sc;
    g_ds.stat_clears++;
    if (index >= DD_MAX_COLOR) return;
    if (s->has_draw) { g_ds.stat_unsupported++; return; }
    if (sx > 0 || sy > 0 || (sw > 0 && (uint32_t)sw < s->w) || (sh > 0 && (uint32_t)sh < s->h)) {
        g_ds.stat_unsupported++;
        if (s->color_clear[index]) return;  // keep existing full clear if any
    }
    s->color_clear[index] = 1;
    for (int k = 0; k < 4; k++) s->clear_color[index][k] = color ? color[k] : 0.0f;
    if (g_ds.stat_clears <= 12)
        dlog("shadow: clear_color idx=%u color=(%.2f,%.2f,%.2f,%.2f) mask=%x rect=%d,%d,%d,%d scopedraw=%d", index,
             s->clear_color[index][0], s->clear_color[index][1], s->clear_color[index][2], s->clear_color[index][3],
             mask, sx, sy, sw, sh, (int)s->has_draw);
}

static void ds_clear_depth(uint32_t den, float depth, uint32_t stencil, uint32_t smask, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    (void)smask; (void)sx; (void)sy; (void)sw; (void)sh;
    if (!g_ds.active || !g_ds.ctx_ok || !g_ds.sc_open) return;
    DScope *s = &g_ds.sc;
    g_ds.stat_clears++;
    if (s->has_draw) { g_ds.stat_unsupported++; return; }
    if (!den) return;
    s->depth_clear = 1; s->clear_depth = depth; s->clear_stencil = stencil;
}

// b515: one-shot micro-benchmark of the Maleoon API primitives the direct renderer leans on (create OG, update OG
// with modifiers, create/destroy binding set, fill binding set).  Enabled with LARECOMP_MLN_DIRECT_APIBENCH=1.
static int g_apibench_done;
static void ds_apibench(const MlnGraphicsObjectGroupDescriptor *ogd, const MlnGraphicsObjectGroupModifier *mod,
                        DPipe *pipe, const DShadowState *st, uint32_t maxset) {
    if (g_apibench_done) return;
    // b714: cache the env probe (this ran getenv() on every draw of the per-draw OG path)
    static int ab_on = -1;
    if (ab_on < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_APIBENCH"); ab_on = (e && *e && atoi(e)) ? 1 : 0; }
    if (!ab_on) return;
    if (g_ds.stat_draws_ok != 59) return;
    g_apibench_done = 1;
    D *dev = &g_ds.ctx;
    uint64_t t0, dt;
    static MlnObjectGroup tmp_ogs[500];
    t0 = ds_now_ns();
    for (int i = 0; i < 500; i++) tmp_ogs[i] = g_api.CreateGraphicsObjectGroup(dev->dev, ogd);
    dt = ds_now_ns() - t0;
    int okn = 0;
    for (int i = 0; i < 500; i++) if (tmp_ogs[i]) okn++;
    t0 = ds_now_ns();
    for (int i = 0; i < 499; i++) if (tmp_ogs[i]) g_api.DestroyObjectGroup(dev->dev, tmp_ogs[i]);
    dlog("shadow: apibench og_create_x500=%.3fms ok=%d destroy_x499=%.3fms", dt / 1e6, okn, (ds_now_ns() - t0) / 1e6);
    if (tmp_ogs[499]) {
        t0 = ds_now_ns();
        MlnStatus last = MLN_STATUS_SUCCESS;
        for (int i = 0; i < 500; i++) {
            MlnGraphicsObjectGroupUpdateDescriptor ud{};
            ud.modifierCount = 1;
            ud.modifiers = mod;
            last = g_api.UpdateGraphicsObjectGroup(dev->dev, tmp_ogs[499], &ud);
        }
        dlog("shadow: apibench og_update_x500=%.3fms st=%d", (ds_now_ns() - t0) / 1e6, (int)last);
        g_api.DestroyObjectGroup(dev->dev, tmp_ogs[499]);
    }
    MlnBindingLayout lay = pipe->layouts[0];
    if (lay) {
        static MlnBindingSet tb[500];
        t0 = ds_now_ns();
        for (int i = 0; i < 500; i++) tb[i] = g_api.CreateBindingSet(dev->dev, lay, 0);
        dt = ds_now_ns() - t0;
        int nb = 0;
        for (int i = 0; i < 500; i++) if (tb[i]) nb++;
        t0 = ds_now_ns();
        for (int i = 0; i < 500; i++) if (tb[i]) g_api.DestroyBindingSet(dev->dev, tb[i]);
        dlog("shadow: apibench bs_create_x500=%.3fms ok=%d bs_destroy_x500=%.3fms", dt / 1e6, nb, (ds_now_ns() - t0) / 1e6);
        // fill (create + UpdateBindingSets with real descriptors) — bounded so the arena doesn't balloon
        uint32_t errs = 0;
        MlnBindingSet keepb[64];
        t0 = ds_now_ns();
        for (int i = 0; i < 64; i++) keepb[i] = ds_make_binding_set(pipe, 0, st, &errs, nullptr);
        dt = ds_now_ns() - t0;
        t0 = ds_now_ns();
        for (int i = 0; i < 64; i++) if (keepb[i]) g_api.DestroyBindingSet(dev->dev, keepb[i]);
        dlog("shadow: apibench bs_make_x64=%.3fms (%.2fus each) destroy_x64=%.3fms maxset=%u errs=%u", dt / 1e6,
             dt / 64.0 / 1000.0, (ds_now_ns() - t0) / 1e6, maxset, errs);
    }
}

// ---- b516: draw plan cache ----
// Measured API costs (b515 APIBENCH): CreateGraphicsObjectGroup ~37us, DestroyObjectGroup ~12us,
// CreateBindingSet ~2-4us, but UpdateGraphicsObjectGroup ~0.28us and UpdateBindingSets ~1.5-3us.
// So instead of creating an OG + binding sets per draw per frame, each distinct immutable state combination
// ("plan": program + static state-set fields) owns one persistent OG plus a pool of binding-set instances.
// A frame is submitted as ONE batch and the driver reads an OG's state at execution time, so every draw of the
// same plan within a frame needs its own instance (use index); instances are recycled on the next frame (after
// the frame's QueueWaitIdle the GPU no longer reads them).
#define DS_MAX_PLANS 16384
#define DS_PLAN_HT 32768
#define DS_PLAN_OG_HT 262144
#define DS_PLAN_MAX_INST 96
struct DPlanInst { MlnBindingSet sets[4]; MlnObjectGroup og; };
struct DPlan {
    uint64_t key;
    DPipe *pipe;
    uint32_t topology, cull, frontFace, depthCompareOp, viewportCount, scissorCount, flags;
    uint8_t primRestart, rasterDiscard, depthBiasEnable, depthTestEnable, depthWriteEnable, depthBoundsTestEnable, stencilTestEnable;
    uint8_t indexed;
    const void *dynamicState;
    uint32_t ninst, capinst;
    DPlanInst *inst;
    uint32_t use_frame, use_cnt;
};
static DPlan *g_plans;
static uint32_t g_nplans;
static int32_t g_plan_ht[DS_PLAN_HT];
static MlnObjectGroup g_plan_ogs[DS_PLAN_OG_HT];
static int g_plancache_env = -1;
static uint32_t g_stat_plan_hits, g_stat_plan_miss, g_stat_plan_upd_fail, g_stat_plan_new;

static int ds_plancache_on(void) {
    if (g_plancache_env < 0) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_PLANCACHE");
        // b541: default off again: with the plan cache on, the first mln-direct-display run (b541, no EnvExtra) crashed
        // in the Vulkan driver during nvnQueueSubmitCommands right at the load->gameplay transition (HDR 1600x900
        // scope, SIGSEGV write to 0 in libEGL_impl.so) while PLAN CACHE=0 (the b540 capture setup) reached the pause
        // menu; re-enable explicitly (revisit in the performance round).
        g_plancache_env = (e && *e) ? atoi(e) : 0;
        if (g_plancache_env < 0) g_plancache_env = 0;
    }
    return g_plancache_env;
}
static int ds_plan_og_cached(MlnObjectGroup og) {
    uint64_t h = ((uintptr_t)og >> 4) & (DS_PLAN_OG_HT - 1);
    for (uint32_t i = 0; i < DS_PLAN_OG_HT; i++) {
        MlnObjectGroup cur = g_plan_ogs[(h + i) & (DS_PLAN_OG_HT - 1)];
        if (!cur) return 0;
        if (cur == og) return 1;
    }
    return 0;
}
static void ds_plan_og_add(MlnObjectGroup og) {
    uint64_t h = ((uintptr_t)og >> 4) & (DS_PLAN_OG_HT - 1);
    for (uint32_t i = 0; i < DS_PLAN_OG_HT; i++) {
        uint32_t idx = (uint32_t)((h + i) & (DS_PLAN_OG_HT - 1));
        if (!g_plan_ogs[idx]) { g_plan_ogs[idx] = og; return; }
    }
    dlog("shadow: plan og table full!");
}
static uint64_t ds_plan_key(const DPipe *pipe, const MlnStateSetDescriptor *ss, uint32_t indexed) {
    uint64_t h = 1469598103934665603ull;
#define DS_FV(x) do { h = (h ^ (uint64_t)(x)) * 1099511628211ull; } while (0)
    DS_FV((uintptr_t)pipe);
    DS_FV(ss->topology); DS_FV(ss->primitiveRestartEnable); DS_FV(ss->rasterizerDiscardEnable); DS_FV(ss->cullMode);
    DS_FV(ss->frontFace); DS_FV(ss->depthBiasEnable); DS_FV(ss->depthTestEnable); DS_FV(ss->depthWriteEnable);
    DS_FV(ss->depthCompareOp); DS_FV(ss->depthBoundsTestEnable); DS_FV(ss->stencilTestEnable);
    DS_FV(ss->viewportCount); DS_FV(ss->scissorCount); DS_FV(ss->flags); DS_FV(indexed); DS_FV((uintptr_t)ss->dynamicState);
#undef DS_FV
    return h ? h : 1;
}
static int ds_plan_eq(const DPlan *p, const DPipe *pipe, const MlnStateSetDescriptor *ss, uint32_t indexed) {
    return p->pipe == pipe && p->topology == (uint32_t)ss->topology && p->primRestart == (uint8_t)ss->primitiveRestartEnable &&
           p->rasterDiscard == (uint8_t)ss->rasterizerDiscardEnable && p->cull == (uint32_t)ss->cullMode &&
           p->frontFace == (uint32_t)ss->frontFace && p->depthBiasEnable == (uint8_t)ss->depthBiasEnable &&
           p->depthTestEnable == (uint8_t)ss->depthTestEnable && p->depthWriteEnable == (uint8_t)ss->depthWriteEnable &&
           p->depthCompareOp == (uint32_t)ss->depthCompareOp && p->depthBoundsTestEnable == (uint8_t)ss->depthBoundsTestEnable &&
           p->stencilTestEnable == (uint8_t)ss->stencilTestEnable && p->viewportCount == (uint32_t)ss->viewportCount &&
           p->scissorCount == (uint32_t)ss->scissorCount && p->flags == (uint32_t)ss->flags &&
           p->indexed == (uint8_t)indexed && p->dynamicState == (const void *)ss->dynamicState;
}
static DPlan *ds_plan_get(const DPipe *pipe, const MlnStateSetDescriptor *ss, uint32_t indexed) {
    uint64_t key = ds_plan_key(pipe, ss, indexed);
    uint64_t h = key & (DS_PLAN_HT - 1);
    for (uint32_t i = 0; i < DS_PLAN_HT; i++) {
        uint32_t idx = (uint32_t)((h + i) & (DS_PLAN_HT - 1));
        if (!g_plan_ht[idx]) break;
        DPlan *p = &g_plans[g_plan_ht[idx] - 1];
        if (p->key == key && ds_plan_eq(p, pipe, ss, indexed)) return p;
    }
    if (g_nplans >= DS_MAX_PLANS || g_nplans >= DS_PLAN_HT) return nullptr;
    if (!g_plans) {
        g_plans = (DPlan *)calloc(DS_MAX_PLANS, sizeof(DPlan));
        if (!g_plans) return nullptr;
    }
    DPlan *p = &g_plans[g_nplans];
    memset(p, 0, sizeof *p);
    p->key = key; p->pipe = (DPipe *)pipe;
    p->topology = (uint32_t)ss->topology; p->primRestart = (uint8_t)ss->primitiveRestartEnable;
    p->rasterDiscard = (uint8_t)ss->rasterizerDiscardEnable; p->cull = (uint32_t)ss->cullMode;
    p->frontFace = (uint32_t)ss->frontFace; p->depthBiasEnable = (uint8_t)ss->depthBiasEnable;
    p->depthTestEnable = (uint8_t)ss->depthTestEnable; p->depthWriteEnable = (uint8_t)ss->depthWriteEnable;
    p->depthCompareOp = (uint32_t)ss->depthCompareOp; p->depthBoundsTestEnable = (uint8_t)ss->depthBoundsTestEnable;
    p->stencilTestEnable = (uint8_t)ss->stencilTestEnable; p->viewportCount = (uint32_t)ss->viewportCount;
    p->scissorCount = (uint32_t)ss->scissorCount; p->flags = (uint32_t)ss->flags; p->dynamicState = (const void *)ss->dynamicState;
    p->indexed = (uint8_t)indexed;
    for (uint32_t i = 0; i < DS_PLAN_HT; i++) {
        uint32_t idx = (uint32_t)((h + i) & (DS_PLAN_HT - 1));
        if (!g_plan_ht[idx]) { g_plan_ht[idx] = (int32_t)(g_nplans + 1); break; }
    }
    g_nplans++;
    g_stat_plan_new++;
    return p;
}
static DPlanInst *ds_plan_inst(DPlan *p, uint32_t ui) {
    if (ui >= p->capinst) {
        uint32_t nc = p->capinst ? p->capinst * 2 : 4;
        while (nc <= ui) nc *= 2;
        if (nc > DS_PLAN_MAX_INST) nc = DS_PLAN_MAX_INST;
        DPlanInst *ni = (DPlanInst *)realloc(p->inst, (size_t)nc * sizeof(DPlanInst));
        if (!ni) return nullptr;
        memset(ni + p->capinst, 0, (size_t)(nc - p->capinst) * sizeof(DPlanInst));
        p->inst = ni; p->capinst = nc;
    }
    return &p->inst[ui];
}

// b517: build the modifier list for an OG update from the per-draw descriptors; LARECOMP_MLN_DIRECT_PLANMODS is a
// bitmask (1 BINDING_SETS, 2 VERTEX_BUFFERS, 4 INDEX_BUFFER, 8 COMMAND, 16 VIEWPORT, 32 SCISSOR, 64 BLEND_CONSTANTS)
static uint32_t g_plan_mods_mask = 0xFFFFFFFFu;
static int ds_plan_mods_on(uint32_t bit) {
    if (g_plan_mods_mask == 0xFFFFFFFFu) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_PLANMODS");
        g_plan_mods_mask = (e && *e) ? (uint32_t)atoi(e) : 0x7fu;
    }
    return (g_plan_mods_mask & bit) != 0;
}
static MlnStatus ds_og_update(D *dev, MlnObjectGroup og, MlnResourceBindingSets *trbs, const DCmdKeep *kp, int indexed) {
    MlnGraphicsObjectGroupModifierContent mc[8] = {};
    uint32_t nm = 0;
    if (ds_plan_mods_on(1u << 0)) { mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_BINDING_SETS; mc[nm].data.bindingSet = trbs; nm++; }
    // b523: a draw without vertex streams (nvb==0) must not get a VERTEX_BUFFERS modifier: the driver writes to
    // address 0 inside UpdateGraphicsObjectGroup when the modifier has bindingCount 0 (seen in the 800x450 load scene)
    if (ds_plan_mods_on(1u << 1) && kp->rv.bindingCount > 0) { mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_VERTEX_BUFFERS; mc[nm].data.vertexBuffer = &kp->rv; nm++; }
    if (indexed) {
        if (ds_plan_mods_on(1u << 2)) { mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_INDEX_BUFFER; mc[nm].data.indexBuffer = &kp->rib; nm++; }
        if (ds_plan_mods_on(1u << 3)) { mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_COMMAND; mc[nm].data.drawIndexed = &kp->dic; nm++; }
    } else if (ds_plan_mods_on(1u << 3)) {
        mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_COMMAND; mc[nm].data.draw = &kp->dc; nm++;
    }
    if (ds_plan_mods_on(1u << 4)) { mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_VIEWPORT; mc[nm].data.viewport = &kp->vpd; nm++; }
    if (ds_plan_mods_on(1u << 5)) { mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_SCISSOR; mc[nm].data.scissor = &kp->scd; nm++; }
    if (ds_plan_mods_on(1u << 6)) {
        mc[nm].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_BLEND_CONSTANTS;
        for (int q = 0; q < 4; q++) mc[nm].data.blendConstants[q] = kp->ss.blendConstants[q];
        nm++;
    }
    MlnGraphicsObjectGroupModifier mod{};
    mod.commandIndex = 0; mod.contentCount = nm; mod.contents = mc;
    MlnGraphicsObjectGroupUpdateDescriptor ud{};
    ud.modifierCount = 1; ud.modifiers = &mod;
    DS_STEP("OGUpdate og=%p nm=%u idx=%d nvb=%u bs=%u/%p,%p,%p,%p", (void *)og, nm, indexed, kp->rv.bindingCount,
            trbs->bindingSetCount, (void *)(trbs->bindingSetCount > 0 ? trbs->bindingSets[0] : 0),
            (void *)(trbs->bindingSetCount > 1 ? trbs->bindingSets[1] : 0),
            (void *)(trbs->bindingSetCount > 2 ? trbs->bindingSets[2] : 0),
            (void *)(trbs->bindingSetCount > 3 ? trbs->bindingSets[3] : 0));
    return g_api.UpdateGraphicsObjectGroup(dev->dev, og, &ud);
}

// b551: shader key (upper 32 bits of the FNV-1a over code+0x30..+0x230, same key LARECOMP_MLN_SAVE_GLSL uses for
// the file name <key8>_vs/fs.glsl) so a captured bigdraw can be mapped back to the dumped GLSL files.
static uint32_t ds_code_key(uint64_t addr) {
    if (!addr) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)(addr + 0x30);
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 0x200; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return (uint32_t)(h >> 32);
}

// b552: full 64-bit fs key (passdbg_key) with a small direct-mapped cache so the per-draw skipfs check costs one hash per
// distinct shader instead of 512 bytes FNV per draw.
static uint64_t ds_code_key64(uint64_t addr) {
    if (!addr) return 0;
    static uint64_t ca[64], cv[64];
    uint32_t s = (uint32_t)((addr >> 4) & 63);
    if (ca[s] == addr) return cv[s];
    uint64_t k = passdbg_key(addr);
    ca[s] = addr; cv[s] = k;
    return k;
}
static uint32_t g_ds_skipfs_n;  // draws dropped by the passdbg skipfs/onlyfs lists in the direct renderer

static void ds_draw(const DShadowDraw *d, const DShadowState *st, const DShadowKey *k, const void *pairp) {
    g_ds.stat_draws++;
    // b572 debug: LARECOMP_MLN_DIRECT_SKIP_IN_SCOPE="lo:hi" drops draw ordinals [lo,hi) inside the 1600x900
    // 6-attachment main G-buffer scope (0-based, counted per scope). LARECOMP_MLN_DIRECT_LOG_IN_SCOPE=<k> logs
    // (and raw-dumps vb/ib of) the draw at ordinal k of that scope during the captured frame.
    uint32_t scope_k = 0xffffffffu;
    static int g_logk = -2;
    {
        static int sk_lo = -1, sk_hi = -1;
        static uint64_t sk_sc = ~0ull; static uint32_t sk_idx;
        static int sk_init = 0;
        if (!sk_init) {
            sk_init = 1;
            const char *e = getenv("LARECOMP_MLN_DIRECT_SKIP_IN_SCOPE");
            if (e && *e) {
                int a = 0, b = 0;
                int n = sscanf(e, "%d:%d", &a, &b);
                if (n == 2 && b > a) { sk_lo = a; sk_hi = b; }
                else if (n >= 1 && a >= 0) { sk_lo = a; sk_hi = a + 1; }
            }
            if (sk_lo >= 0) dlog("shadow: skip_in_scope %d:%d armed", sk_lo, sk_hi);
            const char *le = getenv("LARECOMP_MLN_DIRECT_LOG_IN_SCOPE");
            g_logk = (le && *le) ? atoi(le) : -1;
        }
        if (g_ds.active && g_ds.ctx_ok && g_ds.sc_open && g_ds.sc.w == 1600 && g_ds.sc.h == 900 && g_ds.sc.ncolor == 6) {
            uint64_t scn = (uint64_t)g_ds.stat_scopes;
            if (scn != sk_sc) { sk_sc = scn; sk_idx = 0; }
            scope_k = sk_idx++;
            if (sk_lo >= 0 && (int)scope_k >= sk_lo && (int)scope_k < sk_hi) { g_ds_skipfs_n++; return; }
        }
    }
    if (!g_ds.active || !g_ds.ctx_ok || !g_ds.sc_open) return;
    DScope *s = &g_ds.sc;
    D *dev = &g_ds.ctx;
    if (!d || !k || !st || !pairp) { g_ds.stat_bad_rt++; return; }
    const MlnShaderPair *sp = (const MlnShaderPair *)pairp;
    {   // b543 PAIR480: A/B the 480x272 MRT2 draw with the 960x540 full-screen downsample pair's pipeline
        static int p480 = -1;
        if (p480 < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_PAIR480"); p480 = (e && *e && atoi(e)) ? 1 : 0; }
        if (s->w == 960 && s->h == 540 && s->ncolor == 1) g_ds.pair960 = (const void *)sp;
        else if (p480 && s->w == 480 && s->h == 272 && s->ncolor >= 2 && g_ds.pair960) {
            if (!g_ds.pair480_log) { g_ds.pair480_log = 1; dlog("shadow: PAIR480 swap=%p use=%p", (const void *)sp, g_ds.pair960); }
            sp = (const MlnShaderPair *)g_ds.pair960;
        }
    }
    // b552: passdbg skipfs / onlyfs (<data root>/android/skipfs) now also drops draws in the direct renderer; the
    // fs key prefixes are the same ones the passdbg GUI / passdump index uses (top 32 bits of passdbg_key).
    if (passdbg_watch()) {
        if (passdbg_skip_fs(ds_code_key64(sp->fs_code))) { g_ds_skipfs_n++; return; }
    }
    {  // b595: LARECOMP_MLN_DIRECT_SKIP_FS=hex8,... drops draws whose fs key matches (A/B experiments)
        static int sfs_init = -1; static char sfs[256];
        if (sfs_init < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_SKIP_FS"); snprintf(sfs, sizeof sfs, "%s", e ? e : ""); sfs_init = 1; }
        if (sfs[0]) {
            uint32_t fk = ds_code_key(sp->fs_code);
            char tok[16]; snprintf(tok, sizeof tok, "%08x", fk);
            if (strstr(sfs, tok)) { g_ds_skipfs_n++; return; }
        }
    }
    {  // b652: LARECOMP_MLN_DIRECT_SKIP_DRAW="rel:ord[,rel:ord...]" drops draw ordinal `ord` (0-based, per scope) of
       // scope `rel` (1-based scope index within the captured frame, same numbering as PEEKSCOPE/capscope) during the
       // capture frame only.  Used to A/B individual draws of a multi-draw composite scope on device.
        if (g_ds_capture_now) {
            static int sd_init = -1; static int sd_n; static int sd_rel[16]; static uint32_t sd_ord[16];
            if (sd_init < 0) {
                sd_init = 1; sd_n = 0;
                const char *e = getenv("LARECOMP_MLN_DIRECT_SKIP_DRAW");
                const char *q = e && *e ? e : "";
                while (*q && sd_n < 16) {
                    int a = -1; unsigned b = 0; int used = 0;
                    if (sscanf(q, "%d:%u%n", &a, &b, &used) >= 2 && a > 0) { sd_rel[sd_n] = a; sd_ord[sd_n] = b; sd_n++; q += used; }
                    const char *c = strchr(q, ','); if (!c) break; q = c + 1;
                }
            }
            if (sd_n) {
                int rel = (int)(g_ds.stat_scopes + 1 - g_cap_scope_base);
                uint32_t ord = g_scope_ndraws;
                for (int i = 0; i < sd_n; i++) if (sd_rel[i] == rel && sd_ord[i] == ord) {
                    dlog("shadow: skipdraw rel=%d ord=%u fk=%08x vs=%08x sco=%u", rel, ord, ds_code_key(sp->fs_code), ds_code_key(sp->vs_code), g_ds.stat_scopes);
                    g_ds_skipfs_n++; return;
                }
            }
        }
    }
    uint64_t dspt0 = ds_now_ns();
    DPipe *pipe = ds_get_pipe(sp, k, s->cf, (ds_mrt1_on() ? 1 : (s->ncolor ? s->ncolor : 1)), s->df);
    g_ds_t_pipe_ns += ds_now_ns() - dspt0;
    if (!pipe || !pipe->prog) { g_ds.stat_prog_fail++; return; }
    if (g_scope_fsk_n < 48) g_scope_fsk[g_scope_fsk_n++] = (uint32_t)(ds_code_key64(sp->fs_code) >> 32);
    g_scope_ndraws++;
    // b604: during the capture frame, log the distinct fragment shaders drawing into the 1600x900 HDR scene target
    // (D159, fmt122) so the lighting/sky/fog passes can be identified for shader-level debugging.
    if (g_ds_capture_now && s->w == 1600 && s->h == 900 && s->ncolor == 1 && s->cf[0] == MLN_FORMAT_B10G11R11_UFLOAT_PACK32) {
        static uint32_t seen[64]; static int nseen;
        uint32_t fk8 = ds_code_key(sp->fs_code);
        int found = 0;
        for (int i = 0; i < nseen; i++) if (seen[i] == fk8) { found = 1; break; }
        if (!found && nseen < 64) { seen[nseen++] = fk8; dlog("shadow: d159fs fs=%08x vs=%08x sco=%u nd=%u df=%d dt=%u", fk8, ds_code_key(sp->vs_code), g_ds.stat_scopes, g_scope_ndraws, (int)s->df, (unsigned)k->depth_test); }
    }
    if (g_ds_capture_now) {  // b579: log state of draws whose fs8 is in LARECOMP_MLN_DIRECT_LOG_FS=hex8,hex8,...
        static int lfs_init = -1; static char lfs[256];
        if (lfs_init < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_LOG_FS"); snprintf(lfs, sizeof lfs, "%s", e ? e : ""); lfs_init = 1; }
        if (lfs[0]) {
            uint32_t fk = ds_code_key(sp->fs_code);
            char tok[16]; snprintf(tok, sizeof tok, "%08x", fk);
            if (strstr(lfs, tok))
                dlog("shadow: lfs fs=%08x vs=%08x sco=%u w=%u h=%u ncol=%u dsucc=%u df=%d dt=%u dfunc=%u zw=%u cc=%u wm=%x,%x,%x,%x,%x,%x bl=%x", fk,
                     (uint32_t)(ds_code_key64(sp->vs_code) >> 32), g_ds.stat_scopes, s->w, s->h, s->ncolor, g_scope_ndraws,
                     (int)s->df, (unsigned)k->depth_test, (unsigned)k->depth_func, (unsigned)k->depth_write,
                     (unsigned)k->color_count, (unsigned)k->write_mask[0], (unsigned)k->write_mask[1], (unsigned)k->write_mask[2],
                     (unsigned)k->write_mask[3], (unsigned)k->write_mask[4], (unsigned)k->write_mask[5], (unsigned)k->blend_enable_mask);
        }
    }
    static int trace_big = -1, trace_all = -1;
    if (trace_big < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_TRACE_BIG"); trace_big = (e && *e && atoi(e)) ? 1 : 0; }
    if (trace_all < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_TRACE_ALL"); trace_all = (e && *e && atoi(e)) ? 1 : 0; }
    int tbgl = (g_ds_capture_now && (trace_all || (trace_big && s->w >= 1280 && s->h >= 720))) ? 1 : 0;
    {   // b653: trace draws of 10-bit (fmt64) sub-targets without a capture frame (the save-list bg bake
        // happens once on a transition frame, so it never lands in a triggered capture frame)
        static int trf64 = -1;
        if (trf64 < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_TRACE_F64"); trf64 = (e && *e && atoi(e)) ? 1 : 0; }
        if (trf64 && (int)s->cf[0] == 64 && s->w < 1920) tbgl = 1;
    }
    if (!tbgl && g_ds_capture_now) {  // b593: also trace draws whose fs key is in LARECOMP_MLN_DIRECT_LOG_CB
        static int ltf = -1; static char ltf_s[64];
        if (ltf < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_LOG_CB"); ltf = (e && *e) ? 1 : 0; if (ltf) snprintf(ltf_s, sizeof ltf_s, "%s", e); }
        if (ltf) {
            uint32_t fk = ds_code_key(sp->fs_code);
            char tok[16]; snprintf(tok, sizeof tok, "%08x", fk);
            if (strstr(ltf_s, tok)) tbgl = 1;
        }
    }
    int logk_hit = (g_ds_capture_now && g_logk >= 0 && (int)scope_k == g_logk) ? 1 : 0;
    if (logk_hit) tbgl = 1;
    g_trace_tex = tbgl;
    {   // b618: one-shot debug dump (no capture frame needed) for fs keys in LARECOMP_MLN_DIRECT_VBDBG=<hex8,...>:
        // inline constants (vs/fs cb1), rscale table, index buffer, raw VB0 vertices (a0/a1).
        static int vbdbg_init = -1; static char vbdbg_s[128];
        if (vbdbg_init < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_VBDBG"); vbdbg_s[0] = 0; if (e && *e) snprintf(vbdbg_s, sizeof vbdbg_s, "%s", e); vbdbg_init = 1; }  // b714: was vbdbg_init = 0 -> getenv() ran on every draw
        if (vbdbg_s[0]) {
            uint32_t fk = ds_code_key(sp->fs_code);
            char tok[16]; snprintf(tok, sizeof tok, "%08x", fk);
            if (strstr(vbdbg_s, tok)) {
                static uint32_t seen[32]; static int nseen;
                int found = 0;
                for (int i2 = 0; i2 < nseen; i2++) if (seen[i2] == fk) { found = 1; break; }
                if (!found && nseen < 32) {
                    seen[nseen++] = fk;
                    const float *vc = (const float *)(uintptr_t)sp->vs_const_addr;
                    const float *fc = (const float *)(uintptr_t)sp->fs_const_addr;
                    dlog("shadow: vbdbg fs=%08x vs=%08x sc=%ux%u vcs=(%llx,%u) fcs=(%llx,%u) vcbuf=(%u,%u,%u) fcbuf=(%u,%u,%u)",
                         fk, ds_code_key(sp->vs_code), s->w, s->h,
                         (unsigned long long)sp->vs_const_addr, sp->vs_const_size,
                         (unsigned long long)sp->fs_const_addr, sp->fs_const_size,
                         sp->vs_cbuf_size[0], sp->vs_cbuf_size[1], sp->vs_cbuf_size[2],
                         sp->fs_cbuf_size[0], sp->fs_cbuf_size[1], sp->fs_cbuf_size[2]);
                    dlog("shadow: vbdbg_const fs=%08x vf=%.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g | ff=%.6g %.6g %.6g %.6g %.6g %.6g %.6g %.6g",
                         fk, vc ? vc[0] : 0, vc ? vc[1] : 0, vc ? vc[2] : 0, vc ? vc[3] : 0, vc ? vc[4] : 0, vc ? vc[5] : 0, vc ? vc[6] : 0, vc ? vc[7] : 0,
                         fc ? fc[0] : 0, fc ? fc[1] : 0, fc ? fc[2] : 0, fc ? fc[3] : 0, fc ? fc[4] : 0, fc ? fc[5] : 0, fc ? fc[6] : 0, fc ? fc[7] : 0);
                    const float *rs = (const float *)g_ds.rscale.map;
                    if (rs) dlog("shadow: vbdbg_rscale fs=%08x %.4g %.4g %.4g %.4g %.4g %.4g %.4g %.4g (ok=%d)", fk, rs[0], rs[1], rs[2], rs[3], rs[4], rs[5], rs[6], rs[7], g_ds.rscale_ok);
                    {
                        uint16_t ix16[6] = {0, 0, 0, 0, 0, 0}; uint32_t ix32[6] = {0, 0, 0, 0, 0, 0};
                        if (d->indexed && d->index_addr) {
                            if (d->index_type == 1) memcpy(ix16, (const void *)(uintptr_t)(d->index_addr + (uint64_t)d->first_index * 2), sizeof ix16);
                            else if (d->index_type == 2) memcpy(ix32, (const void *)(uintptr_t)(d->index_addr + (uint64_t)d->first_index * 4), sizeof ix32);
                        }
                        dlog("shadow: vbdbg_idx fs=%08x indexed=%u type=%u count=%u first=%u addr=%llx i16=%u,%u,%u,%u,%u,%u i32=%u,%u,%u",
                             fk, (unsigned)d->indexed, (unsigned)d->index_type, d->index_count, d->first_index,
                             (unsigned long long)d->index_addr, ix16[0], ix16[1], ix16[2], ix16[3], ix16[4], ix16[5], ix32[0], ix32[1], ix32[2]);
                    }
                    for (uint32_t q0 = 0; q0 < 3; q0++) {
                        const auto &vb = st->vb[q0];
                        if (!vb.bound || !vb.addr || !vb.size) continue;
                        const float *v = (const float *)(uintptr_t)vb.addr;
                        uint32_t step = k->stream_stride[q0] ? k->stream_stride[q0] : 32;
                        uint32_t nv = vb.size / step; if (nv > 4) nv = 4;
                        uint32_t nf = step / 4; if (nf > 8) nf = 8;
                        for (uint32_t vi = 0; vi < nv; vi++)
                            dlog("shadow: vbdbg_vb fs=%08x st%u v%u a0=%.7g %.7g %.7g %.7g a1=%.7g %.7g %.7g %.7g | raw=%08x %08x %08x %08x %08x %08x %08x %08x",
                                 fk, q0, vi,
                                 nf > 0 ? v[vi * nf + 0] : 0, nf > 1 ? v[vi * nf + 1] : 0, nf > 2 ? v[vi * nf + 2] : 0, nf > 3 ? v[vi * nf + 3] : 0,
                                 nf > 4 ? v[vi * nf + 4] : 0, nf > 5 ? v[vi * nf + 5] : 0, nf > 6 ? v[vi * nf + 6] : 0, nf > 7 ? v[vi * nf + 7] : 0,
                                 ((const uint32_t *)v)[vi * nf + 0], ((const uint32_t *)v)[vi * nf + 1], ((const uint32_t *)v)[vi * nf + 2], ((const uint32_t *)v)[vi * nf + 3],
                                 nf > 4 ? ((const uint32_t *)v)[vi * nf + 4] : 0, nf > 5 ? ((const uint32_t *)v)[vi * nf + 5] : 0,
                                 nf > 6 ? ((const uint32_t *)v)[vi * nf + 6] : 0, nf > 7 ? ((const uint32_t *)v)[vi * nf + 7] : 0);
                    }
                    dlog("shadow: vbdbg_attr fs=%08x na=%u ns=%u used=%x stride=%u fmt0=%u fmt1=%u off0=%d off1=%d", fk, k->attrib_count, k->stream_count,
                         k->stream_used_mask, k->stream_stride[0], k->attrib_count > 0 ? k->attrib_format[0] : 0, k->attrib_count > 1 ? k->attrib_format[1] : 0,
                         k->attrib_count > 0 ? k->attrib_offset[0] : 0, k->attrib_count > 1 ? k->attrib_offset[1] : 0);
                }
            }
        }
    }
    uint64_t keept0 = ds_now_ns();
    DCmdKeep *kp = ds_new_keep();
    if (!kp) { g_ds.stat_unsupported++; return; }
    g_ds_t_keep_ns += ds_now_ns() - keept0;
    uint64_t dsgt0 = ds_now_ns();
    ds_gmem_prepare(st, sp);  // per-draw GMap/GFast heap copy for global-memory shaders (Vulkan b74)
    g_ds_t_gmem_ns += ds_now_ns() - dsgt0;
    // binding sets (creation deferred to after the static state is built: the plan cache fill path lives there)
    uint32_t maxset = 0;
    for (uint32_t i = 0; i < pipe->nlayouts && i < 4; i++) if (sp->desc_cnt[i]) maxset = i;
    if (tbgl) dlog("shadow: bigdraw seq=%u sc=%ux%u vp=(%.0f,%.0f,%.0f,%.0f) sc=(%d,%d,%d,%d) pair=%p flags=%llx cull=%u ff=%u blend=%x bl0=(%u,%u,%u,%u,%u,%u) cf=%d df=%d nset=%u dt=%u dw=%u st=%u wm=%x na=%u ns=%u used=%x vbstr=%u topo=%u ic=%u vc=%u zn=%.3g zf=%.3g pm=%u pr=%u cc=%u wm1=%x vk=%08x fk=%08x", g_ds.stat_draws, s->w, s->h, st->vp_x, st->vp_y, st->vp_w, st->vp_h, st->sc_x, st->sc_y, st->sc_w, st->sc_h, pairp, (unsigned long long)sp->flags, k->cull, k->front_face, k->blend_enable_mask, k->blend[0].src_c, k->blend[0].dst_c, k->blend[0].src_a, k->blend[0].dst_a, k->blend[0].op_c, k->blend[0].op_a, (int)s->cf[0], (int)s->df, maxset + 1, k->depth_test, k->depth_write, k->stencil_test, k->write_mask[0], k->attrib_count, k->stream_count, k->stream_used_mask, k->stream_count ? k->stream_stride[0] : 0, k->topology, d->indexed ? d->index_count : 0, d->indexed ? 0 : d->vertex_count, (double)st->depth_near, (double)st->depth_far, (unsigned)k->poly_mode, (unsigned)k->prim_restart, (unsigned)k->color_count, (unsigned)k->write_mask[1], ds_code_key64(sp->vs_code), ds_code_key64(sp->fs_code));
    if (tbgl && s->w == 480 && s->h == 272) { static int ccd = 0; if (ccd < 8) { ccd++; dlog("shadow: cc480 seq=%u cc=%u wm1=%x ncol=%u", g_ds.stat_draws, (unsigned)k->color_count, (unsigned)k->write_mask[1], (unsigned)s->ncolor); } }
    if (tbgl) {
        char uh[3 * 24 + 1]; int uho = 0;
        uh[0] = 0;
        if (st->uni[0][0].valid && st->uni[0][0].addr) {
            const uint8_t *u8 = (const uint8_t *)(uintptr_t)st->uni[0][0].addr;
            for (int z = 0; z < 24; z++) uho += snprintf(uh + uho, sizeof uh - (size_t)uho, "%02x", u8[z]);
        }
        char u1h[3 * 32 + 1]; int u1o = 0;
        u1h[0] = 0;
        if (st->uni[1][0].valid && st->uni[1][0].addr && st->uni[1][0].size >= 32) {
            const uint8_t *u8 = (const uint8_t *)(uintptr_t)st->uni[1][0].addr;
            for (int z = 0; z < 32; z++) u1o += snprintf(u1h + u1o, sizeof u1h - (size_t)u1o, "%02x", u8[z]);
        }
        dlog("shadow: bigst seq=%u rd=%u a2c=%u lop=%u dfunc=%u sf=%u/%u/%u sb=%u/%u/%u sref=%u sm=%x/%x vb0=(%llx,%u,%u,str%u) ub0=(%llx,%u) ub1=(%llx,%u) ufs0=(%llx,%u) idx=(%u %llx n%u f%u vo%d bi%u ic%u) vb=(v%u f%u) ub=%s u1=%s",
             g_ds.stat_draws, k->raster_discard, k->alpha_to_coverage, k->logic_op, k->depth_func,
             k->front_fail, k->front_zfail, k->front_zpass, k->back_fail, k->back_zfail, k->back_zpass,
             k->stencil_ref, k->stencil_read_mask, k->stencil_write_mask,
             (unsigned long long)st->vb[0].addr, st->vb[0].size, st->vb[0].bound, k->stream_stride[0],
             (unsigned long long)st->uni[0][0].addr, st->uni[0][0].size,
             (unsigned long long)st->uni[1][0].addr, st->uni[1][0].size,
             (unsigned long long)pipe->sp->fs_const_addr, pipe->sp->fs_const_size,
             (unsigned)d->indexed, (unsigned long long)d->index_addr, d->index_count, d->first_index, d->vertex_offset,
             d->base_instance, d->instance_count, d->vertex_count, d->first_vertex, uh, u1h);
        dlog("shadow: bigssbo seq=%u vs0=(%llx,%u,%u) fs0=(%llx,%u,%u) gmap=%llx n%u gfast=%llx/%u",
             g_ds.stat_draws,
             (unsigned long long)st->ssbo[0][0].addr, st->ssbo[0][0].size, st->ssbo[0][0].valid,
             (unsigned long long)st->ssbo[1][0].addr, st->ssbo[1][0].size, st->ssbo[1][0].valid,
             (unsigned long long)(uintptr_t)g_dgmem.gmap_res, g_dgmem.gmap_n,
             (unsigned long long)(uintptr_t)g_dgmem.gfast_res, g_dgmem.gfast_bytes);
    }
    if (logk_hit) {  // b575: full state + raw vb/ib dump of the selected main-scope draw ordinal
        dlog("shadow: logk hit scope_k=%u seq=%u pair=%p vk=%08x fk=%08x topo=%u cull=%u dt=%u dw=%u dfunc=%u ic=%u vc=%u itype=%u idxaddr=%llx fv=%u voj=%d bi=%u inst=%u/%u",
             scope_k, g_ds.stat_draws, pairp, ds_code_key64(sp->vs_code), ds_code_key64(sp->fs_code), (unsigned)k->topology,
             (unsigned)k->cull, (unsigned)k->depth_test, (unsigned)k->depth_write, (unsigned)k->depth_func,
             d->indexed ? d->index_count : 0, d->indexed ? 0 : d->vertex_count, (unsigned)d->index_type,
             (unsigned long long)d->index_addr, d->first_vertex, d->vertex_offset, d->base_instance, d->instance_count,
             d->first_instance);
        for (uint32_t a = 0; a < k->attrib_count && a < 16; a++)
            dlog("shadow: logk a%u fmt=%u stream=%u off=%d", a, k->attrib_format[a], (unsigned)k->attrib_stream[a], k->attrib_offset[a]);
        for (uint32_t v = 0; v < k->stream_count && v < 8; v++)
            dlog("shadow: logk st%u addr=%llx size=%u stride=%u divisor=%u maxoff=%u used=%u", v,
                 (unsigned long long)st->vb[v].addr, st->vb[v].size, k->stream_stride[v], k->stream_divisor[v], k->stream_maxoff[v],
                 (unsigned)((k->stream_used_mask >> v) & 1));
        const char *dd = "/data/storage/el2/base/haps/entry/files";
        char fp[256];
        snprintf(fp, sizeof fp, "%s/mln_direct_dk_ib.bin", dd);
        FILE *f = fopen(fp, "wb");
        if (f) {
            uint32_t isz = d->index_type == 0 ? 1 : d->index_type == 1 ? 2 : 4;
            uint64_t n = (uint64_t)d->index_count * isz;
            if (n > 4u << 20) n = 4u << 20;
            if (d->index_addr && n) fwrite((const void *)(uintptr_t)d->index_addr, 1, (size_t)n, f);
            fclose(f);
        }
        snprintf(fp, sizeof fp, "%s/mln_direct_dk_vb0.bin", dd);
        f = fopen(fp, "wb");
        if (f) {
            uint64_t n = st->vb[0].size ? st->vb[0].size : (16u << 20);
            if (n > 8u << 20) n = 8u << 20;
            if (st->vb[0].addr && n) fwrite((const void *)(uintptr_t)st->vb[0].addr, 1, (size_t)n, f);
            fclose(f);
        }
        dlog("shadow: logk dumped ib/vb0");
    }
    {   // b552: selective uniform dump for chosen draw seqs (LARECOMP_MLN_DIRECT_BIGUB=seq,seq,...)
        // b552: selective uniform dump for chosen draw seqs (LARECOMP_MLN_DIRECT_BIGUB=seq,seq,...; an entry
        // "f<hex>" matches the fs code key, "v<hex>" the vs code key -- lets a later run capture the same shaders
        // without knowing the run-specific draw seq numbers)
        static char ubtok[24][16]; static int ubn = -2;
        if (ubn == -2) {
            ubn = 0;
            const char *e = getenv("LARECOMP_MLN_DIRECT_BIGUB");
            if (e && *e) {
                const char *q = e;
                while (*q && ubn < 24) {
                    int n = 0; while (*q && *q != ',' && n < 15) { ubtok[ubn][n++] = *q++; }
                    ubtok[ubn][n] = 0; if (n) ubn++;
                    if (*q == ',') q++;
                }
            }
        }
        int ubmatch = 0;
        for (int ui = 0; ui < ubn && !ubmatch; ui++) {
            const char *t = ubtok[ui];
            if (t[0] == 'f' && t[1]) ubmatch = (ds_code_key8(sp->fs_code) == (uint32_t)strtoul(t + 1, nullptr, 16));
            else if (t[0] == 'v' && t[1]) ubmatch = (ds_code_key8(sp->vs_code) == (uint32_t)strtoul(t + 1, nullptr, 16));
            else ubmatch = ((uint32_t)atoi(t) == g_ds.stat_draws);
        }
        if (ubmatch && g_ds_capture_now) {  // b650: only during the capture frame (whole-run dump flooded the log)
            for (int sl = 0; sl < 2; sl++)
                for (int q = 0; q < DS_SHADOW_UNI_SLOTS; q++) {
                    const DShadowBuf *ub = &st->uni[sl][q];
                    if (!(ub->valid && ub->addr && ub->size)) continue;
                    const float *f = (const float *)(uintptr_t)ub->addr;
                    uint32_t nf = ub->size / 4; if (nf > 160) nf = 160;
                    char lb[1100]; int lo = 0; lb[0] = 0;
                    for (uint32_t z = 0; z < nf && lo < (int)sizeof(lb) - 20; z++)
                        lo += snprintf(lb + lo, sizeof lb - (size_t)lo, "%g ", (double)f[z]);
                    dlog("shadow: bigub seq=%u sl=%d sb=%d addr=%llx size=%u f=%s", g_ds.stat_draws, sl, q,
                         (unsigned long long)ub->addr, ub->size, lb);
                }
            // b560: inline-constant banks (binding 1) + current scope state, to verify cb1[0][0] (depth layer scale)
            {
                const float *cv = (const float *)(uintptr_t)sp->vs_const_addr;
                uint32_t ncv = sp->vs_const_size / 4; if (ncv > 12) ncv = 12;
                char cvb[400]; int cvo = 0; cvb[0] = 0;
                if (cv) for (uint32_t z2 = 0; z2 < ncv; z2++) cvo += snprintf(cvb + cvo, sizeof cvb - (size_t)cvo, "%g ", (double)cv[z2]);
                dlog("shadow: bigcv seq=%u stg=0 addr=%llx size=%u f=%s", g_ds.stat_draws,
                     (unsigned long long)sp->vs_const_addr, sp->vs_const_size, cvb);
                const float *cf2 = (const float *)(uintptr_t)sp->fs_const_addr;
                uint32_t ncf2 = sp->fs_const_size / 4; if (ncf2 > 12) ncf2 = 12;
                cvb[0] = 0; cvo = 0;
                if (cf2) for (uint32_t z2 = 0; z2 < ncf2; z2++) cvo += snprintf(cvb + cvo, sizeof cvb - (size_t)cvo, "%g ", (double)cf2[z2]);
                dlog("shadow: bigcv seq=%u stg=1 addr=%llx size=%u f=%s", g_ds.stat_draws,
                     (unsigned long long)sp->fs_const_addr, sp->fs_const_size, cvb);
                dlog("shadow: bigsc seq=%u w=%u h=%u ncol=%u df=%d dptr=%llx dclr=%u dclrv=%g", g_ds.stat_draws,
                     s->w, s->h, s->ncolor, (int)s->df, (unsigned long long)s->depth, (unsigned)s->depth_clear,
                     (double)s->clear_depth);
            }
        }
    }
    {
        static int dub = -1;
        if (dub < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_DUB"); dub = (e && *e && atoi(e)) ? 1 : 0; }
        if (dub) {
            dlog("shadow: dub seq=%u sc=%ux%u", g_ds.stat_draws, s->w, s->h);
            for (int sl = 0; sl < 2; sl++)
                for (int q = 0; q < DS_SHADOW_UNI_SLOTS; q++) {
                    const DShadowBuf *ub = &st->uni[sl][q];
                    if (ub->valid && ub->addr) {
                        char hx[3 * 32 + 4]; int ho = 0; hx[0] = 0;
                        uint32_t hn = ub->size < 32 ? ub->size : 32;
                        const uint8_t *p8 = (const uint8_t *)(uintptr_t)ub->addr;
                        for (uint32_t z = 0; z < hn && ho < (int)sizeof hx - 3; z++)
                            ho += snprintf(hx + ho, sizeof hx - (size_t)ho, "%02x", p8[z]);
                        dlog("shadow: dubu seq=%u stg=%d bind=%d addr=%llx size=%u hx=%s", g_ds.stat_draws, sl, q + 3,
                             (unsigned long long)ub->addr, ub->size, hx);
                    }
                }
            for (int sl2 = 0; sl2 < 2; sl2++) {
                const DShadowBuf *b0 = &st->uni[sl2][0];
                if (!(b0->valid && b0->addr && b0->size)) continue;
                const float *f = (const float *)(uintptr_t)b0->addr;
                uint32_t nf = b0->size / 4;
                if (nf > 140) nf = 140;
                char line[768];
                int o = 0;
                line[0] = 0;
                for (uint32_t i = 0; i < nf; i++) {
                    o += snprintf(line + o, sizeof line - (size_t)o, "%g ", (double)f[i]);
                    if ((i % 16) == 15 || i + 1 == nf) {
                        dlog("shadow: dubv seq=%u stg=%d row=%u %s", g_ds.stat_draws, sl2, (i / 16) * 4, line);
                        o = 0; line[0] = 0;
                    }
                }
            }
            {   // b479: guest VB / IB bytes + vertex layout for this draw (verify a0 corner data & attrib format)
                const auto &vb0 = st->vb[0];
                char vh[3 * 40 + 4]; int vho = 0; vh[0] = 0;
                if (vb0.addr) {
                    const uint8_t *p8 = (const uint8_t *)(uintptr_t)vb0.addr;
                    for (int z = 0; z < 40; z++) vho += snprintf(vh + vho, sizeof vh - (size_t)vho, "%02x", p8[z]);
                }
                char ih[3 * 24 + 4]; int iho = 0; ih[0] = 0;
                if (d->indexed && d->index_addr) {
                    const uint8_t *p8 = (const uint8_t *)(uintptr_t)d->index_addr;
                    for (int z = 0; z < 24; z++) iho += snprintf(ih + iho, sizeof ih - (size_t)iho, "%02x", p8[z]);
                }
                dlog("shadow: dubgeo seq=%u vbaddr=%llx vbsz=%u vbstr=%u bound=%u na=%u afmt0=%x astr0=%u aoff0=%d afmt1=%x itype=%u ib=%s vb=%s",
                     g_ds.stat_draws, (unsigned long long)vb0.addr, vb0.size, k->stream_stride[0], (unsigned)vb0.bound,
                     (unsigned)k->attrib_count, k->attrib_format[0], (unsigned)k->attrib_stream[0], k->attrib_offset[0],
                     k->attrib_count > 1 ? k->attrib_format[1] : 0, (unsigned)d->index_type, ih, vh);
            }
        }
    }
    kp->rbs.firstSet = 0;
    kp->rbs.bindingSetCount = maxset + 1;
    kp->rbs.bindingSets = kp->sets;
    // vertex buffers: preserve stream index == binding index (unused streams filled with dummy)
    uint32_t maxs = k->stream_count < DS_SHADOW_VBS ? k->stream_count : DS_SHADOW_VBS;
    if (maxs == 0) maxs = 1;
    uint32_t max_used = 0;
    for (uint32_t sidx = 0; sidx < maxs; sidx++)
        if (k->stream_used_mask & (1u << sidx)) max_used = sidx;
    uint32_t nvb = max_used + 1;
    DBuf *dbg_vb_db = nullptr;
    uint32_t dbg_vb_stride = 0;
    for (uint32_t sidx = 0; sidx < nvb; sidx++) {
        if (!(k->stream_used_mask & (1u << sidx))) {
            kp->vbres[sidx] = g_ds.dummy_buf; kp->vbsz[sidx] = 256; kp->vbstr[sidx] = 1; kp->vboff[sidx] = 0;
            continue;
        }
        const auto &vb = st->vb[sidx];
        uint32_t stride = k->stream_stride[sidx];
        uint64_t maxoff = k->stream_maxoff[sidx];
        uint64_t sz = 0;
        if (vb.bound && vb.addr) {
            if (d->indexed) {
                sz = vb.size ? vb.size : (maxoff + (uint64_t)(stride ? stride : 16) * 1024);
            } else {
                uint32_t ic = d->instance_count ? d->instance_count : 1;
                uint64_t cnt = k->stream_divisor[sidx] ? (uint64_t)d->base_instance + ic
                                                       : (uint64_t)d->first_vertex + d->vertex_count;
                sz = cnt * (stride ? stride : 16) + maxoff + 16;
            }
            if (sz < 64) sz = 64;
            if (vb.size && sz > (uint64_t)vb.size + 4096) sz = (uint64_t)vb.size + 4096;
            if (sz > (48u << 20)) sz = 48u << 20;
        }
        DBuf *db = nullptr;
        MlnResource vsnap = nullptr; uint32_t vsrng = 0; uint64_t vsoff = 0;
        if (vb.bound && vb.addr) {
            if (sz <= 65536) ds_snap_buf(vb.addr, (uint32_t)sz, MLN_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vsnap, &vsrng, &vsoff);  // b479 fresh VB snapshot
            if (!vsnap) db = ds_get_vb_buf(vb.addr, (uint32_t)sz);
        }
        if (vsnap) { kp->vbres[sidx] = vsnap; kp->vbsz[sidx] = vsrng; kp->vbstr[sidx] = stride; kp->vboff[sidx] = vsoff; }
        else if (!db) { g_ds.stat_miss_vb++; kp->vbres[sidx] = g_ds.dummy_buf; kp->vbsz[sidx] = 256; kp->vbstr[sidx] = stride ? stride : 1; kp->vboff[sidx] = 0; }
        else { kp->vbres[sidx] = db->res; kp->vbsz[sidx] = sz; kp->vbstr[sidx] = stride; kp->vboff[sidx] = 0; if (!dbg_vb_db) { dbg_vb_db = db; dbg_vb_stride = stride; } }
    }
    kp->rv.firstBinding = 0; kp->rv.bindingCount = nvb;
    kp->rv.bufferResources = kp->vbres; kp->rv.offsets = kp->vboff; kp->rv.sizes = kp->vbsz; kp->rv.strides = kp->vbstr;
    // index buffer
    int u8_idx = 0;
    if (d->indexed) {
        uint32_t isz = d->index_type == 0 ? 1 : d->index_type == 1 ? 2 : 4;
        uint64_t need = ((uint64_t)d->first_index + d->index_count) * isz;
        if (need < 64) need = 64;
        if (need > (48u << 20)) need = (48u << 20);
        if (d->index_type == 0) {
            // expand U8 to U16 into an arena slice
            u8_idx = 1;
            uint32_t n = d->index_count;
            uint32_t bytes = n * 2 + 2;
            MlnResource er = nullptr;
            uint64_t eoff = ds_arena_alloc(bytes, &er);
            uint8_t *emap = (er && eoff != UINT64_MAX) ? ds_arena_ptr(er, eoff) : nullptr;
            if (emap) {
                const uint8_t *src = (const uint8_t *)(uintptr_t)(d->index_addr + d->first_index);
                uint16_t *o = (uint16_t *)emap;
                for (uint32_t i2 = 0; i2 < n; i2++) o[i2] = src[i2];
                kp->rib.bufferResource = er;
                kp->rib.offset = eoff;
                kp->rib.size = bytes;
            } else {
                kp->rib.bufferResource = g_ds.dummy_buf;
                kp->rib.offset = 0;
                kp->rib.size = 256;
            }
            kp->rib.indexType = MLN_INDEX_TYPE_UINT16;
        } else {
            DBuf *db = nullptr;
            MlnResource isnap = nullptr; uint32_t isrng = 0; uint64_t ioff = 0;
            if (need <= 65536) ds_snap_buf(d->index_addr, (uint32_t)need, MLN_BUFFER_USAGE_INDEX_BUFFER_BIT, &isnap, &isrng, &ioff);  // b479 fresh IB snapshot
            if (!isnap) db = ds_get_buf(d->index_addr, (uint32_t)need, MLN_BUFFER_USAGE_INDEX_BUFFER_BIT);
            if (isnap) { kp->rib.bufferResource = isnap; kp->rib.size = isrng; kp->rib.offset = ioff; }
            else if (!db) { g_ds.stat_miss_vb++; kp->rib.bufferResource = g_ds.dummy_buf; kp->rib.size = 256; kp->rib.offset = 0; }
            else { kp->rib.bufferResource = db->res; kp->rib.size = need; kp->rib.offset = 0; }
            kp->rib.indexType = d->index_type == 1 ? MLN_INDEX_TYPE_UINT16 : MLN_INDEX_TYPE_UINT32;
        }
    }
    kp->rsd.resourceBindingSets = &kp->rbs;
    kp->rsd.resourceProgramConstants = &kp->rpc;
    kp->rsd.resourceVertexBuffers = nvb ? &kp->rv : nullptr;
    kp->rsd.resourceIndexBuffer = &kp->rib;
    // dynamic viewport/scissor
    int simple = ds_simple_on();
    float w = st->vp_w, h = st->vp_h;
    if (w <= 0) w = 1; if (h == 0) h = 1;
    float zn = st->depth_near < 0 ? 0 : (st->depth_near > 1 ? 1 : st->depth_near);
    float zf = st->depth_far < 0 ? 0 : (st->depth_far > 1 ? 1 : st->depth_far);
    kp->vp.x = st->vp_x; kp->vp.y = st->vp_y + h; kp->vp.width = w; kp->vp.height = -h;
    if (ds_posvp_on()) { kp->vp.y = st->vp_y; kp->vp.height = h; }
    { int fx = ds_fix_mask(); if (fx & 2) { kp->vp.minDepth = 0; kp->vp.maxDepth = 1; } if (fx & 32) { kp->vp.y = st->vp_y; kp->vp.height = h; } }
    kp->vp.minDepth = zn; kp->vp.maxDepth = zf;
    kp->vpd.firstViewport = 0; kp->vpd.viewportCount = 1; kp->vpd.viewports = &kp->vp;
    int32_t sx = st->sc_x, sy = st->sc_y, sw = st->sc_w, sh = st->sc_h;
    if (sx < 0) { sw += sx; sx = 0; }
    if (sy < 0) { sh += sy; sy = 0; }
    if (sw < 0) sw = 0; if (sh < 0) sh = 0;
    if ((uint32_t)(sx + sw) > s->w) sw = (int32_t)s->w - sx;
    if ((uint32_t)(sy + sh) > s->h) sh = (int32_t)s->h - sy;
    if (sw < 0) sw = 0; if (sh < 0) sh = 0;
    { int fx = ds_fix_mask(); if (fx & 64) { kp->vp.x = 0; kp->vp.y = (fx & 32) ? 0 : (float)s->h; kp->vp.width = (float)s->w; kp->vp.height = (fx & 32) ? (float)s->h : -(float)s->h; kp->vp.minDepth = 0; kp->vp.maxDepth = 1; } }
    { int fx = ds_fix_mask(); if ((fx & 512) && s->w < 1000) { kp->vp.x = 0; kp->vp.y = 720; kp->vp.width = 1280; kp->vp.height = -720; } }
    if (simple) {
        kp->vp.x = 0; kp->vp.y = 0; kp->vp.width = (float)s->w; kp->vp.height = (float)s->h;
        kp->vp.minDepth = 0; kp->vp.maxDepth = 1;
        sx = 0; sy = 0; sw = (int32_t)s->w; sh = (int32_t)s->h;
    }
    kp->scr.origin.x = sx; kp->scr.origin.y = sy; kp->scr.size.width = (uint32_t)sw; kp->scr.size.height = (uint32_t)sh;
    kp->scd.firstScissor = 0; kp->scd.scissorCount = 1; kp->scd.scissors = &kp->scr;
    kp->ss.viewport = &kp->vpd; kp->ss.scissor = &kp->scd;
    kp->ss.dynamicState = ds_dyn_state();
    if (tbgl && ((s->w == 480 && s->h == 272) || (s->w == 960 && s->h == 540))) { static int vd = 0; if (vd < 12) { vd++; dlog("shadow: vpout seq=%u sc=%ux%u vp=(%.1f,%.1f,%.1f,%.1f) scr=(%d,%d,%u,%u) simple=%d zn=%.2f zf=%.2f", g_ds.stat_draws, s->w, s->h, kp->vp.x, kp->vp.y, kp->vp.width, kp->vp.height, kp->scr.origin.x, kp->scr.origin.y, kp->scr.size.width, kp->scr.size.height, simple, zn, zf); } }
    kp->ss.topology = simple ? MLN_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : (MlnPrimitiveTopology)k->topology;
    { int fx = ds_fix_mask(); if ((fx & 16) || (fx & 64)) { kp->ss.topology = MLN_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; kp->ss.primitiveRestartEnable = MLN_FALSE; } }
    kp->ss.primitiveRestartEnable = (!simple && k->prim_restart) ? MLN_TRUE : MLN_FALSE;
    kp->ss.lineWidth = 1.0f;
    kp->ss.viewportCount = 1; kp->ss.scissorCount = 1;
    kp->ss.rasterizerDiscardEnable = (!simple && k->raster_discard) ? MLN_TRUE : MLN_FALSE;
    static int nocull = -1;
    if (nocull < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_NOCULL"); nocull = (e && *e && atoi(e)) ? 1 : 0; }
    kp->ss.cullMode = (simple || nocull) ? MLN_CULL_MODE_NONE_BIT
                             : (k->cull == 1 ? MLN_CULL_MODE_FRONT_BIT : k->cull == 2 ? MLN_CULL_MODE_BACK_BIT : MLN_CULL_MODE_NONE_BIT);
    {
        bool ccw = k->front_face == 1;
        bool flip_y = (mlnShimWindowOrigin() == 0);
        kp->ss.frontFace = simple ? MLN_FRONT_FACE_COUNTER_CLOCKWISE
                                  : ((ccw != flip_y) ? MLN_FRONT_FACE_COUNTER_CLOCKWISE : MLN_FRONT_FACE_CLOCKWISE);
    }
    { int fx = ds_fix_mask(); if (fx & 1) kp->ss.cullMode = MLN_CULL_MODE_NONE_BIT; if (fx & 4) kp->ss.frontFace = MLN_FRONT_FACE_COUNTER_CLOCKWISE; }
    kp->ss.depthTestEnable = (!simple && k->depth_test) ? MLN_TRUE : MLN_FALSE;
    kp->ss.depthWriteEnable = (!simple && k->depth_write) ? MLN_TRUE : MLN_FALSE;
    kp->ss.depthCompareOp = ds_compare(k->depth_func);
    kp->ss.stencilTestEnable = (!simple && k->stencil_test) ? MLN_TRUE : MLN_FALSE;
    if (s->df == MLN_FORMAT_UNDEFINED) { kp->ss.depthTestEnable = MLN_FALSE; kp->ss.depthWriteEnable = MLN_FALSE; kp->ss.stencilTestEnable = MLN_FALSE; }
    // b602: NVN polygon offset -> dynamic depth bias.  Snapshot mapping (mln_lower.c:574): offset_units holds the
    // constant factor (NVN offsetUnits), offset_scale the slope factor (NVN offsetFactor), offset_enables & 4 = on.
    // D16 depth (0x32) kept in a wide D32/X8D24 format needs the constant term scaled x256 like the Vulkan path.
    {
        static int nobias = -1;
        if (nobias < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_NO_BIAS"); nobias = (e && *e && atoi(e)) ? 1 : 0; }
        int on = (!simple && (st->offset_enables & 4) && !nobias) ? 1 : 0;
        // b603: applying bias on every pass made the batched frame submit fail with DEVICE_LOST at capture time in
        // b602 (twice in a row; NO_BIAS=1 was clean), so restrict to depth-only passes (shadow maps) for now.
        {
            static int allp = -1;
            if (allp < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_BIAS_ALL"); allp = (e && *e && atoi(e)) ? 1 : 0; }
            if (!allp && s->ncolor != 0) on = 0;
        }
        float cf = 0.0f, sf = 0.0f, cl = 0.0f;
        if (on) {
            cf = st->offset_units; sf = st->offset_scale; cl = st->offset_clamp;
            if (k->depth_format == 0x32 && (s->df == MLN_FORMAT_D32_SFLOAT || s->df == MLN_FORMAT_X8_D24_UNORM_PACK32)) cf *= 256.0f;
        }
        kp->ss.depthBiasEnable = on ? MLN_TRUE : MLN_FALSE;
        kp->dbd.depthBiasConstantFactor = cf;
        kp->dbd.depthBiasSlopeFactor = sf;
        kp->dbd.depthBiasClamp = cl;
        kp->ss.depthBias = &kp->dbd;
        if (on && (cf != 0.0f || sf != 0.0f || cl != 0.0f)) {
            static uint32_t ndbl;
            if (ndbl < 8) { ndbl++; dlog("shadow: depth bias on: const=%g slope=%g clamp=%g depthFmt=%#x df=%d", cf, sf, cl, (unsigned)k->depth_format, (int)s->df); }
        }
    }
    for (int i = 0; i < 4; i++) kp->ss.blendConstants[i] = st->blend_const[i];
    // command
    if (d->indexed) {
        kp->dic.indexCount = d->index_count;
        kp->dic.instanceCount = d->instance_count ? d->instance_count : 1;
        kp->dic.firstIndex = u8_idx ? 0u : d->first_index;
        kp->dic.vertexOffset = (uint32_t)d->vertex_offset;
        kp->dic.firstInstance = d->base_instance;
        kp->gcmd.type = MLN_GRAPHICS_COMMAND_TYPE_DRAW_INDEXED;
        kp->gcmd.data.drawIndexed = &kp->dic;
    } else {
        kp->dc.vertexCount = d->vertex_count;
        kp->dc.instanceCount = d->instance_count ? d->instance_count : 1;
        kp->dc.firstVertex = d->first_vertex;
        kp->dc.firstInstance = d->first_instance;
        kp->gcmd.type = MLN_GRAPHICS_COMMAND_TYPE_DRAW;
        kp->gcmd.data.draw = &kp->dc;
    }
    kp->ccd.command = &kp->gcmd;
    kp->ccd.resourceSet = &kp->rsd;
    kp->ccd.stateSet = &kp->ss;
    // ---- b516 plan-cache path: reuse the persistent OG of this plan, refresh its binding-set instances ----
    if (ds_plancache_on() == 1) {
        DPlan *pl = ds_plan_get(pipe, &kp->ss, d->indexed ? 1u : 0u);
        if (pl) {
            if (pl->use_frame != g_ds.cur_frame) { pl->use_frame = g_ds.cur_frame; pl->use_cnt = 0; }
            uint32_t ui = pl->use_cnt;
            DPlanInst *pi = ui < DS_PLAN_MAX_INST ? ds_plan_inst(pl, ui) : nullptr;
            if (pi) {
                uint64_t pt0 = ds_now_ns();
                int ok = 1;
                for (uint32_t i = 0; i <= maxset; i++) {
                    if (!sp->desc_cnt[i]) continue;
                    if (!pi->sets[i]) {
                        DS_STEP("CreateBindingSet seti=%u pipe=%p", i, (void *)pipe);
                        pi->sets[i] = g_api.CreateBindingSet(dev->dev, pipe->layouts[i], i);
                        if (!pi->sets[i]) { ok = 0; break; }
                    }
                }
                if (ok) {
                    uint64_t pf0 = ds_now_ns();
                    for (uint32_t i = 0; i <= maxset; i++)
                        if (sp->desc_cnt[i]) ds_fill_binding_set(pi->sets[i], pipe, i, st, &g_ds.stat_bind_err);
                    g_ds_t_bsfill_ns += ds_now_ns() - pf0;
                    if (!pi->og) {
                        MlnBindingSet tsets[4] = { pi->sets[0], pi->sets[1], pi->sets[2], pi->sets[3] };
                        MlnResourceBindingSets trbs{};
                        trbs.firstSet = 0; trbs.bindingSetCount = maxset + 1; trbs.bindingSets = tsets;
                        MlnResourceSetDescriptor trsd = kp->rsd; trsd.resourceBindingSets = &trbs;
                        MlnGraphicsCommandDescriptor tccd = kp->ccd; tccd.resourceSet = &trsd;
                        MlnGraphicsObjectGroupDescriptor tog{};
                        tog.program = pipe->prog; tog.resourceSet = &trsd; tog.commandCount = 1; tog.commands = &tccd;
                        DS_STEP("CreateOG plan pipe=%p prog=%p sets=%u", (void *)pipe, (void *)pipe->prog, maxset + 1);
                        MlnObjectGroup og = g_api.CreateGraphicsObjectGroup(dev->dev, &tog);
                        if (!og) {
                            if (g_ds.stat_bind_err < 12) dlog("shadow: plan OG create failed pipe=%p", (void *)pipe);
                            g_ds.stat_bind_err++;
                        } else { pi->og = og; ds_plan_og_add(og); }
                    } else {
                        MlnResourceBindingSets trbs{};
                        trbs.firstSet = 0; trbs.bindingSetCount = maxset + 1; trbs.bindingSets = pi->sets;
                        uint64_t pu0 = ds_now_ns();
                        MlnStatus ust = ds_og_update(dev, pi->og, &trbs, kp, d->indexed ? 1 : 0);
                        g_ds_t_bsupd_ns += ds_now_ns() - pu0;
                        if (ust != MLN_STATUS_SUCCESS && g_stat_plan_upd_fail < 8) {
                            g_stat_plan_upd_fail++;
                            dlog("shadow: plan OG update fail st=%d idx=%d", (int)ust, (int)d->indexed);
                        }
                    }
                    if (pi->og) {
                        pl->use_cnt = ui + 1;
                        if (s->nogs >= DD_SCOPE_OGS) ds_scope_submit();
                        s->ogs[s->nogs++] = pi->og;
                        s->has_draw = 1;
                        g_ds.stat_draws_ok++; g_stat_plan_hits++;
                        g_ds_t_bs_ns += ds_now_ns() - pt0;
                        if (g_stat_plan_hits == 1) dlog("shadow: plancache first hit pipe=%p sets=%u", (void *)pipe, maxset + 1);
                        return;
                    }
                }
            }
        } else {
            g_stat_plan_miss++;
        }
    }
    // ---- old path: fresh binding sets + OG per draw ----
    {
        uint64_t dsbt0 = ds_now_ns();
        for (uint32_t i = 0; i < pipe->nlayouts && i < 4; i++) {
            if (sp->desc_cnt[i]) kp->sets[i] = ds_make_binding_set(pipe, i, st, &g_ds.stat_bind_err, kp);
        }
        kp->rbs.firstSet = 0; kp->rbs.bindingSetCount = maxset + 1; kp->rbs.bindingSets = kp->sets;
        g_ds_t_bs_ns += ds_now_ns() - dsbt0;
    }
    if (g_ds.stat_draws_ok < 3) {
        char hb[3 * 48 + 4]; int ho = 0;
        if (dbg_vb_db && dbg_vb_db->map) {
            const uint8_t *p8 = (const uint8_t *)dbg_vb_db->map;
            uint32_t hn = dbg_vb_db->size < 48 ? dbg_vb_db->size : 48;
            for (uint32_t z = 0; z < hn && ho < (int)sizeof hb - 3; z++) ho += snprintf(hb + ho, sizeof hb - (size_t)ho, "%02x", p8[z]);
        } else hb[0] = 0;
        dlog("shadow: dbg#%u pair=%p spv=%u/%u flags=%llx topo=%u cull=%u ff=%u blend=%x wm=%x dt=%u dw=%u st=%u na=%u ns=%u used=%x nvb=%u vbsz=%llu vbstr=%u vb0=%s",
             g_ds.stat_draws_ok, (void *)sp, sp->vs_spv_n, sp->fs_spv_n, (unsigned long long)sp->flags, k->topology,
             k->cull, k->front_face, k->blend_enable_mask, k->write_mask[0], k->depth_test, k->depth_write, k->stencil_test,
             k->attrib_count, k->stream_count, k->stream_used_mask, nvb, (unsigned long long)kp->vbsz[max_used], dbg_vb_stride, hb);
        char ab[256]; int ao = 0; ab[0] = 0;
        for (uint32_t z = 0; z < k->attrib_count && z < 8; z++)
            ao += snprintf(ab + ao, sizeof ab - (size_t)ao, "%s%x/s%u@%d", z ? "," : "", k->attrib_format[z],
                           k->attrib_stream[z], k->attrib_offset[z]);
        char ub[3 * 32 + 4]; int uo = 0; ub[0] = 0;
        if (st->uni[0][0].valid && st->uni[0][0].addr && st->uni[0][0].size) {
            const uint8_t *p8 = (const uint8_t *)(uintptr_t)st->uni[0][0].addr;
            uint32_t hn = st->uni[0][0].size < 32 ? st->uni[0][0].size : 32;
            for (uint32_t z = 0; z < hn && uo < (int)sizeof ub - 3; z++) uo += snprintf(ub + uo, sizeof ub - (size_t)uo, "%02x", p8[z]);
        }
        char ib[3 * 24 + 4]; int io = 0; ib[0] = 0;
        if (d->indexed && d->index_addr) {
            const uint8_t *p8 = (const uint8_t *)(uintptr_t)d->index_addr;
            for (uint32_t z = 0; z < 24 && io < (int)sizeof ib - 3; z++) io += snprintf(ib + io, sizeof ib - (size_t)io, "%02x", p8[z]);
        }
        dlog("shadow: dbg#%u attrs=[%s] idx=(t%u a%llx c%u f%u) ubo0=(%llx,%u) %s ib=%s bl=(%u,%u,%u,%u,%u,%u) cf=%d df=%d",
             g_ds.stat_draws_ok, ab, d->index_type, (unsigned long long)d->index_addr, d->index_count, d->first_index,
             (unsigned long long)st->uni[0][0].addr, st->uni[0][0].size, ub, ib,
             k->blend[0].src_c, k->blend[0].dst_c, k->blend[0].src_a, k->blend[0].dst_a, k->blend[0].op_c, k->blend[0].op_a,
             (int)s->cf[0], (int)s->df);
    }
    MlnGraphicsObjectGroupDescriptor ogd{};
    ogd.program = pipe->prog;
    ogd.resourceSet = &kp->rsd;
    ogd.commandCount = 1;
    ogd.commands = &kp->ccd;
    {
        MlnGraphicsObjectGroupModifierContent amc[4] = {};
        uint32_t nam = 0;
        amc[nam].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_COMMAND;
        if (d->indexed) amc[nam].data.drawIndexed = &kp->dic; else amc[nam].data.draw = &kp->dc;
        nam++;
        amc[nam].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_VIEWPORT; amc[nam].data.viewport = &kp->vpd; nam++;
        amc[nam].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_SCISSOR; amc[nam].data.scissor = &kp->scd; nam++;
        amc[nam].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_BLEND_CONSTANTS;
        for (int q = 0; q < 4; q++) amc[nam].data.blendConstants[q] = kp->ss.blendConstants[q];
        nam++;
        MlnGraphicsObjectGroupModifier amod{};
        amod.commandIndex = 0; amod.contentCount = nam; amod.contents = amc;
        ds_apibench(&ogd, &amod, pipe, st, maxset);
    }
    if (s->nogs >= DD_SCOPE_OGS) { ds_scope_submit(); return; }
    uint64_t ogt0 = ds_now_ns();
    MlnObjectGroup og = g_api.CreateGraphicsObjectGroup(dev->dev, &ogd);
    g_ds_t_og_ns += ds_now_ns() - ogt0; g_ds_og_n++;
    if (og && ds_plancache_on() == 2) {
        static int cu_log;
        MlnResourceBindingSets trbs{};
        trbs.firstSet = 0; trbs.bindingSetCount = maxset + 1; trbs.bindingSets = kp->sets;
        MlnStatus us = ds_og_update(dev, og, &trbs, kp, d->indexed ? 1 : 0);
        if (!cu_log) { cu_log = 1; dlog("shadow: create+update test st=%d", (int)us); }
    }
    if (!og) {
        if (g_ds.stat_bind_err < 12) dlog("shadow: CreateGraphicsObjectGroup failed draw=%u prog=%p nvb=%u", g_ds.stat_draws, (void *)pipe->prog, nvb);
        g_ds.stat_bind_err++;
        return;
    }
    s->ogs[s->nogs++] = og;
    s->has_draw = 1;
    /*DP*/
    if (g_ds.stat_draws_ok < 8)
        dlog("shadow: draw#%u prog=%p nvb=%u nset=%u vp=(%.1f,%.1f,%.1f,%.1f) sc=(%d,%d,%u,%u) idx=%d ic=%u vc=%u",
             g_ds.stat_draws_ok, (void *)pipe->prog, nvb, maxset + 1, st->vp_x, st->vp_y, st->vp_w, st->vp_h,
             sx, sy, (unsigned)sw, (unsigned)sh, (int)d->indexed, d->indexed ? d->index_count : d->vertex_count,
             d->instance_count);
    g_ds.stat_draws_ok++;
}

// ---- readback of the frame's RTs ----
// ---- dprobe: synthetic pass replaying the saved working draw (see globals above) ----
static void ds_dprobe_run(void) {
    dlog("shadow: dprobe mode=%d saved=%d src=%p pipe=%p kp_idx=%u", g_dprobe_mode, g_test_saved, (void *)g_test_src,
         (void *)g_test_pipe, g_test_keep_idx);
    if (!g_test_saved || !g_test_pipe || !g_test_pipe->prog || !g_ds.ctx_ok) return;
    if (g_ds.sc_open) ds_scope_submit();
    DImg *t = ds_get_rt_img((void *)(uintptr_t)0xd0b0b0b1ull, 0, 800, 600, MLN_FORMAT_R8G8B8A8_UNORM, 0);
    if (!t) { dlog("shadow: dprobe no test img"); return; }
    DScope *s = &g_ds.sc;
    memset(s->color_clear, 0, sizeof s->color_clear);
    s->ncolor = 1; s->color[0] = t->key; s->cf[0] = t->fmt; s->df = MLN_FORMAT_UNDEFINED; s->depth = nullptr;
    s->w = 800; s->h = 600; s->color_clear[0] = 1;
    s->clear_color[0][0] = 0.0f; s->clear_color[0][1] = 0.0f; s->clear_color[0][2] = 0.0f; s->clear_color[0][3] = 1.0f;
    s->depth_clear = 0; s->has_draw = 0; s->nogs = 0;
    uint32_t errs = 0;
    unsigned char *paf = (unsigned char *)&g_test_st;
    unsigned char *pbk = paf; dlog("shadow: dprobe st_size=%u", (unsigned)sizeof(DShadowState));
    g_tex_override = (g_dprobe_mode == 1 && g_test_src) ? g_test_src->view : nullptr;
    dlog("shadow: dprobe override=%p st_view=%p", (void *)g_tex_override, (void *)(g_test_src ? g_test_src->view : nullptr));
    MlnBindingSet nbs = ds_make_binding_set(g_test_pipe, 0, &g_test_st, &errs, nullptr);
    g_tex_override = nullptr;
    (void)pbk;
    if (!nbs) { dlog("shadow: dprobe binding set fail errs=%u", errs); return; }
    DCmdKeep *kp = &g_ds.keeps[g_test_keep_idx];
    kp->sets[0] = nbs; kp->rbs.bindingSets = kp->sets;
    kp->vp.x = 0; kp->vp.y = 600; kp->vp.width = 800; kp->vp.height = -600;
    kp->scr.origin.x = 0; kp->scr.origin.y = 0; kp->scr.size.width = 800; kp->scr.size.height = 600;
    MlnGraphicsObjectGroupDescriptor ogd{};
    ogd.program = g_test_pipe->prog;
    ogd.resourceSet = &kp->rsd;
    ogd.commandCount = 1;
    ogd.commands = &kp->ccd;
    MlnObjectGroup og = g_api.CreateGraphicsObjectGroup(g_ds.ctx.dev, &ogd);
    if (!og) { dlog("shadow: dprobe OG fail"); return; }
    s->ogs[s->nogs++] = og;
    s->has_draw = 1;
    g_ds.sc_open = 1;
    ds_scope_submit();
    dlog("shadow: dprobe submitted mode=%d scope_ok=%u sub_fail=%u", g_dprobe_mode, g_ds.stat_scopes_sub, g_ds.stat_sub_fail);
}

// b525: colour-attachment keys used by the captured frame's scopes (recorded in ds_begin_render) -> targeted dump
// b527: P0-1 — peek dumps get a tag prefix so the end-of-frame dump (same rt index names) does not overwrite them
static char g_ds_dump_tag[24];
// b550: preview conversion helpers so HDR formats (B10G11R11, RGBA16F, R32F, R16F) dump as viewable PPMs
// (tonemap x/(1+x) + gamma 1/2.2).
static unsigned char ds_dump_tm8(float v) {
    if (!(v > 0.0f)) return 0;
    if (v > 64.0f) v = 64.0f;
    float x = v / (1.0f + v);
    x = powf(x, 1.0f / 2.2f);
    int q = (int)(x * 255.0f + 0.5f);
    return (unsigned char)(q < 0 ? 0 : q > 255 ? 255 : q);
}
static float ds_dump_hf(uint16_t h) {
    uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    float v;
    if (e == 0) v = (float)m / 1024.0f * (1.0f / 16384.0f);
    else if (e == 31) v = 0.0f;
    else v = (1.0f + (float)m / 1024.0f) * ldexpf(1.0f, (int)e - 15);
    return s ? -v : v;
}
static float ds_dump_u11(uint32_t v) {
    uint32_t e = (v >> 6) & 0x1Fu, m = v & 0x3Fu;
    if (e == 0) return (float)m / 64.0f * (1.0f / 16384.0f);
    return (1.0f + (float)m / 64.0f) * ldexpf(1.0f, (int)e - 15);
}
static float ds_dump_u10(uint32_t v) {
    uint32_t e = (v >> 5) & 0x1Fu, m = v & 0x1Fu;
    if (e == 0) return (float)m / 32.0f * (1.0f / 16384.0f);
    return (1.0f + (float)m / 32.0f) * ldexpf(1.0f, (int)e - 15);
}
// b552: dump depth images at peek time (LARECOMP_MLN_DIRECT_PEEK_DEPTH=1): raw float32 dump + stats
static void ds_dump_depth_img(DImg *im) {
    D *d = &g_ds.ctx;
    if (!im || !im->img || !im->w || !im->h) return;
    uint64_t bytes = (uint64_t)im->w * im->h * 4;
    if (bytes > (64u << 20)) return;
    MlnBufferDescriptor bd{};
    bd.size = bytes;
    bd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
    MlnResource rb = g_api.CreateBufferResource(d->dev, &bd);
    if (!rb) return;
    MlnDeviceMemory rbm = alloc_resource_mem(d, rb, true, nullptr);
    void *rbmap = nullptr;
    if (!rbm) { g_api.DestroyResource(d->dev, rb); return; }
    MlnMemoryMapDescriptor mm{};
    mm.memory = rbm; mm.offset = 0; mm.size = bytes;
    if (g_api.MapMemory(d->dev, &mm, &rbmap) != MLN_STATUS_SUCCESS || !rbmap) {
        g_api.DestroyResource(d->dev, rb); g_api.FreeMemory(d->dev, rbm); return;
    }
    memset(rbmap, 0, bytes);
    MlnImageAspectFlags asp = MLN_IMAGE_ASPECT_DEPTH_BIT;
    if (im->fmt == MLN_FORMAT_D32_SFLOAT_S8_UINT || im->fmt == MLN_FORMAT_D24_UNORM_S8_UINT)
        asp |= MLN_IMAGE_ASPECT_STENCIL_BIT;
    for (int pass = 0; pass < 2; pass++) {
        MlnImageMemoryBarrier imb{};
        imb.srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.subresourceRange.aspectMask = asp;
        imb.subresourceRange.levelCount = 1;
        imb.subresourceRange.layerCount = 1;
        imb.imageResource = im->img;
        if (pass == 0) {
            imb.srcAccessMask = MLN_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            imb.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
            imb.oldLayout = MLN_IMAGE_LAYOUT_GENERAL;
            imb.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        } else {
            imb.srcAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
            imb.dstAccessMask = MLN_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            imb.oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            imb.newLayout = MLN_IMAGE_LAYOUT_GENERAL;
        }
        MlnBarrierObjectGroupDescriptor bogd{};
        bogd.imageMemoryBarrierCount = 1; bogd.imageMemoryBarriers = &imb;
        MlnObjectGroup bog = g_api.CreateBarrierObjectGroup(d->dev, &bogd);
        if (!bog) continue;
        g_ds.pass_id++;
        if (pass == 0) {
            MlnBufferImageCopyRegion reg{};
            reg.bufferRowLength = im->w;
            reg.bufferImageHeight = im->h;
            reg.imageSubresource.aspectMask = asp;
            reg.imageSubresource.layerCount = 1;
            reg.imageSize.width = im->w; reg.imageSize.height = im->h; reg.imageSize.depth = 1;
            MlnCopyImageToBufferDescriptor cib{};
            cib.srcImageResource = im->img; cib.dstBufferResource = rb; cib.regionCount = 1; cib.regions = &reg;
            MlnTransferCommandDescriptor tc{};
            tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER; tc.data.copyImageToBufferDesc = &cib;
            MlnTransferObjectGroupDescriptor tod{};
            tod.commandCount = 1; tod.commands = &tc;
            MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
            if (tog) {
                MlnObjectGroup ogs[2] = {bog, tog};
                submit_objects(d, ogs, 2, true, g_ds.pass_id);
                g_api.DestroyObjectGroup(d->dev, tog);
            }
        } else {
            MlnObjectGroup o2[1] = {bog};
            submit_objects(d, o2, 1, true, g_ds.pass_id);
        }
        g_api.DestroyObjectGroup(d->dev, bog);
    }
    const float *f = (const float *)rbmap;
    uint32_t np = im->w * im->h;
    float mn = 1e30f, mx = -1e30f; double sum = 0; uint32_t nz = 0, none = 0, nlt = 0, nsamp = 0;
    for (uint32_t i = 0; i < np; i += 7) {
        float v = f[i];
        if (!(v == v)) v = -1.0f;
        if (v < mn) mn = v; if (v > mx) mx = v; sum += v; nsamp++;
        if (v == 0.0f) nz++; if (v == 1.0f) none++; if (v < 0.5f) nlt++;
    }
    const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
    if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
    char path[512];
    snprintf(path, sizeof path, "%s/mln_direct_%s_D%d_depth_%ux%u_f%d.bin", dir, g_ds_dump_tag[0] ? g_ds_dump_tag : "x",
             (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt);
    FILE *fo = fopen(path, "wb");
    if (fo) { fwrite(f, 4, np, fo); fclose(fo); }
    dlog("shadow: depthdump D%d %ux%u fmt=%d min=%.5f max=%.5f mean=%.5f zero=%.3f one=%.3f lt05=%.3f path=%s",
         (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, (double)mn, (double)mx, (double)sum / (double)(nsamp ? nsamp : 1),
         (double)nz / (double)(nsamp ? nsamp : 1), (double)none / (double)(nsamp ? nsamp : 1),
         (double)nlt / (double)(nsamp ? nsamp : 1), path);
    if (g_api.UnmapMemory) { MlnMemoryUnmapDescriptor um{}; um.memory = rbm; g_api.UnmapMemory(d->dev, &um); }
    g_api.DestroyResource(d->dev, rb);
    g_api.FreeMemory(d->dev, rbm);
}

// b576: dump a 16-bit single-channel colour RT (R16_UNORM) to disk + stats (terrain heightmap array diagnostics)
static void ds_dump_color_u16_img(DImg *im) {
    D *d = &g_ds.ctx;
    if (!im || !im->img || !im->w || !im->h) return;
    if (im->fmt != MLN_FORMAT_R16_UNORM) return;
    uint64_t bytes = (uint64_t)im->w * im->h * 2;
    if (bytes > (64u << 20)) return;
    MlnBufferDescriptor bd{};
    bd.size = bytes;
    bd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
    MlnResource rb = g_api.CreateBufferResource(d->dev, &bd);
    if (!rb) return;
    MlnDeviceMemory rbm = alloc_resource_mem(d, rb, true, nullptr);
    void *rbmap = nullptr;
    if (!rbm) { g_api.DestroyResource(d->dev, rb); return; }
    MlnMemoryMapDescriptor mm{};
    mm.memory = rbm; mm.offset = 0; mm.size = bytes;
    if (g_api.MapMemory(d->dev, &mm, &rbmap) != MLN_STATUS_SUCCESS || !rbmap) {
        g_api.DestroyResource(d->dev, rb); g_api.FreeMemory(d->dev, rbm); return;
    }
    memset(rbmap, 0, bytes);
    for (int pass = 0; pass < 2; pass++) {
        MlnImageMemoryBarrier imb{};
        imb.srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        imb.subresourceRange.levelCount = 1;
        imb.subresourceRange.layerCount = 1;
        imb.imageResource = im->img;
        if (pass == 0) {
            imb.srcAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            imb.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
            imb.oldLayout = MLN_IMAGE_LAYOUT_GENERAL;
            imb.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        } else {
            imb.srcAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
            imb.dstAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | MLN_ACCESS_SHADER_READ_BIT;
            imb.oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            imb.newLayout = MLN_IMAGE_LAYOUT_GENERAL;
        }
        MlnBarrierObjectGroupDescriptor bogd{};
        bogd.imageMemoryBarrierCount = 1; bogd.imageMemoryBarriers = &imb;
        MlnObjectGroup bog = g_api.CreateBarrierObjectGroup(d->dev, &bogd);
        if (!bog) continue;
        g_ds.pass_id++;
        if (pass == 0) {
            MlnBufferImageCopyRegion reg{};
            reg.bufferRowLength = im->w;
            reg.bufferImageHeight = im->h;
            reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
            reg.imageSubresource.layerCount = 1;
            reg.imageSize.width = im->w; reg.imageSize.height = im->h; reg.imageSize.depth = 1;
            MlnCopyImageToBufferDescriptor cib{};
            cib.srcImageResource = im->img; cib.dstBufferResource = rb; cib.regionCount = 1; cib.regions = &reg;
            MlnTransferCommandDescriptor tc{};
            tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER; tc.data.copyImageToBufferDesc = &cib;
            MlnTransferObjectGroupDescriptor tod{};
            tod.commandCount = 1; tod.commands = &tc;
            MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
            if (tog) {
                MlnObjectGroup ogs[2] = {bog, tog};
                submit_objects(d, ogs, 2, true, g_ds.pass_id);
                g_api.DestroyObjectGroup(d->dev, tog);
            }
        } else {
            MlnObjectGroup o2[1] = {bog};
            submit_objects(d, o2, 1, true, g_ds.pass_id);
        }
        g_api.DestroyObjectGroup(d->dev, bog);
    }
    const uint16_t *u = (const uint16_t *)rbmap;
    uint32_t np = im->w * im->h;
    uint32_t mn = 0xffffu, mx = 0; double sum = 0; uint32_t nf = 0, nz = 0, nsamp = 0;
    for (uint32_t i = 0; i < np; i += 3) {
        uint32_t v = u[i];
        if (v < mn) mn = v; if (v > mx) mx = v; sum += (double)v; nsamp++;
        if (v == 0xffffu) nf++; if (v == 0) nz++;
    }
    const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
    if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
    char path[512];
    snprintf(path, sizeof path, "%s/mln_direct_dk_tex_D%d_%ux%u_f%d_lv%u.bin", dir, (int)(im - g_ds.imgs), im->w, im->h, (int)im->fmt, im->levels);
    FILE *fo = fopen(path, "wb");
    if (fo) { fwrite(u, 2, np, fo); fclose(fo); }
    dlog("shadow: texdump D%d key=%p %ux%u fmt=%d lv=%u data=%llx imgsz=%llu min=%u max=%u mean=%.1f ffff=%.3f zero=%.3f path=%s",
         (int)(im - g_ds.imgs), im->key, im->w, im->h, (int)im->fmt, im->levels, (unsigned long long)im->data_addr,
         (unsigned long long)im->data_size, mn, mx, sum / (double)(nsamp ? nsamp : 1),
         (double)nf / (double)(nsamp ? nsamp : 1), (double)nz / (double)(nsamp ? nsamp : 1), path);
    if (g_api.UnmapMemory) { MlnMemoryUnmapDescriptor um{}; um.memory = rbm; g_api.UnmapMemory(d->dev, &um); }
    g_api.DestroyResource(d->dev, rb);
    g_api.FreeMemory(d->dev, rbm);
}

// b718: bytes per pixel of a colour format for CPU readback buffers.  Until now the peek-dump readback allocated
// w*h*4 regardless of format, so an 8-Bpp candidate (RGBA16F etc.) made the PPM loop read past the mapping -> SIGSEGV
// right after the peek trigger.  Keep this in sync with the `ps` switch in ds_readback_top().
static uint32_t ds_fmt_bpp(MlnFormat fmt) {
    if (fmt == MLN_FORMAT_R16G16B16A16_SFLOAT || fmt == MLN_FORMAT_R16G16B16A16_UNORM) return 8;
    if (fmt == MLN_FORMAT_R16_SFLOAT || fmt == MLN_FORMAT_R16_UNORM || fmt == MLN_FORMAT_R8G8_UNORM) return 2;
    if (fmt == MLN_FORMAT_R32G32B32A32_SFLOAT) return 16;
    if (fmt == MLN_FORMAT_R8_UNORM) return 1;
    return 4;
}

// b592: raw-dump every mip level (baseMipLevel=lv copy) of a multi-mip RT for PEEK_MIP diagnosis
static void ds_dump_mip_levels(DImg *im) {
    D *d = &g_ds.ctx;
    // b707: also dump every layer for small multi-layer (cubemap) chains so cube mips can be inspected
    uint32_t nly = (im->layers > 1) ? (im->layers > 6 ? 6 : im->layers) : 1;
    for (uint32_t ly = 0; ly < nly; ly++)
    for (uint32_t lv = 0; lv < im->levels && lv < DS_IMG_MAX_LEVELS; lv++) {
        uint32_t wl = ds_level_extent(im->w, lv), hl = ds_level_extent(im->h, lv);
        uint64_t bytes = (uint64_t)wl * hl * ds_fmt_bpp(im->fmt);  // b718: was *4
        MlnBufferDescriptor bd{};
        bd.size = bytes; bd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
        MlnResource rb = g_api.CreateBufferResource(d->dev, &bd);
        if (!rb) break;
        MlnDeviceMemory rbm = alloc_resource_mem(d, rb, true, nullptr);
        void *rbmap = nullptr;
        MlnMemoryMapDescriptor mm{};
        if (rbm) { mm.memory = rbm; mm.offset = 0; mm.size = bytes; }
        if (!rbm || g_api.MapMemory(d->dev, &mm, &rbmap) != MLN_STATUS_SUCCESS || !rbmap) {
            if (rbm) g_api.FreeMemory(d->dev, rbm);
            g_api.DestroyResource(d->dev, rb);
            continue;
        }
        memset(rbmap, 0, bytes);
        flush_mem(d, rbm, 0, bytes);
        MlnImageMemoryBarrier imb{};
        imb.srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.srcAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        imb.dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
        imb.oldLayout = MLN_IMAGE_LAYOUT_GENERAL;
        imb.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        imb.imageResource = im->img;
        imb.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        imb.subresourceRange.baseMipLevel = lv;
        imb.subresourceRange.levelCount = 1;
        imb.subresourceRange.baseArrayLayer = ly;
        imb.subresourceRange.layerCount = 1;
        MlnBarrierObjectGroupDescriptor bogd{};
        bogd.imageMemoryBarrierCount = 1; bogd.imageMemoryBarriers = &imb;
        MlnObjectGroup bog = g_api.CreateBarrierObjectGroup(d->dev, &bogd);
        MlnBufferImageCopyRegion reg{};
        reg.bufferRowLength = wl;
        reg.bufferImageHeight = hl;
        reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.mipLevel = lv;
        reg.imageSubresource.baseArrayLayer = ly;
        reg.imageSubresource.layerCount = 1;
        reg.imageSize.width = wl; reg.imageSize.height = hl; reg.imageSize.depth = 1;
        MlnCopyImageToBufferDescriptor cib{};
        cib.srcImageResource = im->img; cib.dstBufferResource = rb; cib.regionCount = 1; cib.regions = &reg;
        MlnTransferCommandDescriptor tc{};
        tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER; tc.data.copyImageToBufferDesc = &cib;
        MlnTransferObjectGroupDescriptor tod{};
        tod.commandCount = 1; tod.commands = &tc;
        MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
        if (bog && tog) {
            MlnObjectGroup ogs[2] = {bog, tog};
            g_ds.pass_id++;
            submit_objects(d, ogs, 2, true, g_ds.pass_id);
        }
        if (tog) g_api.DestroyObjectGroup(d->dev, tog);
        if (bog) g_api.DestroyObjectGroup(d->dev, bog);
        {
            MlnImageMemoryBarrier rb2 = imb;
            rb2.oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            rb2.newLayout = MLN_IMAGE_LAYOUT_GENERAL;
            rb2.srcAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
            rb2.dstAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            MlnBarrierObjectGroupDescriptor bogd2{};
            bogd2.imageMemoryBarrierCount = 1; bogd2.imageMemoryBarriers = &rb2;
            MlnObjectGroup bog2 = g_api.CreateBarrierObjectGroup(d->dev, &bogd2);
            if (bog2) {
                MlnObjectGroup o2[1] = {bog2};
                g_ds.pass_id++;
                submit_objects(d, o2, 1, true, g_ds.pass_id);
                g_api.DestroyObjectGroup(d->dev, bog2);
            }
        }
        const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
        if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
        char path[512];
        snprintf(path, sizeof path, "%s/mln_direct_%s_D%d_lv%u_ly%u_%ux%u_f%u.bin", dir, g_ds_dump_tag, (int)(im - g_ds.imgs), lv, ly, wl, hl, (unsigned)im->fmt);
        FILE *fo = fopen(path, "wb");
        if (fo) { fwrite(rbmap, 1, (size_t)bytes, fo); fclose(fo); }
        double sm = 0; float mx = 0; uint32_t nz = 0;
        if (im->fmt == MLN_FORMAT_B10G11R11_UFLOAT_PACK32) {
            const uint32_t *u = (const uint32_t *)rbmap;
            for (uint32_t i = 0; i < wl * hl; i++) {
                float r = ds_dump_u11(u[i] & 0x7FF), g2 = ds_dump_u11((u[i] >> 11) & 0x7FF), b2 = ds_dump_u10((u[i] >> 22) & 0x3FF);
                float m = r > g2 ? (r > b2 ? r : b2) : (g2 > b2 ? g2 : b2);
                if (!(m == 0.0f)) nz++;
                if (m > mx) mx = m;
                if (m == m && m < 1e6f) sm += m;
            }
        }
        dlog("shadow: mipdump D%d lv=%u ly=%u %ux%u nz=%u/%u max=%g mean=%g path=%s", (int)(im - g_ds.imgs), lv, ly, wl, hl, nz, wl * hl, mx,
             sm / (double)(wl * hl ? wl * hl : 1), path);
        if (g_api.UnmapMemory) { MlnMemoryUnmapDescriptor um{}; um.memory = rbm; g_api.UnmapMemory(d->dev, &um); }
        g_api.DestroyResource(d->dev, rb);
        g_api.FreeMemory(d->dev, rbm);
    }
}

static void ds_readback_top(void) {
    D *d = &g_ds.ctx;
    if (!g_ds.ctx_ok) return;
    if (g_dprobe_mode == -2) { const char *e = getenv("LARECOMP_MLN_DIRECT_DPROBE"); g_dprobe_mode = (e && *e) ? atoi(e) : 0; }
    if (g_dprobe_mode > 0) ds_dprobe_run();
    if (g_ds_dump_tag[0]) {  // b552: optional depth-image dumps at peek scopes
        static int pd = -1;
        if (pd < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_PEEK_DEPTH"); pd = (e && *e && atoi(e)) ? 1 : 0; }
        if (pd) {
            for (uint32_t i = 0; i < g_ds.nimgs; i++) {
                DImg *im = &g_ds.imgs[i];
                if (!im->is_depth || !im->is_rt || !im->img) continue;
                if (!((im->w == 800 && im->h == 450) || (im->w == 1600 && im->h == 900))) continue;
                ds_dump_depth_img(im);
            }
        }
        static int dtx = -1;
        if (dtx < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_DUMP_TEX"); dtx = (e && *e && atoi(e)) ? 1 : 0; }
        if (dtx) {  // b576: dump R16_UNORM colour RTs (terrain heightmap arrays) at the peek point
            for (uint32_t i = 0; i < g_ds.nimgs; i++) {
                DImg *im = &g_ds.imgs[i];
                if (!im->is_rt || im->is_depth || !im->img || !im->view) continue;
                if (im->fmt != MLN_FORMAT_R16_UNORM || im->w < 64 || im->h < 64) continue;
                ds_dump_color_u16_img(im);
            }
        }
        static int pmip = -1;
        if (pmip < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_PEEK_MIP"); pmip = (e && *e && atoi(e)) ? 1 : 0; }
        if (pmip) {
            static int mdone;
            if (!mdone) {
                mdone = 1;
                for (uint32_t i = 0; i < g_ds.nimgs; i++) {
                    DImg *im = &g_ds.imgs[i];
                    if (!im->is_rt || im->is_depth || !im->img || im->levels < 2) continue;
                    if (!(im->w == 64 && im->h == 64 && im->layers >= 6)) {  // b707: include 64x64 cubemap chains
                        if (im->w < 256 || im->w > 512 || im->h < 128 || im->h > 512) continue;
                    }
                    ds_dump_mip_levels(im);
                }
            }
        }
    }
    // b525: dump the colour attachments actually used by the captured frame's scopes when we have them;
    // otherwise fall back to the largest colour RTs (all history), dump up to 16
    int picks[64];
    uint64_t areas[64];
    int npick = 0;
    int from_cap = 0;
    for (int i = 0; i < 64; i++) { picks[i] = -1; areas[i] = 0; }
    // b551: tagged (peek) dumps can be restricted to a "WxH:fmt,..." list (LARECOMP_MLN_DIRECT_PEEK_FILTER) so a
    // scope-by-scope peek run only writes the few interesting targets (e.g. "1600x900:122,800x450:122").
    int filt = 0;
    if (g_ds_dump_tag[0]) {
        static char fbuf[160]; static int finit;
        if (!finit) { finit = 1; const char *e = getenv("LARECOMP_MLN_DIRECT_PEEK_FILTER"); if (e && *e) snprintf(fbuf, sizeof fbuf, "%s", e); }
        if (fbuf[0]) {
            filt = 1;
            const char *q = fbuf;
            while (*q && npick < 64) {
                unsigned fw = 0, fh = 0, ff = 0;
                if (sscanf(q, "%ux%u:%u", &fw, &fh, &ff) != 3) break;
                for (uint32_t i = 0; i < g_ds.nimgs && npick < 64; i++) {
                    DImg *im = &g_ds.imgs[i];
                    if (im->is_depth || !im->is_rt || !im->img || im->w != fw || im->h != fh || (uint32_t)im->fmt != ff) continue;
                    picks[npick] = (int)i; areas[npick] = (uint64_t)im->w * im->h; npick++;
                }
                q = strchr(q, ',');
                if (!q) break;
                q++;
            }
            from_cap = npick > 0;
        }
    }
    if (filt && !npick) return;
    if (!filt && g_cap_rt_n) {
        for (uint32_t i = 0; i < g_cap_rt_n && npick < 64; i++) {
            DImg *im = ds_find_img(g_cap_rt_keys[i]);
            if (!im || im->is_depth || !im->is_rt) continue;
            picks[npick] = (int)(im - g_ds.imgs);
            areas[npick] = (uint64_t)im->w * im->h;
            npick++;
        }
        from_cap = npick > 0;
    }
    if (!from_cap) {
        for (uint32_t i = 0; i < g_ds.nimgs; i++) {
            DImg *im = &g_ds.imgs[i];
            if (im->is_depth || !im->is_rt) continue;
            uint64_t a = (uint64_t)im->w * im->h;
            if (a < 64u * 64u) continue;
            for (int p2 = 0; p2 < 64; p2++) {
                if (a > areas[p2]) {
                    for (int q = 63; q > p2; q--) { areas[q] = areas[q - 1]; picks[q] = picks[q - 1]; }
                    areas[p2] = a; picks[p2] = (int)i;
                    if (npick < 64) npick++;
                    break;
                }
            }
        }
    }
    for (int p = 0; p < npick && p < 64; p++) {
        static int only_top = -2;
        if (only_top == -2) { const char *e = getenv("LARECOMP_MLN_DIRECT_PEEKONLYTOP"); only_top = (e && *e) ? atoi(e) : 0; }
        if (only_top && p >= 1) break;
        if (picks[p] < 0) continue;
        DImg *im = &g_ds.imgs[picks[p]];
        if (!from_cap && im->dumped) continue;
        uint32_t ps = ds_fmt_bpp(im->fmt);  // b718: was hard-coded 4 -> OOB read on 8/16-Bpp formats
        uint64_t bytes = (uint64_t)im->w * im->h * ps;
        if (bytes > (64u << 20)) continue;
        MlnResourceView v = im->view;
        // b693: with LARECOMP_MLN_DIRECT_DUMP_LAYERS=1 also dump array layers 1.. of multi-layer RTs
        // (D194 = 2-layer lighting target: layer0 was seen all-zero on geometry, layer1 never inspected).
        static int dump_layers = -1;
        if (dump_layers < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_DUMP_LAYERS"); dump_layers = (e && *e && atoi(e)) ? 1 : 0; }
        int nly = 1;
        if (dump_layers && im->layers > 1) { nly = (int)im->layers; if (nly > 4) nly = 4; }
        for (int dly = 0; dly < nly; dly++) {
        uint32_t base_ly = (uint32_t)dly;
        char lysfx[16]; lysfx[0] = 0; if (nly > 1) snprintf(lysfx, sizeof lysfx, "_ly%d", dly);
        MlnResource rb = nullptr; MlnDeviceMemory rbm = nullptr; void *rbmap = nullptr;
        MlnBufferDescriptor bd{};
        bd.size = bytes;
        bd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
        rb = g_api.CreateBufferResource(d->dev, &bd);
        if (!rb) continue;
        rbm = alloc_resource_mem(d, rb, true, nullptr);
        if (!rbm) { g_api.DestroyResource(d->dev, rb); continue; }
        MlnMemoryMapDescriptor mm{};
        mm.memory = rbm; mm.offset = 0; mm.size = bytes;
        if (g_api.MapMemory(d->dev, &mm, &rbmap) != MLN_STATUS_SUCCESS || !rbmap) {
            g_api.DestroyResource(d->dev, rb); g_api.FreeMemory(d->dev, rbm); continue;
        }
        memset(rbmap, 0, bytes);
        flush_mem(d, rbm, 0, bytes);
        // barrier image: COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL; if never rendered? still valid
        MlnImageMemoryBarrier imb{};
        imb.srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.srcAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        imb.dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
        imb.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
        imb.oldLayout = MLN_IMAGE_LAYOUT_GENERAL;
        imb.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        imb.imageResource = im->img;
        imb.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        imb.subresourceRange.levelCount = 1;
        imb.subresourceRange.layerCount = 1;
        MlnBarrierObjectGroupDescriptor bogd{};
        bogd.imageMemoryBarrierCount = 1; bogd.imageMemoryBarriers = &imb;
        MlnObjectGroup bog = g_api.CreateBarrierObjectGroup(d->dev, &bogd);
        MlnBufferImageCopyRegion reg{};
        reg.bufferRowLength = im->w;
        reg.bufferImageHeight = im->h;
        reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
        reg.imageSubresource.baseArrayLayer = base_ly;
        reg.imageSubresource.layerCount = 1;
        reg.imageSize.width = im->w; reg.imageSize.height = im->h; reg.imageSize.depth = 1;
        MlnCopyImageToBufferDescriptor cib{};
        cib.srcImageResource = im->img; cib.dstBufferResource = rb; cib.regionCount = 1; cib.regions = &reg;
        MlnTransferCommandDescriptor tc{};
        tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER; tc.data.copyImageToBufferDesc = &cib;
        MlnTransferObjectGroupDescriptor tod{};
        tod.commandCount = 1; tod.commands = &tc;
        MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &tod);
        if (bog && tog) {
            MlnObjectGroup ogs[2] = {bog, tog};
            g_ds.pass_id++;
            submit_objects(d, ogs, 2, true, g_ds.pass_id);
        }
        if (tog) g_api.DestroyObjectGroup(d->dev, tog);
        if (bog) g_api.DestroyObjectGroup(d->dev, bog);
        // restore the image layout to GENERAL so later shadow scopes can keep rendering into it
        {
            MlnImageMemoryBarrier rb2 = imb;
            rb2.oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            rb2.newLayout = MLN_IMAGE_LAYOUT_GENERAL;
            rb2.srcAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
            rb2.dstAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            MlnBarrierObjectGroupDescriptor bogd2{};
            bogd2.imageMemoryBarrierCount = 1; bogd2.imageMemoryBarriers = &rb2;
            MlnObjectGroup bog2 = g_api.CreateBarrierObjectGroup(d->dev, &bogd2);
            if (bog2) {
                MlnObjectGroup o2[1] = {bog2};
                g_ds.pass_id++;
                submit_objects(d, o2, 1, true, g_ds.pass_id);
                g_api.DestroyObjectGroup(d->dev, bog2);
            }
        }
        // write PPM (convert common formats to 8-bit RGB)
        const unsigned char *px = (const unsigned char *)rbmap;
        const char *dir = getenv("LARECOMP_MLN_DIRECT_DUMP_DIR");
        if (!dir || !*dir) dir = "/data/storage/el2/base/haps/entry/files";
        char path[512];
        if (g_ds_dump_tag[0])
            snprintf(path, sizeof path, "%s/mln_direct_%s_rt%d%s_%dx%d_fmt%d.ppm", dir, g_ds_dump_tag, p, lysfx, im->w, im->h, (int)im->fmt);
        else
            snprintf(path, sizeof path, "%s/mln_direct_rt%d%s_%dx%d_fmt%d.ppm", dir, p, lysfx, im->w, im->h, (int)im->fmt);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", im->w, im->h);
            FILE *fa = nullptr;
            static int dump_alpha = -1;
            if (dump_alpha < 0) dump_alpha = getenv("LARECOMP_MLN_DIRECT_DUMP_ALPHA") ? 1 : 0;
            if (dump_alpha && (im->fmt == MLN_FORMAT_R8G8B8A8_UNORM || im->fmt == MLN_FORMAT_R8G8B8A8_SRGB)) {
                char apath[560];
                if (g_ds_dump_tag[0])
                    snprintf(apath, sizeof apath, "%s/mln_direct_%s_rt%d_%dx%d_alpha.pgm", dir, g_ds_dump_tag, p, im->w, im->h);
                else
                    snprintf(apath, sizeof apath, "%s/mln_direct_rt%d_%dx%d_alpha.pgm", dir, p, im->w, im->h);
                fa = fopen(apath, "wb");
                if (fa) fprintf(fa, "P5\n%u %u\n255\n", im->w, im->h);
            }
            uint32_t anz = 0, raw0 = 0, rawc = 0;
            uint64_t asum = 0;
            uint32_t npix = im->w * im->h;
            // b718: ps (= ds_fmt_bpp(im->fmt)) is computed with `bytes` above; the readback buffer matches it exactly.
            (void)0;
            for (uint32_t i = 0; i < npix; i++) {
                const unsigned char *q = px + (size_t)i * ps;
                unsigned char r = 0, g = 0, b = 0;
                uint32_t av = 0;
                if (im->fmt == MLN_FORMAT_R8G8B8A8_UNORM || im->fmt == MLN_FORMAT_R8G8B8A8_SRGB ||
                    im->fmt == MLN_FORMAT_B8G8R8A8_UNORM || im->fmt == MLN_FORMAT_B8G8R8A8_SRGB) {
                    av = q[3];
                } else if (im->fmt == MLN_FORMAT_A2B10G10R10_UNORM_PACK32) {
                    uint32_t v32; memcpy(&v32, q, 4);
                    av = ((v32 >> 30) & 3u) * 85u;
                }
                if (av) anz++;
                asum += av;
                if (i == 0 && im->fmt == MLN_FORMAT_A2B10G10R10_UNORM_PACK32) memcpy(&raw0, q, 4);
                if (i == npix / 2 && im->fmt == MLN_FORMAT_A2B10G10R10_UNORM_PACK32) memcpy(&rawc, q, 4);
                switch ((int)im->fmt) {
                    case MLN_FORMAT_R8G8B8A8_UNORM:
                    case MLN_FORMAT_R8G8B8A8_SRGB:
                        r = q[0]; g = q[1]; b = q[2]; break;
                    case MLN_FORMAT_B8G8R8A8_UNORM:
                    case MLN_FORMAT_B8G8R8A8_SRGB:
                        r = q[2]; g = q[1]; b = q[0]; break;
                    case MLN_FORMAT_A2B10G10R10_UNORM_PACK32: {
                        uint32_t v32; memcpy(&v32, q, 4);
                        r = (unsigned char)(((v32 >> 0) & 0x3ff) * 255 / 1023);
                        g = (unsigned char)(((v32 >> 10) & 0x3ff) * 255 / 1023);
                        b = (unsigned char)(((v32 >> 20) & 0x3ff) * 255 / 1023);
                        break;
                    }
                    case MLN_FORMAT_B10G11R11_UFLOAT_PACK32: {
                        uint32_t v32; memcpy(&v32, q, 4);
                        r = ds_dump_tm8(ds_dump_u11(v32 & 0x7FF));
                        g = ds_dump_tm8(ds_dump_u11((v32 >> 11) & 0x7FF));
                        b = ds_dump_tm8(ds_dump_u10((v32 >> 22) & 0x3FF));
                        break;
                    }
                    case MLN_FORMAT_R16G16B16A16_SFLOAT: {
                        uint16_t h16[4]; memcpy(h16, q, 8);
                        r = ds_dump_tm8(ds_dump_hf(h16[0]));
                        g = ds_dump_tm8(ds_dump_hf(h16[1]));
                        b = ds_dump_tm8(ds_dump_hf(h16[2]));
                        break;
                    }
                    case MLN_FORMAT_R16G16B16A16_UNORM: {
                        uint16_t h16[4]; memcpy(h16, q, 8);
                        r = (unsigned char)(h16[0] >> 8); g = (unsigned char)(h16[1] >> 8); b = (unsigned char)(h16[2] >> 8);
                        break;
                    }
                    case MLN_FORMAT_R16_SFLOAT: { uint16_t h1; memcpy(&h1, q, 2); r = g = b = ds_dump_tm8(ds_dump_hf(h1)); break; }
                    case MLN_FORMAT_R16_UNORM: { uint16_t h1; memcpy(&h1, q, 2); r = g = b = (unsigned char)(h1 >> 8); break; }
                    case MLN_FORMAT_R32_SFLOAT: { float f1; memcpy(&f1, q, 4); r = g = b = ds_dump_tm8(f1); break; }
                    case MLN_FORMAT_R8_UNORM: r = g = b = q[0]; break;
                    case MLN_FORMAT_R8G8_UNORM: r = q[0]; g = q[1]; b = 0; break;
                    case MLN_FORMAT_R32G32B32A32_SFLOAT: {
                        float f32[4]; memcpy(f32, q, 16);
                        r = ds_dump_tm8(f32[0]);
                        g = ds_dump_tm8(f32[1]);
                        b = ds_dump_tm8(f32[2]);
                        break;
                    }
                    default:
                        r = q[0]; g = q[1]; b = q[2]; break;
                }
                if (fa) fputc((int)av, fa);
                fputc(r, f); fputc(g, f); fputc(b, f);
            }
            fclose(f);
            if (fa) fclose(fa);
            im->dumped = 1;
            uint32_t nonblack = 0, hash = 2166136261u;
            const unsigned char *p8 = px;
            for (uint64_t i2 = 0; i2 < bytes; i2++) { if (p8[i2]) nonblack++; hash = (hash ^ p8[i2]) * 16777619u; }
            dlog("shadow: dump %s bytes=%llu nonblack=%u hash=%08x alpha_nz=%u/%u asum=%llu raw0=%08x rawc=%08x", path,
                 (unsigned long long)bytes, nonblack, hash, anz, npix, (unsigned long long)asum, raw0, rawc);
        }
        }  // dly
    }
}

static int ds_peekat_match(void) {
    if (g_peekat_n < 0) {
        g_peekat_n = 0;
        const char *e = getenv("LARECOMP_MLN_DIRECT_PEEKAT");
        if (e && *e) {
            const char *q = e;
            while (*q && g_peekat_n < 8) {
                char *end = nullptr;
                unsigned long v = strtoul(q, &end, 16);
                if (end && end != q) g_peekat_fs[g_peekat_n++] = (int)v;
                q = strchr(q, ',');
                if (!q) break;
                q++;
            }
        }
    }
    if (g_peekat_n <= 0) return -1;
    for (int i = 0; i < g_peekat_n; i++)
        for (uint32_t j = 0; j < g_scope_fsk_n; j++)
            if ((uint32_t)g_peekat_fs[i] == g_scope_fsk[j]) return i;
    return -1;
}

static void ds_peekat_clear_targets(DScope *sc) {
    uint32_t ncl = 0, nma = 0;
    for (uint32_t ci = 0; ci < sc->ncolor && ci < DD_MAX_COLOR; ci++) {
        void *key = sc->color[ci];
        if (!key) continue;
        DImg *im = ds_find_img(key);
        if (!im || im->is_depth || !im->img || !im->w || !im->h) continue;
        nma++;
        DScope save = g_ds.sc;
        DScope *s = &g_ds.sc;
        memset(s, 0, sizeof *s);
        s->ncolor = 1; s->color[0] = im->key; s->cf[0] = im->fmt; s->w = im->w; s->h = im->h;
        s->color_clear[0] = 1;
        s->clear_color[0][0] = 1.0f; s->clear_color[0][1] = 0.0f; s->clear_color[0][2] = 1.0f; s->clear_color[0][3] = 1.0f;
        int wb = g_ds_batch; g_ds_batch = 0;
        int ok = ds_clear_only_submit(s);
        g_ds_batch = wb;
        g_ds.sc = save;
        if (ok) ncl++;
    }
    dlog("shadow: peekat clear matched=%u cleared=%u", nma, ncl);
}

static void ds_peekat_maybe_dump(void) {
    if (g_peekat_pending < 0) return;
    int idx = g_peekat_pending; g_peekat_pending = -1;
    if (g_ds_batch && g_npasses) ds_frame_submit();
    dlog("shadow: peekat dump idx=%d", idx);
    for (uint32_t i = 0; i < g_ds.nimgs; i++) g_ds.imgs[i].dumped = 0;
    snprintf(g_ds_dump_tag, sizeof g_ds_dump_tag, "pa%d", idx);
    ds_readback_top();
    g_ds_dump_tag[0] = 0;
}

// b501 debug: LARECOMP_MLN_DIRECT_PEEKSCOPE=<lo>:<hi> dumps every RT after each submitted shadow scope in range
// b551: also accepts a comma list ("a,b,c") and flushes the batched pass list first, so the dump really reflects the
// state after that scope instead of the previous frame's content.
static int g_peekscope_lo = -2, g_peekscope_hi = -2;
static int g_peekscope_list[40], g_peekscope_n;
// b564: LARECOMP_MLN_DIRECT_PEEK_CLR="rel:WxH[:fmt],..." — at the peek firing for that rel, fill every matching
// colour RT with a magenta sentinel (via a synchronous clear pass) before dumping.  The following peek then shows
// exactly which pixels the next scope's draws actually wrote (write coverage, not just value changes).
// (b566: entries are comma separated — the driver_env parser splits on ' ' and ';' — and fmt 0 / omitted = any.)
static void ds_peek_clear_maybe(int sc_rel) {
    static char buf[256]; static int init;
    if (!init) { init = 1; const char *e = getenv("LARECOMP_MLN_DIRECT_PEEK_CLR"); if (e && *e) snprintf(buf, sizeof buf, "%s", e); }
    if (!buf[0]) return;
    const char *q = buf;
    while (*q) {
        int rel = 0; unsigned fw = 0, fh = 0, ff = 0;
        int n = sscanf(q, "%d:%ux%u:%u", &rel, &fw, &fh, &ff);
        if (n >= 3 && rel == sc_rel) {
            uint32_t ncl = 0, nma = 0;
            for (uint32_t i = 0; i < g_ds.nimgs; i++) {
                DImg *im = &g_ds.imgs[i];
                if (im->is_depth || !im->is_rt || !im->img) continue;
                if (im->w != fw || im->h != fh) continue;
                if (n >= 4 && ff && (uint32_t)im->fmt != ff) continue;
                nma++;
                DScope save = g_ds.sc;
                DScope *s = &g_ds.sc;
                memset(s, 0, sizeof *s);
                s->ncolor = 1; s->color[0] = im->key; s->cf[0] = im->fmt; s->w = fw; s->h = fh;
                s->color_clear[0] = 1;
                s->clear_color[0][0] = 1.0f; s->clear_color[0][1] = 0.0f; s->clear_color[0][2] = 1.0f; s->clear_color[0][3] = 1.0f;
                int wb = g_ds_batch; g_ds_batch = 0;
                int ok = ds_clear_only_submit(s);
                g_ds_batch = wb;
                g_ds.sc = save;
                if (ok) ncl++;
            }
            dlog("shadow: peekclr rel=%d %ux%u fmt=%d matched=%u cleared=%u", rel, fw, fh, (int)ff, nma, ncl);
        }
        q = strchr(q, ',');
        if (!q) break;
        q++;
    }
}
static void ds_peekscope_maybe(void) {
    if (!g_ds.active || !g_ds_capture_now) return;
    if (g_peekscope_lo == -2) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_PEEKSCOPE");
        g_peekscope_lo = -1; g_peekscope_hi = -1; g_peekscope_n = 0;
        if (e && *e) {
            if (strchr(e, ':')) { int a = 0, b = 0; if (sscanf(e, "%d:%d", &a, &b) >= 1) { if (b < a) b = a; g_peekscope_lo = a; g_peekscope_hi = b; } }
            else {
                const char *q = e;
                while (*q && g_peekscope_n < 40) {
                    int v = atoi(q);
                    if (v > 0) g_peekscope_list[g_peekscope_n++] = v;
                    q = strchr(q, ','); if (!q) break; q++;
                }
                if (g_peekscope_n) { g_peekscope_lo = 1; g_peekscope_hi = 0x7fffffff; }
            }
        }
    }
    if (g_peekscope_lo < 0) return;
    int sc = (int)g_ds.stat_scopes;
    int sc_rel = sc - (int)g_cap_scope_base;  // b551: 1-based scope index within the captured frame
    if (g_peekscope_n) { int hit = 0; for (int i = 0; i < g_peekscope_n; i++) if (g_peekscope_list[i] == sc_rel) { hit = 1; break; } if (!hit) return; }
    else if (sc_rel < g_peekscope_lo || sc_rel > g_peekscope_hi) return;
    if (g_ds_batch && g_npasses) ds_frame_submit();
    dlog("shadow: peekscope at scope=%d rel=%d", sc, sc_rel);
    ds_peek_clear_maybe(sc_rel);
    for (uint32_t i = 0; i < g_ds.nimgs; i++) g_ds.imgs[i].dumped = 0;
    snprintf(g_ds_dump_tag, sizeof g_ds_dump_tag, "sc%d", sc_rel);
    ds_readback_top();
    g_ds_dump_tag[0] = 0;
}

// ---- b541: direct present ----
// The presented window texture is a DImg in the direct renderer (key = the MLN texture pointer).  At present time
// (after mlnDirectShadowFrameEnd submitted + waited the frame) read it back with a persistent host-visible buffer
// and convert to RGBA8 for the Vulkan present bridge (device.c vk_mln_present_rgba).  One QueueSubmit (+wait) per
// present: barrier GENERAL->TRANSFER_SRC, copy image->buffer, barrier back to GENERAL, all in one transfer graph.
static unsigned char *g_dp_out;
static uint64_t g_dp_out_cap;
static uint32_t g_dp_ok, g_dp_fail;
static uint64_t g_dp_t_og, g_dp_t_oop, g_dp_t_conv, g_dp_t_n;  // b725: readback breakdown (create / submit+wait+destroy); conv now measured in g_cv_*
static uint64_t g_cv_ns, g_cv_n;  // b726: ds_convert_rgba time (ms per call in dpbrk conv)

// b599: linear -> sRGB encode for the direct present.  NVN renders the display image through an sRGB twin view
// (the HW encodes linear shader output when storing); our direct renderer only has the UNORM image, so the window
// texture holds linear-light bytes.  Feeding them raw to the present bridge (UNORM, no conversion) showed the
// tonemapped frame without any gamma encode: dark, crushed mid-tones, oversaturated green.  Encode on readback.
static int ds_present_gamma_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_PRESENT_GAMMA"); v = (e && *e && atoi(e) == 0) ? 0 : 1; }
    return v;
}
static unsigned char ds_srgb8(unsigned v, unsigned maxv) {
    float x = (float)v / (float)maxv;
    if (x <= 0.0f) return 0;
    if (x > 1.0f) x = 1.0f;
    float y = (x <= 0.0031308f) ? (12.92f * x) : (1.055f * powf(x, 1.0f / 2.4f) - 0.055f);
    int q = (int)(y * 255.0f + 0.5f);
    return (unsigned char)(q < 0 ? 0 : q > 255 ? 255 : q);
}

static int ds_present_readback(void *tex, const unsigned char **out_raw, uint32_t *out_w, uint32_t *out_h, int *out_kind) {
    if (!g_ds.ctx_ok || !tex) return 0;
    D *d = &g_ds.ctx;
    DImg *im = ds_find_img(tex);
    if (!im || im->is_depth || !im->is_rt || !im->img || !im->w || !im->h) {
        if (g_dp_fail < 4) dlog("present: no direct colour RT for window tex=%p (ok=%u fail=%u)", tex, g_dp_ok, g_dp_fail);
        g_dp_fail++;
        return 0;
    }
    const uint32_t w = im->w, h = im->h;
    const uint64_t bytes = (uint64_t)w * h * 4;
    static MlnResource rb;
    static MlnDeviceMemory rbm;
    static void *rbmap;
    static uint64_t rbytes;
    if (!rb || rbytes < bytes) {
        if (g_api.QueueWaitIdle && d->queue) g_api.QueueWaitIdle(d->queue);
        if (rb) {
            if (rbmap && g_api.UnmapMemory) {
                MlnMemoryUnmapDescriptor um{};
                um.memory = rbm;
                g_api.UnmapMemory(d->dev, &um);
            }
            g_api.DestroyResource(d->dev, rb);
            g_api.FreeMemory(d->dev, rbm);
            rb = nullptr; rbm = nullptr; rbmap = nullptr; rbytes = 0;
        }
        MlnBufferDescriptor bd{};
        bd.size = bytes;
        bd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
        rb = g_api.CreateBufferResource(d->dev, &bd);
        if (!rb) { g_dp_fail++; return 0; }
        rbm = alloc_resource_mem_cached(d, rb, nullptr);
        if (!rbm) { g_api.DestroyResource(d->dev, rb); rb = nullptr; g_dp_fail++; return 0; }
        MlnMemoryMapDescriptor mm{};
        mm.memory = rbm; mm.offset = 0; mm.size = bytes;
        if (g_api.MapMemory(d->dev, &mm, &rbmap) != MLN_STATUS_SUCCESS || !rbmap) {
            g_api.DestroyResource(d->dev, rb); g_api.FreeMemory(d->dev, rbm);
            rb = nullptr; rbm = nullptr; rbmap = nullptr; g_dp_fail++; return 0;
        }
        rbytes = bytes;
    }
    uint64_t dpT0 = ds_now_ns();  // b725: readback breakdown (og create / submit_objects(incl qs+wt) / destroy)
    MlnImageMemoryBarrier imb{};
    imb.srcStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
    imb.srcAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    imb.dstStageMask = MLN_PROGRAM_STAGE_ALL_COMMANDS_BIT;
    imb.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
    imb.oldLayout = MLN_IMAGE_LAYOUT_GENERAL;
    imb.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    imb.imageResource = im->img;
    imb.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    imb.subresourceRange.levelCount = 1;
    imb.subresourceRange.layerCount = 1;
    MlnImageMemoryBarrier imb2 = imb;
    imb2.srcAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
    imb2.dstAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    imb2.oldLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    imb2.newLayout = MLN_IMAGE_LAYOUT_GENERAL;
    MlnBarrierObjectGroupDescriptor b1d{};
    b1d.imageMemoryBarrierCount = 1; b1d.imageMemoryBarriers = &imb;
    MlnBarrierObjectGroupDescriptor b2d{};
    b2d.imageMemoryBarrierCount = 1; b2d.imageMemoryBarriers = &imb2;
    MlnObjectGroup b1 = g_api.CreateBarrierObjectGroup(d->dev, &b1d);
    MlnBufferImageCopyRegion reg{};
    reg.bufferRowLength = w; reg.bufferImageHeight = h;
    reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageSize.width = w; reg.imageSize.height = h; reg.imageSize.depth = 1;
    MlnCopyImageToBufferDescriptor cib{};
    cib.srcImageResource = im->img; cib.dstBufferResource = rb; cib.regionCount = 1; cib.regions = &reg;
    MlnTransferCommandDescriptor tc{};
    tc.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER; tc.data.copyImageToBufferDesc = &cib;
    MlnTransferObjectGroupDescriptor td{};
    td.commandCount = 1; td.commands = &tc;
    MlnObjectGroup tog = g_api.CreateTransferObjectGroup(d->dev, &td);
    MlnObjectGroup b2 = g_api.CreateBarrierObjectGroup(d->dev, &b2d);
    uint64_t dpT1 = ds_now_ns();
    int ok = 0;
    if (b1 && tog && b2) {
        MlnObjectGroup ogs[3] = {b1, tog, b2};
        g_ds.pass_id++;
        ok = submit_objects(d, ogs, 3, true, g_ds.pass_id);
    }
    uint64_t dpT2 = ds_now_ns();
    if (tog) g_api.DestroyObjectGroup(d->dev, tog);
    if (b1) g_api.DestroyObjectGroup(d->dev, b1);
    if (b2) g_api.DestroyObjectGroup(d->dev, b2);
    uint64_t dpT3 = ds_now_ns();
    if (!ok) {
        if (g_dp_fail < 4) dlog("present: readback submit failed %ux%u fmt=%d", w, h, (int)im->fmt);
        g_dp_fail++;
        return 0;
    }
    // b655: an image written through an sRGB twin view already holds gamma-encoded bytes (the HW did the encode on
    // store): encode on the CPU only when the pixels are still linear (plain UNORM target).
    const int pg_raw = ds_present_gamma_on();
    const int pg = (pg_raw && !im->srgb_rt) ? 1 : 0;
    if (g_api.InvalidateMappedMemoryRanges) {  // b726: cached (non-coherent) readback memory: pull the GPU's writes into the CPU cache
        MlnMappedMemoryRangeDescriptor ir{};
        ir.memory = rbm; ir.offset = 0; ir.size = bytes;
        g_api.InvalidateMappedMemoryRanges(d->dev, 1, &ir);
    }
    *out_raw = (const unsigned char *)rbmap; *out_w = w; *out_h = h; *out_kind = (int)im->fmt * 2 + pg;
    g_dp_ok++;
    g_dp_t_og += dpT1 - dpT0; g_dp_t_oop += dpT3 - dpT2; g_dp_t_n++;
    if (g_dp_ok == 1 || (g_dp_ok & 63) == 0)
        dlog("present: direct %ux%u fmt=%d pg=%d srgb_rt=%d ok=%u fail=%u", w, h, (int)im->fmt, pg, (int)im->srgb_rt, g_dp_ok, g_dp_fail);
    return 1;
}

// b726: RGBA8 conversion.  kind = fmt*2 + pg.  The A2B10G10R10 / pg=0 case (1080p title/save list) is vectorised with
// NEON: 4 pixels per iteration, out = (r*255 + ((r*255)>>10) + 1) >> 10 == r*255/1023 for r in [0,1023] (checked over
// the whole input domain), bit-identical to the scalar integer path.
static void ds_convert_rgba(int kind, const unsigned char *sp, unsigned char *op, uint32_t np) {
    const int pg = kind & 1;
    const int fmt = kind >> 1;
    switch (fmt) {
        case MLN_FORMAT_A2B10G10R10_UNORM_PACK32:
            if (!pg) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                uint32_t i = 0;
                const uint32x4_t m10 = vdupq_n_u32(1023u), c255 = vdupq_n_u32(255u), one = vdupq_n_u32(1u), ca = vdupq_n_u32(0xff000000u);
                for (; i + 4 <= np; i += 4) {
                    uint32x4_t v = vreinterpretq_u32_u8(vld1q_u8(sp + (size_t)i * 4));
                    uint32x4_t r = vmulq_u32(vandq_u32(v, m10), c255);
                    uint32x4_t g = vmulq_u32(vandq_u32(vshrq_n_u32(v, 10), m10), c255);
                    uint32x4_t b = vmulq_u32(vandq_u32(vshrq_n_u32(v, 20), m10), c255);
                    r = vshrq_n_u32(vaddq_u32(vaddq_u32(r, vshrq_n_u32(r, 10)), one), 10);
                    g = vshrq_n_u32(vaddq_u32(vaddq_u32(g, vshrq_n_u32(g, 10)), one), 10);
                    b = vshrq_n_u32(vaddq_u32(vaddq_u32(b, vshrq_n_u32(b, 10)), one), 10);
                    uint32x4_t px = vorrq_u32(vorrq_u32(r, vshlq_n_u32(g, 8)), vorrq_u32(vshlq_n_u32(b, 16), ca));
                    vst1q_u8(op + (size_t)i * 4, vreinterpretq_u8_u32(px));
                }
                for (; i < np; i++) {
                    uint32_t v32;
                    memcpy(&v32, sp + (size_t)i * 4, 4);
                    unsigned r = (v32 >> 0) & 0x3ff, g = (v32 >> 10) & 0x3ff, b = (v32 >> 20) & 0x3ff;
                    op[i * 4 + 0] = (unsigned char)(r * 255 / 1023);
                    op[i * 4 + 1] = (unsigned char)(g * 255 / 1023);
                    op[i * 4 + 2] = (unsigned char)(b * 255 / 1023);
                    op[i * 4 + 3] = 255;
                }
#else
                for (uint32_t i = 0; i < np; i++) {
                    uint32_t v32;
                    memcpy(&v32, sp + i * 4, 4);
                    unsigned r = (v32 >> 0) & 0x3ff, g = (v32 >> 10) & 0x3ff, b = (v32 >> 20) & 0x3ff;
                    op[i * 4 + 0] = (unsigned char)(r * 255 / 1023);
                    op[i * 4 + 1] = (unsigned char)(g * 255 / 1023);
                    op[i * 4 + 2] = (unsigned char)(b * 255 / 1023);
                    op[i * 4 + 3] = 255;
                }
#endif
            } else {
                for (uint32_t i = 0; i < np; i++) {
                    uint32_t v32;
                    memcpy(&v32, sp + i * 4, 4);
                    unsigned r = (v32 >> 0) & 0x3ff, g = (v32 >> 10) & 0x3ff, b = (v32 >> 20) & 0x3ff;
                    op[i * 4 + 0] = ds_srgb8(r, 1023); op[i * 4 + 1] = ds_srgb8(g, 1023); op[i * 4 + 2] = ds_srgb8(b, 1023);
                    op[i * 4 + 3] = 255;
                }
            }
            break;
        case MLN_FORMAT_B8G8R8A8_UNORM:
            for (uint32_t i = 0; i < np; i++) {
                if (pg) { op[i * 4 + 0] = ds_srgb8(sp[i * 4 + 2], 255); op[i * 4 + 1] = ds_srgb8(sp[i * 4 + 1], 255); op[i * 4 + 2] = ds_srgb8(sp[i * 4 + 0], 255); }
                else { op[i * 4 + 0] = sp[i * 4 + 2]; op[i * 4 + 1] = sp[i * 4 + 1]; op[i * 4 + 2] = sp[i * 4 + 0]; }
                op[i * 4 + 3] = 255;
            }
            break;
        case MLN_FORMAT_B8G8R8A8_SRGB:
            for (uint32_t i = 0; i < np; i++) {
                op[i * 4 + 0] = sp[i * 4 + 2]; op[i * 4 + 1] = sp[i * 4 + 1];
                op[i * 4 + 2] = sp[i * 4 + 0]; op[i * 4 + 3] = 255;
            }
            break;
        case MLN_FORMAT_R8G8B8A8_UNORM:
            if (!pg) {
                // b729: the 1080p title / save-list window RT is actually fmt 37 R8G8B8A8_UNORM (not A2B10G10R10):
                // this path was a byte-at-a-time scalar loop (7.5 ms/frame).  Vectorised: 4 pixels per NEON iteration,
                // RGB bytes untouched, alpha forced to 255 (same result as the scalar loop).
#if defined(__aarch64__) || defined(__ARM_NEON)
                uint32_t i = 0;
                const uint32x4_t ca = vdupq_n_u32(0xff000000u);
                for (; i + 16 <= np; i += 16) {
                    uint32x4_t v0 = vreinterpretq_u32_u8(vld1q_u8(sp + (size_t)i * 4));
                    uint32x4_t v1 = vreinterpretq_u32_u8(vld1q_u8(sp + (size_t)(i + 4) * 4));
                    uint32x4_t v2 = vreinterpretq_u32_u8(vld1q_u8(sp + (size_t)(i + 8) * 4));
                    uint32x4_t v3 = vreinterpretq_u32_u8(vld1q_u8(sp + (size_t)(i + 12) * 4));
                    vst1q_u8(op + (size_t)i * 4, vreinterpretq_u8_u32(vorrq_u32(v0, ca)));
                    vst1q_u8(op + (size_t)(i + 4) * 4, vreinterpretq_u8_u32(vorrq_u32(v1, ca)));
                    vst1q_u8(op + (size_t)(i + 8) * 4, vreinterpretq_u8_u32(vorrq_u32(v2, ca)));
                    vst1q_u8(op + (size_t)(i + 12) * 4, vreinterpretq_u8_u32(vorrq_u32(v3, ca)));
                }
                for (; i + 4 <= np; i += 4) {
                    uint32x4_t v = vreinterpretq_u32_u8(vld1q_u8(sp + (size_t)i * 4));
                    vst1q_u8(op + (size_t)i * 4, vreinterpretq_u8_u32(vorrq_u32(v, ca)));
                }
                for (; i < np; i++) { memcpy(op + (size_t)i * 4, sp + (size_t)i * 4, 4); op[i * 4 + 3] = 255; }
#else
                for (uint32_t i = 0; i < np; i++) {
                    op[i * 4 + 0] = sp[i * 4 + 0]; op[i * 4 + 1] = sp[i * 4 + 1]; op[i * 4 + 2] = sp[i * 4 + 2];
                    op[i * 4 + 3] = 255;
                }
#endif
            } else {
                for (uint32_t i = 0; i < np; i++) {
                    op[i * 4 + 0] = ds_srgb8(sp[i * 4 + 0], 255); op[i * 4 + 1] = ds_srgb8(sp[i * 4 + 1], 255); op[i * 4 + 2] = ds_srgb8(sp[i * 4 + 2], 255);
                    op[i * 4 + 3] = 255;
                }
            }
            break;
        case MLN_FORMAT_R8G8B8A8_SRGB:
            for (uint32_t i = 0; i < np; i++) {
                op[i * 4 + 0] = sp[i * 4 + 0]; op[i * 4 + 1] = sp[i * 4 + 1];
                op[i * 4 + 2] = sp[i * 4 + 2]; op[i * 4 + 3] = 255;
            }
            break;
        default:
            memcpy(op, sp, (size_t)np * 4);
            for (uint32_t i = 0; i < np; i++) op[i * 4 + 3] = 255;
            break;
    }
}

// legacy one-shot path (readback + convert into g_dp_out); the presenter uses readback + convert + VK staging instead
static int ds_present_texture(void *tex, const unsigned char **out_px, uint32_t *out_w, uint32_t *out_h) {
    const unsigned char *raw = nullptr;
    uint32_t w = 0, h = 0;
    int kind = 0;
    if (!ds_present_readback(tex, &raw, &w, &h, &kind)) return 0;
    const uint64_t bytes = (uint64_t)w * h * 4;
    if (g_dp_out_cap < bytes) {
        free(g_dp_out);
        g_dp_out = (unsigned char *)malloc((size_t)bytes);
        g_dp_out_cap = g_dp_out ? bytes : 0;
        if (!g_dp_out) { g_dp_fail++; return 0; }
    }
    uint64_t c0 = ds_now_ns();
    ds_convert_rgba(kind, raw, g_dp_out, w * h);
    g_cv_ns += ds_now_ns() - c0; g_cv_n++;
    *out_px = g_dp_out;
    *out_w = w;
    *out_h = h;
    return 1;
}

}  // namespace

extern "C" int mlnDirectPresentEnabled(void) {
    return (ds_present_env() && g_ds.enabled && g_ds.ctx_ok) ? 1 : 0;
}
extern "C" int mlnDirectPresentTexture(void *mln_texture, const unsigned char **rgba, uint32_t *w, uint32_t *h) {
    if (!mlnDirectPresentEnabled() || !rgba || !w || !h) return 0;
    return ds_present_texture(mln_texture, rgba, w, h);
}
// b726: two-step present for the fused path: readback leaves the raw pixels in the mapped readback buffer, the caller
// gets the target pointer from vk_mln_present_stage(w,h) and converts straight into it, then vk_mln_present_rgba_go.
extern "C" int mlnDirectPresentReadback(void *mln_texture, const unsigned char **raw, uint32_t *w, uint32_t *h, int *kind) {
    if (!mlnDirectPresentEnabled() || !raw || !w || !h || !kind) return 0;
    return ds_present_readback(mln_texture, raw, w, h, kind);
}
// b748: convert only the source rectangle (sx, sy, w, h) of the src_w-wide readback into a packed w x h RGBA8 buffer:
// the window crop the game asked for (nvnWindowSetCrop; BOTW handheld: 1280x720 layout in a 1920x1080 window texture), so
// the presenter fits that rectangle to the window instead of the whole canvas.
extern "C" void mlnDirectPresentConvert(int kind, const unsigned char *src, unsigned char *dst, uint32_t src_w,
                                        uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    uint64_t c0 = ds_now_ns();
    for (uint32_t y = 0; y < h; y++)
        ds_convert_rgba(kind, src + ((size_t)(sy + y) * src_w + sx) * 4, dst + (size_t)y * w * 4, w);
    g_cv_ns += ds_now_ns() - c0; g_cv_n++;
}
// b738: pipeline present.  Each submitted frame pushes one queue entry (its trailing copy pass wrote the previous
// present's window texture into its slot's readback buffer; whole-SG timeline seq orders that write).  The presenter
// pops the OLDEST entry only when a newer one is queued behind it (qn >= 2): the entry it takes was submitted a whole
// frame earlier, so its GPU work had a full frame to finish.  Returns 0 (caller falls back to synchronous readback)
// when the pipeline is off or fewer than two entries are queued (first frame, zero-pass frames).
extern "C" int mlnDirectPresentPipelined(void *mln_texture, const unsigned char **raw, uint32_t *w, uint32_t *h, int *kind) {
    if (!mlnDirectPresentEnabled() || !ds_pipe_on() || g_pip.qn < 2 || !raw || !w || !h || !kind) return 0;
    DPipQEnt e = g_pip.q[g_pip.qh];
    g_pip.qh = (g_pip.qh + 1) & 7;
    g_pip.qn--;
    DPipRb *r = &g_pip.rb[e.rbslot];
    if (!r->res || !r->map) { g_pip.stat_drop++; return 0; }
    uint64_t q0 = ds_now_ns();
    if (e.key != g_pip.present_tex) {
        // b741: the popped entry e (submitted in frame f-1) holds the copy of the texture frame f-1 rendered; the
        // present before this one must have asked for that same texture.  Any other state (a frame that rendered
        // nothing, a skipped copy) -> let the caller take the synchronous readback of the current texture.
        if (g_pip.stat_drop < 8)
            dlog("shadow: pipe present key %p vs prev arg %p seq=%llu rbslot=%u -> sync fallback", e.key, g_pip.present_tex,
                 (unsigned long long)e.seq, e.rbslot);
        g_pip.stat_drop++;
        return 0;
    }
    ds_pip_wait_seq(e.seq, 1);
    uint64_t q1 = ds_now_ns();
    const uint64_t bytes = (uint64_t)e.w * e.h * 4;
    if (g_api.InvalidateMappedMemoryRanges) {  // host-cached memory: pull the copy pass's writes into the CPU cache
        MlnMappedMemoryRangeDescriptor ir{};
        ir.memory = r->mem; ir.offset = 0; ir.size = bytes;
        g_api.InvalidateMappedMemoryRanges(g_ds.ctx.dev, 1, &ir);
    }
    uint64_t q2 = ds_now_ns();
    g_pip.stat_poll_ns += q1 - q0;  // Pipelined total minus invalidate = timeline read/poll + bookkeeping
    g_pip.stat_inv_ns += q2 - q1;
    g_pip.stat_body_n++;
    {   // b740 debug: detect an all-zero readback (the presented-black flash) and log its context
        const unsigned char *m = (const unsigned char *)r->map;
        uint32_t nz = 0;
        for (int k = 0; k < 64; k++) { uint32_t off = (uint32_t)(((uint64_t)bytes * (uint64_t)k) / 64u); nz += (m[off] | m[off + 1] | m[off + 2]); }
        if (ds_pip_trace_on(e.seq)) {  // b744: pointer / wr_frame trace around each pipelined present
            DImg *xim = ds_find_img(e.key);
            dlog("trpop pres=%u seq=%llu key=%p arg=%p nz=%u xD=%d xwr=%u ximg=%p eimg=%p eq=%d xw=%u xh=%u xfmt=%d qn=%d",
                 g_pip.stat_pres, (unsigned long long)e.seq, e.key, mln_texture, nz,
                 xim ? (int)(xim - g_ds.imgs) : -1, xim ? xim->wr_frame : 0u, xim ? (void *)xim->img : nullptr, e.img,
                 (xim && xim->img == e.img) ? 1 : 0, xim ? xim->w : 0u, xim ? xim->h : 0u, xim ? (int)xim->fmt : -1, g_pip.qn);
        }
        if (!nz && bytes >= 4096) {
            // b742 diagnostic: is the buffer really all-zero (GPU wrote zeros) or was the read too early / cache stale?
            // Block until the whole queue is idle, invalidate again and recount.
            if (g_api.QueueWaitIdle && g_ds.ctx.queue) g_api.QueueWaitIdle(g_ds.ctx.queue);
            if (g_api.InvalidateMappedMemoryRanges) {
                MlnMappedMemoryRangeDescriptor ir2{};
                ir2.memory = r->mem; ir2.offset = 0; ir2.size = bytes;
                g_api.InvalidateMappedMemoryRanges(g_ds.ctx.dev, 1, &ir2);
            }
            uint32_t nz2 = 0;
            for (int k = 0; k < 64; k++) { uint32_t off = (uint32_t)(((uint64_t)bytes * (uint64_t)k) / 64u); nz2 += (m[off] | m[off + 1] | m[off + 2]); }
            uint64_t vnow = 0;
            if (g_api.GetTimelineValue) g_api.GetTimelineValue(g_ds.ctx.dev, g_pip.tl, &vnow);
            // b743: independent synchronous readback of the SAME texture (the one this entry copied): does the
            // texture itself hold zeros at this point, or did only the SG's copy pass miss?
            const unsigned char *zraw = nullptr; uint32_t zw = 0, zh = 0; int zk = 0;
            int zok = ds_present_readback(e.key, &zraw, &zw, &zh, &zk);
            uint32_t nz3 = 0;
            if (zok && zraw) {
                uint64_t zb = (uint64_t)zw * zh * 4;
                for (int k = 0; k < 64; k++) { uint32_t off = (uint32_t)((zb * (uint64_t)k) / 64u); nz3 += (zraw[off] | zraw[off + 1] | zraw[off + 2]); }
            }
            dlog("shadow: pipe ZERO pres=%u seq=%llu rbslot=%u qn=%d key=%p arg=%p w=%u h=%u kind=%d rbmap=%p qh=%d | after idle: nz2=%u tlnow=%llu sync nz3=%u zok=%d",
                 g_pip.stat_pres, (unsigned long long)e.seq, e.rbslot, g_pip.qn, e.key, mln_texture, e.w, e.h,
                 e.kind, (const void *)m, g_pip.qh, nz2, (unsigned long long)vnow, nz3, zok);
        }
    }
    *raw = (const unsigned char *)r->map;
    *w = e.w; *h = e.h; *kind = e.kind;
    g_pip.stat_pres++;
    return 1;
}
// b731/b738: remember the window texture the presenter asked for last; ds_frame_submit_pipe appends the readback copy
// of that texture as the last pass of the NEXT frame's SG (frame f copies T_{f-1}, presented at f+1's present).
extern "C" void mlnDirectPresentNoteTex(void *mln_texture) {
    ds_pip_init_fields();
    if (ds_pip_trace_on(g_pip.seq)) {
        static unsigned tn;
        DImg *im = ds_find_img(mln_texture);
        dlog("trnote n=%u arg=%p D%d wr=%u", ++tn, mln_texture, im ? (int)(im - g_ds.imgs) : -1, im ? im->wr_frame : 0u);
    }
    if (g_pip.recent[0] != mln_texture) {
        g_pip.recent[1] = g_pip.recent[0];
        g_pip.recent[0] = mln_texture;
    }
    g_pip.present_tex = mln_texture;
}
extern "C" int mlnDirectPipeOn(void) { return ds_pipe_on() ? 1 : 0; }
// b725/b726/b731: breakdown of direct present readback + submit_objects + conversion, averaged per occurrence (ms).
// out[0..8]: dp_og, dp_submit_objects_total(=oop incl create+dg/sg+qs+wait+destroy), conv(ms per convert call), dp_n,
// so_create, so_qs, so_wt, so_des, so_n.  out[9..15] (b731 pipeline, averaged over the print window): pip_pwait_ms,
// pip_pres_n, pip_drop_n, pip_retire_wait_ms, pip_timeout_n, pip_qn, pip_retire_n.  Reset after read.
extern "C" void mlnDirectPresentBrk(double *out) {
    double dn = g_dp_t_n ? (double)g_dp_t_n : 1.0, sn = g_so_n ? (double)g_so_n : 1.0;
    double cvn = g_cv_n ? (double)g_cv_n : 1.0;
    out[0] = (double)g_dp_t_og / dn / 1e6; out[1] = (double)g_dp_t_oop / dn / 1e6; out[2] = (double)g_cv_ns / cvn / 1e6;
    out[3] = (double)g_dp_t_n;
    out[4] = (double)g_so_t_create / sn / 1e6; out[5] = (double)g_so_t_qs / sn / 1e6; out[6] = (double)g_so_t_wt / sn / 1e6;
    out[7] = (double)g_so_t_des / sn / 1e6; out[8] = (double)g_so_n;
    double pwn = g_pip.stat_pwait_n ? (double)g_pip.stat_pwait_n : 1.0;
    double rwn = g_pip.stat_retire_n ? (double)g_pip.stat_retire_n : 1.0;
    out[9] = (double)g_pip.stat_pwait_ns / pwn / 1e6;
    out[10] = (double)g_pip.stat_pres;
    out[11] = (double)g_pip.stat_drop;
    out[12] = (double)g_pip.stat_retire_ns / rwn / 1e6;
    out[13] = (double)g_pip.stat_timeout;
    out[14] = (double)g_pip.qn;
    out[15] = (double)g_pip.stat_retire_n;
    double pbn = g_pip.stat_body_n ? (double)g_pip.stat_body_n : 1.0;
    out[16] = (double)g_pip.stat_poll_ns / pbn / 1e6;
    out[17] = (double)g_pip.stat_inv_ns / pbn / 1e6;
    out[18] = (double)g_pip.stat_body_n;
    g_pip.stat_poll_ns = 0; g_pip.stat_inv_ns = 0; g_pip.stat_body_n = 0;
    g_pip.stat_pwait_ns = 0; g_pip.stat_pwait_n = 0;
    g_pip.stat_retire_ns = 0; g_pip.stat_retire_n = 0;
    g_pip.stat_pres = 0; g_pip.stat_drop = 0;
    g_dp_t_og = g_dp_t_oop = g_dp_t_n = 0;
    g_cv_ns = g_cv_n = 0;
    g_so_t_create = g_so_t_qs = g_so_t_wt = g_so_t_des = g_so_n = 0;
}

extern "C" void mlnDSBeginRender(const DShadowRt *rt) { ds_begin_render(rt); }
extern "C" void mlnDSEndRender(void) { ds_end_render(); }
extern "C" void mlnDSClearColor(uint32_t idx, const float c[4], uint32_t mask, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    ds_clear_color(idx, c, mask, sx, sy, sw, sh);
}
extern "C" void mlnDSClearDepth(uint32_t de, float dep, uint32_t stc, uint32_t sm, int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    ds_clear_depth(de, dep, stc, sm, sx, sy, sw, sh);
}
extern "C" void mlnDSDraw(const DShadowDraw *d, const DShadowState *st, const DShadowKey *k, const void *pair) {
    uint64_t dsdt0 = ds_now_ns();
    {   // b529: LARECOMP_MLN_DIRECT_PEEKPRE=<draw#> dumps RTs right BEFORE that draw (no loadOp change; flushed prev scope)
        static int peekpre = -2;
        if (peekpre == -2) { const char *e = getenv("LARECOMP_MLN_DIRECT_PEEKPRE"); peekpre = (e && *e) ? atoi(e) : -1; }
        if (peekpre > 0 && g_ds.active && g_ds_capture_now && g_ds_cap_draw_n + 1 == peekpre) {
            dlog("shadow: peekpre draw=%d global=%u", peekpre, g_ds.stat_draws);
            if (g_ds.sc_open) ds_scope_submit();
            snprintf(g_ds_dump_tag, sizeof g_ds_dump_tag, "pre%d", peekpre);
            for (uint32_t i = 0; i < g_ds.nimgs; i++) g_ds.imgs[i].dumped = 0;
            ds_readback_top();
            g_ds_dump_tag[0] = 0;
            g_ds.sc_open = 1;  // reopen the (still-empty) scope so this draw still runs in it
        }
    }
    ds_draw(d, st, k, pair);
    g_ds_t_draw_ns += ds_now_ns() - dsdt0;
    // b498 debug: LARECOMP_MLN_DIRECT_PEEK=<draw# within the captured frame (1-based)> dumps every RT right after it
    if (g_ds.active && g_ds_capture_now) {
        static int peek = -2;
        if (peek == -2) { const char *e = getenv("LARECOMP_MLN_DIRECT_PEEK"); peek = (e && *e) ? atoi(e) : -1; }
        static int prlo = -2, prhi = -2;
        if (prlo == -2) {
            const char *e = getenv("LARECOMP_MLN_DIRECT_PEEKRANGE");
            prlo = -1; prhi = -1;
            if (e && *e) { int a = 0, b = 0; if (sscanf(e, "%d:%d", &a, &b) >= 1) { if (b < a) b = a; prlo = a; prhi = b; } }
        }
        g_ds_cap_draw_n++;
        int hit = (peek > 0 && g_ds_cap_draw_n == peek) || (prlo > 0 && g_ds_cap_draw_n >= prlo && g_ds_cap_draw_n <= prhi);
        if (hit) {
            dlog("shadow: peek at draw=%d (global %u)", g_ds_cap_draw_n, g_ds.stat_draws);
            if (g_ds.sc_open) ds_scope_submit();  // flush the in-flight scope so the dump sees its output
            for (uint32_t i = 0; i < g_ds.nimgs; i++) g_ds.imgs[i].dumped = 0;
            snprintf(g_ds_dump_tag, sizeof g_ds_dump_tag, "pk%d", g_ds_cap_draw_n);
            ds_readback_top();
            g_ds_dump_tag[0] = 0;
            if (prlo > 0) {
                // reopen the same scope so the remaining draws of the frame still run (diagnostic only)
                memset(g_ds.sc.color_clear, 0, sizeof g_ds.sc.color_clear);
                g_ds.sc.depth_clear = 0; g_ds.sc.has_draw = 0; g_ds.sc.nogs = 0;
                g_ds.sc_open = 1;
            }
        }
    }
}

extern "C" int mlnDirectShadowEnabled(void) {
    static int on = -1;
    if (on < 0) on = d_shadow_env_on();
    return on;
}

extern "C" void mlnDirectShadowBeginFrame(uint32_t frame) {
    g_ds.cur_frame = frame;
    if (!g_ds.enabled) {
        g_ds.enabled = 1;
        const char *fe = getenv("LARECOMP_MLN_DIRECT_FRAME");
        g_ds.target_frame = (fe && *fe) ? (uint32_t)atoi(fe) : 10u;
        dlog("shadow: enabled, target_frame=%u", g_ds.target_frame);
    }
    if (g_ds_always < 0) {
        const char *e = getenv("LARECOMP_MLN_DIRECT_ALWAYS");
        // b541: direct present needs every frame rendered into the direct RTs (the presented image is the latest one)
        if (e && *e) g_ds_always = atoi(e) ? 1 : 0;
        else g_ds_always = ds_present_env() ? 1 : 0;
    }
    if (!g_ds_batch_init) { const char *e = getenv("LARECOMP_MLN_DIRECT_BATCH"); g_ds_batch = (e && *e && atoi(e) == 0) ? 0 : 1;  /* b723: default one SG per frame (batch); re-verified 2027-01-02 on b722: gameplay 5.3fps@1080p, title/savelist correct (31.5/35.8fps). LARECOMP_MLN_DIRECT_BATCH=0 = per-scope submit */ g_ds_batch_init = 1; }
    // b509: a frame may span several command-buffer runs (mlnVkLower per cb, all with the same frame number);
    // the epoch starts on the first run and ends in mlnDirectShadowFrameEnd.
    if (!g_ds_epoch_valid || frame != g_ds_epoch_frame) {
        g_ds_epoch_valid = 1;
        g_ds_epoch_frame = frame;
        g_ds_capture_now = 0;
        if (!ds_pip_begin_frame()) ds_arena_reset();  // b731: pipeline picks this frame's slot + resets that slot's arena
    }
    // Optional host-driven capture: a file appearing in the app files dir triggers capture on the next frame.
    const char *tf = getenv("LARECOMP_MLN_DIRECT_TRIGGER_FILE");
    int trig = 0;
    if (tf && *tf && access(tf, F_OK) == 0) { unlink(tf); trig = 1; }
    g_ds.active = 0;
    if (g_ds_always) {
        // persistent shadow: execute every frame so RT contents survive across frames
        if (ds_ensure_ctx()) {
            g_ds.active = 1;
            if (trig && !g_ds_captured) { g_ds_captured = 1; g_ds_capture_now = 1; }
        }
    } else if (tf && *tf) {
        if (trig && !g_ds.frames_done && ds_ensure_ctx()) { g_ds.active = 1; g_ds_capture_now = 1; }
    } else {
        if (frame == g_ds.target_frame && ds_ensure_ctx()) { g_ds.active = 1; g_ds_capture_now = 1; }
    }
    if (g_ds_always && g_ds.active) {
        // pacing log every 100 frames so host-side scripts can calibrate waits
        static uint64_t tlast; static uint32_t nlast;
        struct timespec tsv; clock_gettime(CLOCK_MONOTONIC, &tsv);
        uint64_t now = (uint64_t)tsv.tv_sec * 1000ull + (uint64_t)tsv.tv_nsec / 1000000ull;
        if (!tlast) { tlast = now; nlast = frame; }
        else if (frame >= nlast + 100) {
            dlog("shadow: always frame=%u dt_ms=%.0f per_frame_ms=%.1f", frame, (double)(now - tlast), (double)(now - tlast) / (double)(frame - nlast));
            tlast = now; nlast = frame;
        }
    }
    if (g_ds.active && g_ds_capture_now) {
        static uint32_t cap_begun_frame; static int cap_begun;
        if (!cap_begun || cap_begun_frame != frame) {
            cap_begun = 1; cap_begun_frame = frame;
            g_ds.frames_done++;
            g_ds_cap_draw_n = 0;
            g_cap_rt_n = 0;
            g_cap_scope_base = g_ds.stat_scopes;
            dlog("shadow: capture frame=%u begin", frame);
        }
    }
    if (g_ds_always && trig && !g_ds_capture_now && !g_ds_captured) {
        // trigger arrived but ctx not ready (shouldn't happen after first frame)
        g_ds_captured = 1;
    }
}

static void ds_capture_report(void) {
    dlog("shadow: frame=%u done draws=%u ok=%u scopes=%u sub=%u clear=%u nodrawclear=%u prog_ok=%u prog_fail=%u bufs=%u imgs=%u tex_up=%u tex_skip=%u miss_vb=%u miss_tex=%u unsupported=%u bad_rt=%u sub_fail=%u bind_err=%u skipfs=%u",
         g_ds.cur_frame, g_ds.stat_draws, g_ds.stat_draws_ok, g_ds.stat_scopes, g_ds.stat_scopes_sub, g_ds.stat_clears,
         g_ds.stat_nodraw_clear, g_ds.stat_prog_ok, g_ds.stat_prog_fail, g_ds.stat_buf_new, g_ds.stat_img_new,
         g_ds.stat_tex_up, g_ds.stat_tex_skip,
         g_ds.stat_miss_vb, g_ds.stat_miss_tex, g_ds.stat_unsupported, g_ds.stat_bad_rt, g_ds.stat_sub_fail,
         g_ds.stat_bind_err, g_ds_skipfs_n);
    ds_readback_top();
}

static int ds_capture_allruns_on(void) {
    // b649: a guest frame may be submitted as several nvnQueueSubmitCommands runs (each ends with
    // mlnDirectShadowEndFrame). With LARECOMP_MLN_DIRECT_CAPTURE_ALLRUNS=1 the capture (TRACE_ALL / PEEKSCOPE / dump)
    // stays armed for every run of the trigger frame and the dump is taken once in mlnDirectShadowFrameEnd, so the
    // scopes after the first run (e.g. the save-list UI scopes) are traced/dumped too.
    static int v = -1;
    if (v < 0) { const char *e = getenv("LARECOMP_MLN_DIRECT_CAPTURE_ALLRUNS"); v = (e && *e && atoi(e)) ? 1 : 0; }
    return v;
}

extern "C" void mlnDirectShadowEndFrame(void) {
    if (!g_ds.active) return;
    if (g_ds.sc_open) ds_scope_submit();
    g_ds.active = 0;
    if (g_ds_batch) return;  // b509: passes are submitted together in mlnDirectShadowFrameEnd (one SG per frame)
    if (!g_ds_capture_now) return;
    if (ds_capture_allruns_on()) return;  // b649: keep capture armed across the runs of this frame
    g_ds_capture_now = 0;
    ds_capture_report();
}

// b509: end of one nvnQueueSubmitCommands frame (called from mlnVkSubmitFrame): submit the pass batch, wait once,
// release per-frame objects + arena, and report the capture dump.
extern "C" void mlnDirectShadowFrameEnd(void) {
    if (!g_ds_batch_init) { const char *e = getenv("LARECOMP_MLN_DIRECT_BATCH"); g_ds_batch = (e && *e && atoi(e) == 0) ? 0 : 1;  /* b723: default one SG per frame (batch); re-verified 2027-01-02 on b722: gameplay 5.3fps@1080p, title/savelist correct (31.5/35.8fps). LARECOMP_MLN_DIRECT_BATCH=0 = per-scope submit */ g_ds_batch_init = 1; }
    if (g_ds_batch && g_npasses) ds_frame_submit();
    if (g_ds_capture_now) {
        g_ds_capture_now = 0;
        if (g_ds_batch || ds_capture_allruns_on()) ds_capture_report();
    }
    if (!g_ds_batch && g_ds_always) g_ds_frames_ps++;  // b720: perf report for the default per-scope submit path
    uint32_t pfr = g_ds_batch ? g_ds_frames_sub : g_ds_frames_ps;
    if (g_ds_always && pfr && (pfr % 10) == 0) {
        uint64_t cap = 0;
        for (uint32_t i = 0; i < g_arena[0].n; i++) cap += g_arena[0].ch[i].cap;
        for (uint32_t i = 0; i < g_arena[1].n; i++) cap += g_arena[1].ch[i].cap;
        dlog("shadow: perf frames=%u scopes=%u sub=%u draw_ok=%u pipes=%u draw_ms/f=%.2f pipe_ms/f=%.2f gmem_ms/f=%.2f bs_ms/f=%.2f rest_ms/f=%.2f dynchk/f=%u/%.1fMB/%.2fms scope_ms/f=%.2f submit_ms/f=%.2f [sg=%.2f qs=%.2f wt=%.2f ds=%.2f] arena=%.0fMB/%u chunks",
             pfr, g_ds.stat_scopes, g_ds.stat_scopes_sub, g_ds.stat_draws_ok, g_ds.npipes,
             (double)g_ds_t_draw_ns / 10.0 / 1e6, (double)g_ds_t_pipe_ns / 10.0 / 1e6, (double)g_ds_t_gmem_ns / 10.0 / 1e6,
             (double)g_ds_t_bs_ns / 10.0 / 1e6,
             (double)(g_ds_t_draw_ns - g_ds_t_pipe_ns - g_ds_t_gmem_ns - g_ds_t_bs_ns) / 10.0 / 1e6,
             g_ds_dynchk_n / 10, (double)g_ds_dynchk_bytes / 10.0 / 1048576.0, (double)g_ds_t_dynchk_ns / 10.0 / 1e6,
             (double)g_ds_t_scope_ns / 10.0 / 1e6, (double)g_ds_t_submit_ns / 10.0 / 1e6,
             (double)g_ds_t_sg_ns / 10.0 / 1e6, (double)g_ds_t_qs_ns / 10.0 / 1e6, (double)g_ds_t_wt_ns / 10.0 / 1e6,
             (double)g_ds_t_ds_ns / 10.0 / 1e6,
             (double)cap / 1048576.0, g_arena[0].n + g_arena[1].n);
        g_ds_t_scope_ns = 0;
        g_ds_t_submit_ns = 0;
        g_ds_t_sg_ns = 0; g_ds_t_qs_ns = 0; g_ds_t_wt_ns = 0; g_ds_t_ds_ns = 0;
        dlog("shadow: perf2 keep_ms/f=%.2f og_ms/f=%.2f(%u/f) snap_ms/f=%.2f(%u/f %.1fMB/f) plans=%u hits=%u miss=%u updfail=%u bsfill=%.2f bsupd=%.2f bscrt=%.2f dsog=%.2f dsbs=%.2f dsdg=%.2f txfl=%.2f(%u/%u/f) nt=%u ni=%u",
             (double)g_ds_t_keep_ns / 10.0 / 1e6, (double)g_ds_t_og_ns / 10.0 / 1e6,
             g_ds_og_n / 10, (double)g_ds_t_snap_ns / 10.0 / 1e6, g_ds_snap_n / 10,
             (double)g_ds_snap_bytes / 10.0 / 1048576.0, g_nplans, g_stat_plan_hits, g_stat_plan_miss, g_stat_plan_upd_fail,
             (double)g_ds_t_bsfill_ns / 10.0 / 1e6, (double)g_ds_t_bsupd_ns / 10.0 / 1e6,
             (double)g_ds_t_bscrt_ns / 10.0 / 1e6, (double)g_ds_t_dsog_ns / 10.0 / 1e6,
             (double)g_ds_t_dsbs_ns / 10.0 / 1e6, (double)g_ds_t_dsdg_ns / 10.0 / 1e6,
             (double)g_ds_t_texup_ns / 10.0 / 1e6, g_ds_texflush_n / 10, g_ds_texflushed_n / 10, g_ds.ntexs, g_ds.nimgs);
        g_ds_t_bsfill_ns = 0; g_ds_t_bsupd_ns = 0; g_ds_t_bscrt_ns = 0;
        g_ds_t_dsog_ns = 0; g_ds_t_dsbs_ns = 0; g_ds_t_dsdg_ns = 0;
        g_ds_t_texup_ns = 0; g_ds_texflush_n = 0; g_ds_texflushed_n = 0;
        g_ds_t_keep_ns = 0; g_ds_t_og_ns = 0; g_ds_t_snap_ns = 0; g_ds_snap_n = 0; g_ds_og_n = 0; g_ds_snap_bytes = 0;
        g_ds_t_draw_ns = 0;
        g_ds_t_pipe_ns = 0;
        g_ds_t_gmem_ns = 0;
        g_ds_t_bs_ns = 0;
        g_ds_dynchk_n = 0;
        g_ds_dynchk_bytes = 0;
        g_ds_t_dynchk_ns = 0;
    }
    if (g_ds_always && g_ds_frames_sub >= 100000) {}
    if (g_pip.submitted) g_pip.submitted = 0;  // b731: async submit -> this slot's arena stays live for the GPU
    else ds_arena_reset();
    g_ds_epoch_valid = 0;
}