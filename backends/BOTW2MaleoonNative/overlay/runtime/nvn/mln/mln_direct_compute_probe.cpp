// MLN-CONTRACT-021 — compute dispatch 全链探测(2026-09-20,N2 诊断衍生)
// 背景:ICD 路径上 compute OG/DG/SG 创建全部"成功"且无失败日志,但 dispatch 在 GPU 上
// 静默不执行(常量写变体读回仍全 0)。本探针绕过 ICD 直调驱动,同一配方若 PASS 则
// ICD 翻译有 bug,若 FAIL 则是驱动配方/合同问题——决定性二分。
//
// 链:buffer+memory(SSBO)→ ComputeProgram(+1 SPIR-V)→
//     CreateComputeObjectGroup(GROUP_COUNT)→ CreateComputeDataGraph(SEQUENTIAL)→
//     CreateSchedulingGraph(单 pass 节点)→ QueueSubmit(sg+signalTimeline)→
//     WaitForTimelines → host 读回比对。
#include "probe_common.h"
#undef MLV_PROBE_LOG
#define MLV_PROBE_LOG(fmt, ...) do { fprintf(stderr, "[mln] mlnprobe " fmt "\n", ##__VA_ARGS__); } while (0)
#include "ds_test_spv.h"            // +1 compute SPIR-V(glslangValidator vulkan1.0, name="main")

#include <string.h>
#include <stdio.h>
#include <time.h>

#define PROBE_ID "MLN-CONTRACT-021"

static MlnStatus submitCompute(MlnApiTable* api, MlnDevice dev, MlnQueue q,
                               MlnObjectGroup og, u64 passId)
{
    MlnComputeDataGraphDescriptor cgd;
    memset(&cgd, 0, sizeof cgd);
    cgd.objectGroupCount = 1;
    cgd.objectGroups = &og;
    cgd.flags = MLN_COMPUTE_DATA_GRAPH_DESCRIPTOR_SEQUENTIAL_BIT;
    MlnDataGraph dg = api->CreateComputeDataGraph(dev, &cgd);
    if (!dg) return MLN_STATUS_OUT_OF_HOST_MEMORY;

    MlnDataGraphSubmitDescriptor dgs;
    memset(&dgs, 0, sizeof dgs);
    dgs.dataGraph = dg;
    dgs.passId = passId;

    MlnPassNodeDescriptor node;
    memset(&node, 0, sizeof node);
    node.passId = passId;

    MlnSchedulingGraphDescriptor sgd;
    memset(&sgd, 0, sizeof sgd);
    sgd.passNodeCount = 1;
    sgd.passNodes = &node;
    MlnSchedulingGraph sg = api->CreateSchedulingGraph(dev, &sgd);
    if (!sg) { api->DestroyDataGraph(dev, dg); return MLN_STATUS_OUT_OF_HOST_MEMORY; }

    MlnSchedulingGraphSubmitDescriptor sgs;
    memset(&sgs, 0, sizeof sgs);
    sgs.schedulingGraph = sg;
    sgs.dataGraphCount = 1;
    sgs.dataGraphs = &dgs;

    MlnTimeline tl = MLN_NULL_HANDLE;
    MlnTimelineDescriptor tld;
    memset(&tld, 0, sizeof tld);
    if (api->CreateTimeline) tl = api->CreateTimeline(dev, &tld);

    MlnTimelineSubmitDescriptor tsig;
    memset(&tsig, 0, sizeof tsig);
    if (tl) {
        tsig.timeline = tl;
        tsig.value = 1;          // ICD 配方:只填 timeline+value,不填 passIds
    }

    MlnSubmitDescriptor sd;
    memset(&sd, 0, sizeof sd);
    sd.schedulingGraphCount = 1;
    sd.schedulingGraphs = &sgs;
    if (tl) { sd.signalTimelineCount = 1; sd.signalTimelines = &tsig; }

    MlnStatus st = api->QueueSubmit(q, &sd);
    if (st == MLN_STATUS_SUCCESS && tl) {
        u64 v = 1;
        if (api->WaitForTimelines) {
            MlnTimelineWaitDescriptor twd;
            memset(&twd, 0, sizeof twd);
            twd.timelineCount = 1;
            twd.timelines = &tl;
            twd.values = &v;
            api->WaitForTimelines(dev, &twd, 5000000000ull);
        } else {
            probe_tl_poll(api, dev, tl, 1, 5000);
        }
        api->DestroyTimeline(dev, tl);
    }
    api->DestroySchedulingGraph(dev, sg);
    api->DestroyDataGraph(dev, dg);
    return st;
}

