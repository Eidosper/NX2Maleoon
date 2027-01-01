// b449 experiment: direct Maleoon graphics ObjectGroup microbenchmark.
// Answer: how expensive is building one graphics OG containing N draw commands, and how cheap are
// per-draw binding set updates, compared with the Vulkan lowering plan/descriptor path?
#include "probe_common.h"
#undef MLV_PROBE_LOG
#define MLV_PROBE_LOG(fmt, ...) do { fprintf(stderr, "[mln] mlngfx " fmt "\n", ##__VA_ARGS__); } while (0)
#include "tri_spv_probe.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static int run(void) {
    MlnApiTable* api = probe_load_api();
    if (!api) { fprintf(stderr, "[mln] mlngfx SKIP: no api\n"); return 2; }
    MlnDevice dev = probe_create_device(api);
    if (!dev) { fprintf(stderr, "[mln] mlngfx SKIP: no device\n"); return 2; }
    MlnQueue q = probe_get_queue(api, dev);
    if (!q) { fprintf(stderr, "[mln] mlngfx SKIP: no queue\n"); return 2; }

    // ---- 64x64 RGBA8 render target ----
    MlnImageDescriptor id;
    memset(&id, 0, sizeof id);
    id.imageType = MLN_IMAGE_TYPE_2D;
    id.format = MLN_FORMAT_R8G8B8A8_UNORM;
    id.size.width = 64; id.size.height = 64; id.size.depth = 1;
    id.mipLevels = 1; id.arrayLayers = 1;
    id.samples = MLN_SAMPLE_COUNT_1_BIT;
    id.tiling = MLN_IMAGE_TILING_OPTIMAL;
    id.usage = MLN_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | MLN_IMAGE_USAGE_TRANSFER_SRC_BIT;
    id.initialLayout = MLN_IMAGE_LAYOUT_UNDEFINED;
    MlnResource img = api->CreateImageResource(dev, &id);
    MLV_PROBE_LOG("image=%p", (void*)img);
    if (!img) return 1;

    MlnResourceMemoryRequirementsDescriptor rrd;
    MlnMemoryRequirements mr;
    memset(&rrd, 0, sizeof rrd); memset(&mr, 0, sizeof mr);
    rrd.resource = img;
    api->GetResourceMemoryRequirements(dev, &rrd, &mr);
    MlnGpuMemoryProperties mp;
    memset(&mp, 0, sizeof mp);
    api->GetGpuMemoryProperties(dev, &mp);
    u32 mt = 0xFFFFFFFFu;
    for (u32 i = 0; i < mp.memoryTypeCount; ++i) {
        MlnMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((f & MLN_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (mr.memoryTypeBits & (1u << i))) { mt = i; break; }
    }
    if (mt == 0xFFFFFFFFu) {
        for (u32 i = 0; i < mp.memoryTypeCount; ++i)
            if (mr.memoryTypeBits & (1u << i)) { mt = i; break; }
    }
    MlnMemoryAllocateDescriptor mad;
    memset(&mad, 0, sizeof mad);
    mad.allocationSize = mr.size; mad.memoryTypeIndex = mt; mad.dedicatedResource = img;
    MlnDeviceMemory imem = api->AllocateMemory(dev, &mad);
    MLV_PROBE_LOG("image memory=%p size=%llu mt=%u", (void*)imem, (unsigned long long)mr.size, mt);
    if (!imem) return 1;
    MlnBindResourceMemoryDescriptor bmd;
    memset(&bmd, 0, sizeof bmd); bmd.resource = img; bmd.memory = imem;
    api->BindResourceMemory(dev, &bmd);

    MlnImageViewDescriptor ivd;
    memset(&ivd, 0, sizeof ivd);
    ivd.imageResource = img;
    ivd.viewType = MLN_IMAGE_VIEW_TYPE_2D;
    ivd.format = MLN_FORMAT_R8G8B8A8_UNORM;
    ivd.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
    ivd.subresourceRange.levelCount = 1;
    ivd.subresourceRange.layerCount = 1;
    MlnResourceView view = api->CreateImageResourceView(dev, &ivd);
    MLV_PROBE_LOG("image view=%p", (void*)view);
    if (!view) return 1;

    MlnRenderTargetDescriptor rtd;
    MlnAttachmentDescriptor att;
    memset(&rtd, 0, sizeof rtd); memset(&att, 0, sizeof att);
    att.imageResourceView = view;
    att.imageLayout = MLN_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = MLN_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = MLN_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color.f[0] = 0.1f; att.clearValue.color.f[1] = 0.2f;
    att.clearValue.color.f[2] = 0.3f; att.clearValue.color.f[3] = 1.0f;
    rtd.renderArea.size.width = 64; rtd.renderArea.size.height = 64;
    rtd.layerCount = 1;
    rtd.colorCount = 1; rtd.colors = &att;
    MlnRenderTarget rt = api->CreateRenderTarget(dev, &rtd);
    MLV_PROBE_LOG("render target=%p", (void*)rt);
    if (!rt) return 1;

    // ---- 3-vertex buffer ----
    const MlnDeviceSize vbSize = 3 * 28;
    MlnBufferDescriptor bd;
    memset(&bd, 0, sizeof bd);
    bd.size = vbSize; bd.usage = MLN_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    MlnResource vb = api->CreateBufferResource(dev, &bd);
    memset(&rrd, 0, sizeof rrd); memset(&mr, 0, sizeof mr);
    rrd.resource = vb; api->GetResourceMemoryRequirements(dev, &rrd, &mr);
    mt = 0xFFFFFFFFu;
    for (u32 i = 0; i < mp.memoryTypeCount; ++i) {
        MlnMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((f & MLN_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & MLN_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
            (mr.memoryTypeBits & (1u << i))) { mt = i; break; }
    }
    memset(&mad, 0, sizeof mad);
    mad.allocationSize = mr.size; mad.memoryTypeIndex = mt; mad.dedicatedResource = vb;
    MlnDeviceMemory vmem = api->AllocateMemory(dev, &mad);
    memset(&bmd, 0, sizeof bmd); bmd.resource = vb; bmd.memory = vmem;
    api->BindResourceMemory(dev, &bmd);
    MLV_PROBE_LOG("vertex buffer=%p memory=%p", (void*)vb, (void*)vmem);
    if (!vb || !vmem) return 1;
    void* vmap = NULL;
    MlnMemoryMapDescriptor vmm;
    memset(&vmm, 0, sizeof vmm);
    vmm.memory = vmem; vmm.offset = 0; vmm.size = vbSize;
    api->MapMemory(dev, &vmm, &vmap);
    if (vmap) {
        static const float tri[3 * 7] = {
            -0.8f, -0.8f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
             0.8f, -0.8f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f,
             0.0f,  0.8f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f,
        };
        memcpy(vmap, tri, sizeof tri);
        MlnMappedMemoryRangeDescriptor fr;
        memset(&fr, 0, sizeof fr);
        fr.memory = vmem; fr.offset = 0; fr.size = vbSize;
        api->FlushMappedMemoryRanges(dev, 1, &fr);
        MLV_PROBE_LOG("vertex buffer filled (%u bytes)", (unsigned)vbSize);
    } else {
        MLV_PROBE_LOG("vertex buffer map failed");
    }

    // ---- graphics program (same RHI recipe as MLN-CONTRACT-015 variant D) ----
    MlnProgramInterfaceDescriptor pid;
    memset(&pid, 0, sizeof pid);
    MlnProgramInterface pi = api->CreateProgramInterface(dev, &pid);
    MlnProgramCacheDescriptor pcd;
    memset(&pcd, 0, sizeof pcd);
    MlnProgramCache pc = api->CreateProgramCache(dev, &pcd);
    MLV_PROBE_LOG("program cache=%p", (void*)pc);
    if (!pc) return 1;
    MlnShaderDescriptor sds[2]; MlnShaderStageState stages[2];
    const char* names[2] = { "main", "main" };
    const u32* code[2] = { tri_vert_spv, tri_frag_spv };
    const size_t csize[2] = { tri_vert_spv_size, tri_frag_spv_size };
    for (int i = 0; i < 2; i++) {
        memset(&sds[i], 0, sizeof sds[i]);
        sds[i].sourceSize = csize[i]; sds[i].source = code[i];
        memset(&stages[i], 0, sizeof stages[i]);
        stages[i].stage = (i == 0) ? MLN_SHADER_STAGE_VERTEX_BIT : MLN_SHADER_STAGE_FRAGMENT_BIT;
        stages[i].shaderDescriptor = &sds[i]; stages[i].name = names[i];
    }
    MlnVertexInputBindingState vib; MlnVertexInputAttributeState via[2];
    memset(&vib, 0, sizeof vib); vib.binding = 0; vib.stride = 28;
    vib.inputRate = MLN_VERTEX_INPUT_RATE_VERTEX;
    memset(&via[0], 0, sizeof via[0]); via[0].location = 0; via[0].binding = 0;
    via[0].format = MLN_FORMAT_R32G32B32_SFLOAT; via[0].offset = 0;
    memset(&via[1], 0, sizeof via[1]); via[1].location = 1; via[1].binding = 0;
    via[1].format = MLN_FORMAT_R32G32B32A32_SFLOAT; via[1].offset = 12;
    MlnVertexInputState vis;
    memset(&vis, 0, sizeof vis);
    vis.vertexBindingStateCount = 1; vis.vertexBindingStates = &vib;
    vis.vertexAttributeStateCount = 2; vis.vertexAttributeStates = via;
    MlnInputAssemblyState ia;
    memset(&ia, 0, sizeof ia); ia.topology = MLN_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    MlnViewport vp; MlnRect2D sc; MlnViewportState vps;
    memset(&vp, 0, sizeof vp); vp.width = 64; vp.height = 64; vp.maxDepth = 1.f;
    memset(&sc, 0, sizeof sc); sc.size.width = 64; sc.size.height = 64;
    memset(&vps, 0, sizeof vps); vps.viewportCount = 1; vps.viewports = &vp;
    vps.scissorCount = 1; vps.scissors = &sc;
    MlnRasterizationState rs;
    memset(&rs, 0, sizeof rs); rs.polygonMode = MLN_POLYGON_MODE_FILL;
    rs.cullMode = MLN_CULL_MODE_NONE_BIT; rs.frontFace = MLN_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.f;
    MlnMultisampleState ms;
    memset(&ms, 0, sizeof ms); ms.rasterizationSamples = MLN_SAMPLE_COUNT_1_BIT;
    MlnDepthStencilState ds;
    memset(&ds, 0, sizeof ds);
    MlnColorBlendAttachmentState cba; MlnColorBlendState cb;
    memset(&cba, 0, sizeof cba); cba.colorWriteMask =
        MLN_COLOR_COMPONENT_R_BIT | MLN_COLOR_COMPONENT_G_BIT |
        MLN_COLOR_COMPONENT_B_BIT | MLN_COLOR_COMPONENT_A_BIT;
    memset(&cb, 0, sizeof cb); cb.attachmentCount = 1; cb.attachments = &cba;
    MlnFormat colorFmt = MLN_FORMAT_R8G8B8A8_UNORM;
    MlnRenderingState rstate;
    memset(&rstate, 0, sizeof rstate);
    rstate.colorAttachmentCount = 1; rstate.colorAttachmentFormats = &colorFmt;
    MlnGraphicsProgramState gps;
    memset(&gps, 0, sizeof gps);
    gps.stageCount = 2; gps.stages = stages;
    gps.vertexInputState = &vis; gps.inputAssemblyState = &ia;
    gps.viewportState = &vps; gps.rasterizationState = &rs;
    gps.multisampleState = &ms; gps.depthStencilState = &ds;
    gps.colorBlendState = &cb; gps.renderState = &rstate;
    gps.programInterface = pi;
    rs.depthClampEnable = MLN_FALSE; rs.depthClipEnable = MLN_TRUE; rs.depthBiasEnable = MLN_FALSE;
    ms.alphaToCoverageEnable = MLN_FALSE; ms.alphaToOneEnable = MLN_FALSE;
    ds.depthCompareOp = MLN_COMPARE_OP_ALWAYS;
    cba.blendEnable = MLN_FALSE; cba.srcColorBlendFactor = MLN_BLEND_FACTOR_ONE;
    cba.dstColorBlendFactor = MLN_BLEND_FACTOR_ZERO; cba.colorBlendOp = MLN_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = MLN_BLEND_FACTOR_ONE; cba.dstAlphaBlendFactor = MLN_BLEND_FACTOR_ZERO;
    cba.alphaBlendOp = MLN_BLEND_OP_ADD;
    rstate.depthAttachmentFormat = MLN_FORMAT_UNDEFINED;
    rstate.stencilAttachmentFormat = MLN_FORMAT_UNDEFINED;
    double t0 = now_ns();
    MlnProgram prog = api->CreateGraphicsProgram(dev, pc, &gps);
    double t1 = now_ns();
    MLV_PROBE_LOG("graphics program=%p create=%.3f ms", (void*)prog, (t1 - t0) / 1e6);
    if (!prog) return 1;

    MlnResourceVertexBuffers rvb;
    memset(&rvb, 0, sizeof rvb);
    MlnDeviceSize zero = 0, stride = 28;
    rvb.firstBinding = 0; rvb.bindingCount = 1;
    rvb.bufferResources = &vb; rvb.offsets = &zero; rvb.sizes = &vbSize; rvb.strides = &stride;
    MlnResourceSetDescriptor rsd;
    memset(&rsd, 0, sizeof rsd);
    rsd.resourceVertexBuffers = &rvb;

    MlnDrawCommand draw = { 3, 1, 0, 0 };
    MlnGraphicsCommand gcmd;
    memset(&gcmd, 0, sizeof gcmd);
    gcmd.type = MLN_GRAPHICS_COMMAND_TYPE_DRAW;
    gcmd.data.draw = &draw;
    MlnGraphicsCommandDescriptor ccd;
    memset(&ccd, 0, sizeof ccd);
    ccd.command = &gcmd;
    ccd.resourceSet = &rsd;

    // ---- 1-command OG create/destroy timing ----
    MlnGraphicsObjectGroupDescriptor ogd;
    memset(&ogd, 0, sizeof ogd);
    ogd.program = prog;
    ogd.commandCount = 1;
    ogd.commands = &ccd;
    t0 = now_ns();
    MlnObjectGroup og1 = api->CreateGraphicsObjectGroup(dev, &ogd);
    t1 = now_ns();
    MLV_PROBE_LOG("OG(1 cmd)=%p create=%.3f ms", (void*)og1, (t1 - t0) / 1e6);
    // keep og1 alive: used below for the actual offscreen render + readback prototype

    // ---- N-command OG create timing: one OG holding 3860 draws ----
    const int N = 3860;
    MlnGraphicsCommand* gcmds = (MlnGraphicsCommand*)calloc(N, sizeof(*gcmds));
    MlnGraphicsCommandDescriptor* ccds = (MlnGraphicsCommandDescriptor*)calloc(N, sizeof(*ccds));
    for (int i = 0; i < N; i++) {
        gcmds[i].type = MLN_GRAPHICS_COMMAND_TYPE_DRAW;
        gcmds[i].data.draw = &draw;
        ccds[i].command = &gcmds[i];
        ccds[i].resourceSet = &rsd;
    }
    memset(&ogd, 0, sizeof ogd);
    ogd.program = prog;
    ogd.commandCount = (u32)N;
    ogd.commands = ccds;
    t0 = now_ns();
    MlnObjectGroup ogN = api->CreateGraphicsObjectGroup(dev, &ogd);
    t1 = now_ns();
    double ogNms = (t1 - t0) / 1e6;
    MLV_PROBE_LOG("OG(%d cmd)=%p create=%.3f ms (%.1f ns/cmd)", N, (void*)ogN, ogNms, ogNms * 1e6 / N);
    if (ogN) {
        MlnGraphicsObjectGroupModifier* mods = (MlnGraphicsObjectGroupModifier*)calloc(N, sizeof(*mods));
        MlnGraphicsObjectGroupModifierContent* mcs = (MlnGraphicsObjectGroupModifierContent*)calloc(N, sizeof(*mcs));
        MlnDrawCommand draw2 = { 3, 1, 0, 0 };
        for (int i = 0; i < N; i++) {
            memset(&mcs[i], 0, sizeof(mcs[i]));
            mcs[i].type = MLN_GRAPHICS_OBJECT_GROUP_MODIFIER_TYPE_COMMAND;
            mcs[i].data.draw = &draw2;
            memset(&mods[i], 0, sizeof(mods[i]));
            mods[i].commandIndex = (u32)i;
            mods[i].contentCount = 1;
            mods[i].contents = &mcs[i];
        }
        MlnGraphicsObjectGroupUpdateDescriptor ud;
        memset(&ud, 0, sizeof ud);
        ud.modifierCount = (u32)N;
        ud.modifiers = mods;
        t0 = now_ns();
        MlnStatus ust = api->UpdateGraphicsObjectGroup(dev, ogN, &ud);
        t1 = now_ns();
        double ums = (t1 - t0) / 1e6;
        MLV_PROBE_LOG("OG(%d) update COMMAND status=%d time=%.3f ms (%.1f ns/cmd)", N, (int)ust, ums, ums * 1e6 / N);
        free(mods); free(mcs);
        api->DestroyObjectGroup(dev, ogN);
    }
    free(gcmds); free(ccds);

    // ---- binding update loop (same as compute probe, 3860 draws x 1 UBO) ----
    MlnBindingSlot slot;
    memset(&slot, 0, sizeof slot);
    slot.slot = 0; slot.slotCount = 1;
    slot.type = MLN_BINDING_TYPE_UNIFORM_BUFFER;
    slot.stageFlags = MLN_SHADER_STAGE_VERTEX_BIT | MLN_SHADER_STAGE_FRAGMENT_BIT;
    MlnBindingSlotFlags slotFlag = 0;
    MlnBindingLayoutDescriptor bld;
    memset(&bld, 0, sizeof bld);
    bld.bindingCount = 1; bld.bindings = &slot; bld.bindingFlags = &slotFlag;
    MlnBindingLayout layout = api->CreateBindingLayout(dev, &bld);
    if (layout) {
        MlnBindingSet bs = api->CreateBindingSet(dev, layout, 0);
        if (bs) {
            MlnBindingBufferDescriptor bfd;
            memset(&bfd, 0, sizeof bfd);
            bfd.bufferResource = vb; bfd.offset = 0; bfd.range = 64;
            MlnWriteBindingSet w;
            memset(&w, 0, sizeof w);
            w.dstSet = bs; w.dstBinding = 0; w.bindingCount = 1;
            w.bindingType = MLN_BINDING_TYPE_UNIFORM_BUFFER;
            w.bufferDescriptor = &bfd;
            t0 = now_ns();
            for (int i = 0; i < N; i++) {
                bfd.offset = (MlnDeviceSize)((i & 1) * 16);
                w.bufferDescriptor = &bfd;
                api->UpdateBindingSets(dev, 1, &w, 0, NULL);
            }
            t1 = now_ns();
            double ns = t1 - t0;
            MLV_PROBE_LOG("binding_update %d: %.3f ms (%.1f ns/call)", N, ns / 1e6, ns / N);
        }
    }

    // ---- P1 prototype: real offscreen graphics submit + image->buffer readback ----
    if (og1) {
        MlnGraphicsDataGraphDescriptor ggd;
        memset(&ggd, 0, sizeof ggd);
        ggd.objectGroupCount = 1; ggd.objectGroups = &og1;
        ggd.renderTarget = rt;
        MlnDataGraph gdg = api->CreateGraphicsDataGraph(dev, &ggd);
        MLV_PROBE_LOG("graphics data graph=%p", (void*)gdg);

        MlnPassNodeDescriptor rnode;
        memset(&rnode, 0, sizeof rnode);
        rnode.passId = 1;
        MlnSchedulingGraphDescriptor rsgd;
        memset(&rsgd, 0, sizeof rsgd);
        rsgd.passNodeCount = 1; rsgd.passNodes = &rnode;
        MlnSchedulingGraph rsg = api->CreateSchedulingGraph(dev, &rsgd);
        MLV_PROBE_LOG("render scheduling graph=%p", (void*)rsg);

        if (gdg && rsg) {
            MlnDataGraphSubmitDescriptor dgs;
            memset(&dgs, 0, sizeof dgs);
            dgs.dataGraph = gdg; dgs.passId = 1;
            MlnSchedulingGraphSubmitDescriptor sgs;
            memset(&sgs, 0, sizeof sgs);
            sgs.schedulingGraph = rsg; sgs.dataGraphCount = 1; sgs.dataGraphs = &dgs;
            MlnSubmitDescriptor sd;
            memset(&sd, 0, sizeof sd);
            sd.schedulingGraphCount = 1; sd.schedulingGraphs = &sgs;
            MlnStatus rst = api->QueueSubmit(q, &sd);
            MlnStatus rw = api->QueueWaitIdle(q);
            MLV_PROBE_LOG("render submit=%d waitidle=%d", (int)rst, (int)rw);
        }

        // host-visible readback buffer
        const MlnDeviceSize rbSize = 64 * 64 * 4;
        MlnBufferDescriptor rbd;
        memset(&rbd, 0, sizeof rbd);
        rbd.size = rbSize; rbd.usage = MLN_BUFFER_USAGE_TRANSFER_DST_BIT;
        MlnResource rb = api->CreateBufferResource(dev, &rbd);
        MlnDeviceMemory rmem = MLN_NULL_HANDLE;
        void* rmap = NULL;
        if (rb) {
            memset(&rrd, 0, sizeof rrd); memset(&mr, 0, sizeof mr);
            rrd.resource = rb; api->GetResourceMemoryRequirements(dev, &rrd, &mr);
            mt = 0xFFFFFFFFu;
            for (u32 i = 0; i < mp.memoryTypeCount; ++i) {
                MlnMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
                if ((f & MLN_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & MLN_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
                    (mr.memoryTypeBits & (1u << i))) { mt = i; break; }
            }
            memset(&mad, 0, sizeof mad);
            mad.allocationSize = mr.size; mad.memoryTypeIndex = mt; mad.dedicatedResource = rb;
            rmem = api->AllocateMemory(dev, &mad);
            if (rmem) {
                memset(&bmd, 0, sizeof bmd); bmd.resource = rb; bmd.memory = rmem;
                api->BindResourceMemory(dev, &bmd);
                MlnMemoryMapDescriptor rmm;
                memset(&rmm, 0, sizeof rmm);
                rmm.memory = rmem; rmm.offset = 0; rmm.size = rbSize;
                api->MapMemory(dev, &rmm, &rmap);
            }
        }
        MLV_PROBE_LOG("readback buffer=%p mem=%p map=%p", (void*)rb, (void*)rmem, rmap);

        if (rb && rmap) {
            MlnImageMemoryBarrier imb;
            memset(&imb, 0, sizeof imb);
            imb.srcStageMask = MLN_PROGRAM_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            imb.srcAccessMask = MLN_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            imb.dstStageMask = MLN_PROGRAM_STAGE_ALL_TRANSFER_BIT;
            imb.dstAccessMask = MLN_ACCESS_TRANSFER_READ_BIT;
            imb.oldLayout = MLN_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            imb.newLayout = MLN_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            imb.imageResource = img;
            imb.subresourceRange.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
            imb.subresourceRange.levelCount = 1;
            imb.subresourceRange.layerCount = 1;
            MlnBarrierObjectGroupDescriptor bogd;
            memset(&bogd, 0, sizeof bogd);
            bogd.imageMemoryBarrierCount = 1; bogd.imageMemoryBarriers = &imb;
            MlnObjectGroup bog = api->CreateBarrierObjectGroup(dev, &bogd);
            MLV_PROBE_LOG("barrier OG=%p", (void*)bog);

            MlnBufferImageCopyRegion reg;
            memset(&reg, 0, sizeof reg);
            reg.bufferOrigin = 0; reg.bufferRowLength = 64; reg.bufferImageHeight = 64;
            reg.imageSubresource.aspectMask = MLN_IMAGE_ASPECT_COLOR_BIT;
            reg.imageSubresource.mipLevel = 0; reg.imageSubresource.baseArrayLayer = 0;
            reg.imageSubresource.layerCount = 1;
            reg.imageOrigin.x = 0; reg.imageOrigin.y = 0; reg.imageOrigin.z = 0;
            reg.imageSize.width = 64; reg.imageSize.height = 64; reg.imageSize.depth = 1;
            MlnCopyImageToBufferDescriptor cib;
            memset(&cib, 0, sizeof cib);
            cib.srcImageResource = img; cib.dstBufferResource = rb;
            cib.regionCount = 1; cib.regions = &reg;
            MlnTransferCommandDescriptor tcmd;
            memset(&tcmd, 0, sizeof tcmd);
            tcmd.type = MLN_TRANSFER_COMMAND_TYPE_COPY_IMAGE_TO_BUFFER;
            tcmd.data.copyImageToBufferDesc = &cib;
            MlnTransferObjectGroupDescriptor tod;
            memset(&tod, 0, sizeof tod);
            tod.commandCount = 1; tod.commands = &tcmd;
            MlnObjectGroup tog = api->CreateTransferObjectGroup(dev, &tod);
            MLV_PROBE_LOG("transfer OG=%p", (void*)tog);

            if (bog && tog) {
                MlnObjectGroup tgroups[2] = { bog, tog };
                MlnTransferDataGraphDescriptor tgd;
                memset(&tgd, 0, sizeof tgd);
                tgd.objectGroupCount = 2; tgd.objectGroups = tgroups;
                MlnDataGraph tdg = api->CreateTransferDataGraph(dev, &tgd);
                MlnPassNodeDescriptor tnode;
                memset(&tnode, 0, sizeof tnode);
                tnode.passId = 2;
                MlnSchedulingGraphDescriptor tsgd;
                memset(&tsgd, 0, sizeof tsgd);
                tsgd.passNodeCount = 1; tsgd.passNodes = &tnode;
                MlnSchedulingGraph tsg = api->CreateSchedulingGraph(dev, &tsgd);
                MLV_PROBE_LOG("transfer DG=%p SG=%p", (void*)tdg, (void*)tsg);
                if (tdg && tsg) {
                    MlnDataGraphSubmitDescriptor tdgs;
                    memset(&tdgs, 0, sizeof tdgs);
                    tdgs.dataGraph = tdg; tdgs.passId = 2;
                    MlnSchedulingGraphSubmitDescriptor tsgs;
                    memset(&tsgs, 0, sizeof tsgs);
                    tsgs.schedulingGraph = tsg; tsgs.dataGraphCount = 1; tsgs.dataGraphs = &tdgs;
                    MlnSubmitDescriptor tsd;
                    memset(&tsd, 0, sizeof tsd);
                    tsd.schedulingGraphCount = 1; tsd.schedulingGraphs = &tsgs;
                    MlnStatus tst = api->QueueSubmit(q, &tsd);
                    MlnStatus tw = api->QueueWaitIdle(q);
                    MLV_PROBE_LOG("transfer submit=%d waitidle=%d", (int)tst, (int)tw);
                }
                if (tsg) api->DestroySchedulingGraph(dev, tsg);
                if (tdg) api->DestroyDataGraph(dev, tdg);
            }

            unsigned char* px = (unsigned char*)rmap;
            u32 nonzero = 0, hash = 2166136261u;
            for (u32 i = 0; i < (u32)rbSize; ++i) {
                if (px[i]) nonzero++;
                hash = (hash ^ px[i]) * 16777619u;
            }
            u32 ci = (32 * 64 + 32) * 4;
            MLV_PROBE_LOG("readback center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u) nonzero=%u/%u hash=%08x",
                px[ci], px[ci + 1], px[ci + 2], px[ci + 3],
                px[0], px[1], px[2], px[3], nonzero, (u32)rbSize, hash);
            const char* dumpPath = getenv("LARECOMP_MLN_DUMP_PATH");
            if (!dumpPath || !*dumpPath) dumpPath = "/data/storage/el2/base/haps/entry/files/mln_p1_dump.ppm";
            FILE* df = fopen(dumpPath, "wb");
            if (df) {
                fprintf(df, "P6\n64 64\n255\n");
                for (int y = 0; y < 64; ++y) {
                    for (int x = 0; x < 64; ++x) {
                        const unsigned char* p = px + (y * 64 + x) * 4;
                        fputc(p[0], df); fputc(p[1], df); fputc(p[2], df);
                    }
                }
                fclose(df);
                MLV_PROBE_LOG("dump wrote %s", dumpPath);
            } else {
                MLV_PROBE_LOG("dump open failed %s", dumpPath);
            }
            if (bog) api->DestroyObjectGroup(dev, bog);
            if (tog) api->DestroyObjectGroup(dev, tog);
        }
        if (rsg) api->DestroySchedulingGraph(dev, rsg);
        if (gdg) api->DestroyDataGraph(dev, gdg);
    }

    MLV_PROBE_LOG("done");
    return 0;
}

extern "C" int mln_direct_graphics_probe(void) {
    fprintf(stderr, "[mln] mlngfx begin\n");
    int rc = run();
    fprintf(stderr, "[mln] mlngfx end rc=%d\n", rc);
    return rc;
}