static int run(void)
{
    MlnApiTable* api = probe_load_api();
    if (!api) { MLV_PROBE_LOG("SKIP: no api"); return 2; }

    MlnDevice dev = probe_create_device(api);
    if (!dev) { MLV_PROBE_LOG("SKIP: no device"); return 2; }
    // 阶段 3(GPA(dev))之后才有全量符号,entrypoint 检查必须在设备创建之后
    if (!api->CreateComputeProgram || !api->CreateComputeObjectGroup || !api->CreateComputeDataGraph ||
        !api->CreateBufferResource || !api->AllocateMemory) {
        MLV_PROBE_CHECK(PROBE_ID "-entrypoints", 0, "compute/buffer entry missing");
        return 1;
    }
    MlnQueue q = probe_get_queue(api, dev);
    if (!q) { MLV_PROBE_CHECK(PROBE_ID "-queue", 0, "no queue"); return 1; }
    {   // compute 可能需要专用队列:queue0 不生效则试 queue1
        MlnQueue q1 = api->GetDeviceQueue(dev, 1);
        if (q1) { MLV_PROBE_LOG("queue1 available, will try both"); }
    }

    const MlnDeviceSize kBufSize = 512;          // 16 elems ×4B + 余量
    // 1) SSBO buffer
    MlnBufferDescriptor bd;
    memset(&bd, 0, sizeof bd);
    bd.size = kBufSize;
    bd.usage = MLN_BUFFER_USAGE_TRANSFER_SRC_BIT | MLN_BUFFER_USAGE_TRANSFER_DST_BIT |
               MLN_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    MlnResource ssbo = api->CreateBufferResource(dev, &bd);
    MLV_PROBE_CHECK(PROBE_ID "-ssbo", ssbo != MLN_NULL_HANDLE, "CreateBufferResource");

    // 2) memory(host-visible 类型,查 properties 选)
    MlnMemoryRequirements mr;
    memset(&mr, 0, sizeof mr);
    MlnResourceMemoryRequirementsDescriptor rrd;
    memset(&rrd, 0, sizeof rrd);
    rrd.resource = ssbo;
    api->GetResourceMemoryRequirements(dev, &rrd, &mr);
    MlnGpuMemoryProperties mp;
    memset(&mp, 0, sizeof mp);
    api->GetGpuMemoryProperties(dev, &mp);
    u32 mt = 0xFFFFFFFFu;
    for (u32 i = 0; i < mp.memoryTypeCount; ++i) {
        MlnMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((f & MLN_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & MLN_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
            (mr.memoryTypeBits & (1u << i))) { mt = i; break; }
    }
    MlnDeviceMemory mem = MLN_NULL_HANDLE;
    if (mt != 0xFFFFFFFFu) {
        MlnMemoryAllocateDescriptor mad;
        memset(&mad, 0, sizeof mad);
        mad.allocationSize = mr.size;
        mad.memoryTypeIndex = mt;
        mad.dedicatedResource = ssbo;
        mem = api->AllocateMemory(dev, &mad);
    }
    MLV_PROBE_CHECK(PROBE_ID "-memory", mem != MLN_NULL_HANDLE, "AllocateMemory(host-visible)");

    MlnBindResourceMemoryDescriptor bmd;
    memset(&bmd, 0, sizeof bmd);
    bmd.resource = ssbo;
    bmd.memory = mem;
    MLV_PROBE_CHECK(PROBE_ID "-bind", api->BindResourceMemory(dev, &bmd) == MLN_STATUS_SUCCESS, "BindResourceMemory");

    // 3) 初值 0..15(map 写入)
    MlnMemoryMapDescriptor mm;
    memset(&mm, 0, sizeof mm);
    mm.memory = mem; mm.offset = 0; mm.size = kBufSize;
    void* m = NULL;
    u32* init = NULL;
    if (api->MapMemory(dev, &mm, &m) == MLN_STATUS_SUCCESS && m) {
        init = (u32*)m;
        for (u32 i = 0; i < 16; ++i) init[i] = i;
        // 写后 flush(排除 host→device 可见性缓存问题)
        if (api->FlushMappedMemoryRanges) {
            MlnMappedMemoryRangeDescriptor rng;
            memset(&rng, 0, sizeof rng);
            rng.memory = mem; rng.offset = 0; rng.size = kBufSize;
            api->FlushMappedMemoryRanges(dev, 1, &rng);
        }
    }
    MLV_PROBE_CHECK(PROBE_ID "-init", init != NULL, "map+init 0..15");

    // 4) binding layout(binding 0 = storage buffer, compute stage)→ program interface → compute program
    MlnBindingSlot slot;
    memset(&slot, 0, sizeof slot);
    slot.slot = 0;
    slot.type = MLN_BINDING_TYPE_STORAGE_BUFFER;
    slot.slotCount = 1;
    slot.stageFlags = MLN_SHADER_STAGE_COMPUTE_BIT;
    MlnBindingSlotFlags slotFlag = 0;
    MlnBindingLayoutDescriptor bld;
    memset(&bld, 0, sizeof bld);
    bld.bindingCount = 1;
    bld.bindings = &slot;
    bld.bindingFlags = &slotFlag;
    MlnBindingLayout layout = MLN_NULL_HANDLE;
    if (api->CreateBindingLayout && api->CreateProgramInterface) {
        layout = api->CreateBindingLayout(dev, &bld);
    }
    MLV_PROBE_CHECK(PROBE_ID "-layout", layout != MLN_NULL_HANDLE, "CreateBindingLayout(SSBO compute)");

    MlnProgram prog = MLN_NULL_HANDLE;
    MlnResourceBindingSets rbs;
    memset(&rbs, 0, sizeof rbs);
    if (layout) {
        MlnProgramInterfaceDescriptor pid;
        memset(&pid, 0, sizeof pid);
        pid.bindingLayoutCount = 1;
        pid.bindingLayouts = &layout;
        MlnProgramInterface pi = api->CreateProgramInterface(dev, &pid);
        MLV_PROBE_CHECK(PROBE_ID "-interface", pi != MLN_NULL_HANDLE, "CreateProgramInterface");

        MlnShaderDescriptor shd;
        memset(&shd, 0, sizeof shd);
        shd.sourceSize = ds_test_comp_spv_size;
        shd.source = ds_test_comp_spv;
        MlnShaderStageState stage;
        memset(&stage, 0, sizeof stage);
        stage.stage = MLN_SHADER_STAGE_COMPUTE_BIT;
        stage.shaderDescriptor = &shd;
        stage.name = "main";
        MlnComputeProgramState pstate;
        memset(&pstate, 0, sizeof pstate);
        pstate.stage = stage;
        pstate.programInterface = pi;
        prog = api->CreateComputeProgram(dev, MLN_NULL_HANDLE, &pstate);
        MLV_PROBE_CHECK(PROBE_ID "-program", prog != MLN_NULL_HANDLE, "CreateComputeProgram(+1)");
        if (pi && !prog) api->DestroyProgramInterface(dev, pi);

        // BindingSet:binding 0 → ssbo(内容链:shader 读的正是这个 buffer)
        MlnBindingSet bset = MLN_NULL_HANDLE;
        if (prog && api->CreateBindingSet) {
            bset = api->CreateBindingSet(dev, layout, 0);
            MLV_PROBE_CHECK(PROBE_ID "-bset", bset != MLN_NULL_HANDLE, "CreateBindingSet");
            if (bset && api->UpdateBindingSets) {
                MlnBindingBufferDescriptor bfd;
                memset(&bfd, 0, sizeof bfd);
                bfd.bufferResource = ssbo;
                bfd.offset = 0;
                bfd.range = 64;                          // 16 elems ×4B
                MlnWriteBindingSet w;
                memset(&w, 0, sizeof w);
                w.dstSet = bset;
                w.dstBinding = 0;
                w.bindingCount = 1;
                w.bindingType = MLN_BINDING_TYPE_STORAGE_BUFFER;
                w.bufferDescriptor = &bfd;
                api->UpdateBindingSets(dev, 1, &w, 0, NULL);
                MLV_PROBE_LOG("binding set updated (SSBO -> binding 0)");
                if (api->UpdateBindingSets) {
                    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
                    for (int bi = 0; bi < 4000; bi++) {
                        bfd.offset = (MlnDeviceSize)((bi & 3) * 16);
                        w.bufferDescriptor = &bfd;
                        api->UpdateBindingSets(dev, 1, &w, 0, NULL);
                    }
                    clock_gettime(CLOCK_MONOTONIC, &t1);
                    double ns = ((double)(t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec));
                    MLV_PROBE_LOG("bench binding_update_4000 %.3f ms (%.1f ns/call)", ns / 1e6, ns / 4000.0);
                    bfd.offset = 0; w.bufferDescriptor = &bfd;
                    api->UpdateBindingSets(dev, 1, &w, 0, NULL);
                }
            }
        }
        // 存活存储:OG 描述符引用 bset,须活到 CreateComputeObjectGroup 之后
        static MlnResourceBindingSets rbs;
        memset(&rbs, 0, sizeof rbs);
        rbs.firstSet = 0;
        rbs.bindingSetCount = 1;
        rbs.bindingSets = &bset;
    }

    if (prog && init) {
        // 5) compute OG:一条 GROUP_COUNT 命令
        MlnComputeGroupCount gc;
        gc.groupCountX = 1; gc.groupCountY = 1; gc.groupCountZ = 1;   // 16 threads
        MlnComputeCommand cc;
        memset(&cc, 0, sizeof cc);
        cc.type = MLN_COMPUTE_COMMAND_TYPE_GROUP_COUNT;
        cc.data.groupCount = &gc;
        MlnComputeCommandDescriptor ccd;
        memset(&ccd, 0, sizeof ccd);
        ccd.command = &cc;
        MlnComputeObjectGroupDescriptor od;
        memset(&od, 0, sizeof od);
        od.program = prog;
        od.bindingSet = &rbs;            // 挂 BindingSet(缺它驱动可能静默丢弃 OG)
        od.commandCount = 1;
        od.commands = &ccd;
        MlnObjectGroup og = api->CreateComputeObjectGroup(dev, &od);
        MLV_PROBE_CHECK(PROBE_ID "-og", og != MLN_NULL_HANDLE, "CreateComputeObjectGroup");
        {
            struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
            int made = 0;
            for (int oi = 0; oi < 1000; oi++) {
                MlnObjectGroup tn = api->CreateComputeObjectGroup(dev, &od);
                if (tn) { made++; api->DestroyObjectGroup(dev, tn); }
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            double ns = ((double)(t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec));
            MLV_PROBE_LOG("bench compute_og_create_destroy_1000 %.3f ms (%.1f ns/og, made=%d)", ns / 1e6, ns / 1000.0, made);
        }

        if (og) {
            MlnStatus st = submitCompute(api, dev, q, og, 1);
            MLV_PROBE_CHECK(PROBE_ID "-submit", st == MLN_STATUS_SUCCESS, "QueueSubmit(compute sg+dg)");
            if (st == MLN_STATUS_SUCCESS) {
                api->QueueWaitIdle(q);
                int ok = 1;
                for (u32 i = 0; i < 16; ++i)
                    if (init[i] != i + 1) { ok = 0; break; }
                char note[128];
                snprintf(note, sizeof note, "got[0..3]=%u,%u,%u,%u expect 1,2,3,4%s",
                         init[0], init[1], init[2], init[3], ok ? "" : "  <- MISMATCH");
                MLV_PROBE_CHECK(PROBE_ID "-readback", ok, note);
            }
            api->DestroyObjectGroup(dev, og);
        }
        api->DestroyProgram(dev, prog);
    }
    if (mem) api->FreeMemory(dev, mem);
    if (ssbo) api->DestroyResource(dev, ssbo);
    if (api->DestroyDevice) api->DestroyDevice(dev);
    probe_verdict(g_failures ? "FAIL" : "PASS");
    return 0;
}

extern "C" int mln_direct_compute_probe(void)
{
    fprintf(stderr, "[mln] mlnprobe begin\n");
    int rc = run();
    fprintf(stderr, "[mln] mlnprobe end rc=%d failures=%d\n", rc, g_failures);
    return rc;
}
