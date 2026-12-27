> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/%E9%A9%AC%E8%89%AFGPU%E4%B8%8E%E9%B8%BF%E8%92%99%E7%89%B9%E6%80%A7%E4%BC%98%E5%8C%96.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# 马良 GPU 与鸿蒙特性优化（backlog，排在最后）

> 建立：2026-12-26。定位：**等「画面正确 + 性能基线达标（R-10）」之后才启动**的加分项清单（超分 / VRS / 插帧 / 光追 / 系统级加速）。现在只记录方案与依赖，**不排期、不动代码**。
> 关联：`doc\主线复盘与下阶段方案-2026-12-26.md`（Phase 8）、`doc\主线任务书.md` §5 R-10（性能）、`doc\MLN是什么.md`。

## 0. 为什么排在最后

- 这些能力是「在正确画面上做乘法」：画面还缺草/有缺口/色偏时做超分或插帧，只会把错误放大、把定位变难。
- 性能是前提：MLN 游戏内当前 ~7.6 fps（NVN ~28 fps，R-10 未查）；底座帧时间没降下来之前，超分/插帧的收益无法公平评估。
- 光追是独立渲染课题（BVH、材质改写、降噪），成本最高、收益最不确定，放最后只做 POC。

**启动门槛（全满足才开工）**：
1. 主线缺草/遗迹缺口/HUD/色偏等画面问题清零或明确 defer；
2. MLN 游戏内按段 fps ≥ NVN（R-10 关闭）；
3. 设备能力探测清单已产出（见 §4）。

## 1. 我们手里的「落点」

MLN 栈是自研的，这些特性都有明确的插入点：

| 落点 | 在哪 | 能做什么 |
|---|---|---|
| present 链 | `mln_vk.c` `mlnVkPresent` / `vk_mln_present_image`（GENERAL→SHADER_READ_ONLY + blit + letterbox） | 超分、插帧、HDR tone、合成层 |
| render target 尺寸 | `vk_begin_render` / RT 建立；游戏内部分辨率（注意游戏自身 p3 等降分辨率 pass） | 内部分辨率缩放（超分的前半段） |
| pass 级命令 | `vk_draw` / `mln_lower`（每个 pass / draw 的状态都可见） | 自适应 VRS、subpass shading、按 pass 开关 |
| shader 编译 | `mln_shader.c`（Maxwell→GLSL→SPIR-V） | RT 材质改写、注入超分/重建参数 |
| 相机/深度/法线 | 命令缓冲的 cb、G-buffer pass（p22 深度/法线）、view/proj | 插帧的运动矢量/重投影、RT 的相机与几何信息 |

## 2. 候选特性清单（backlog）

| 编号 | 特性 | 来源 | 解决什么 | 依赖 / 约束 | 优先级 |
|---|---|---|---|---|---|
| G-1 | **上机能力探测**（SysCap + XEG 扩展枚举） | XEngine Kit | 先知道这台机器支持啥 | `SystemCapability.Graphic.XEngine`；Vulkan 用 `HMS_XEG_EnumerateDeviceExtensionProperties`，GLES 用 `HMS_XEG_GetString`；仅 Maleoon GPU | 最先（门槛之一） |
| G-2 | **超分：空域 GPU 超分**（`HMS_XEG_CreateSpatialUpscale` / `CmdRenderSpatialUpscale` / `Destroy`；或 `SpatialUpscaleParameter` / `RenderSpatialUpscale`） | XEngine Kit | 降内部分辨率 + 放大输出；推荐倍率 1.2–1.5× | 在 present 前接；内部分辨率可配；可先用自研/FSR 类兜底 | **最高** |
| G-3 | **超分：时域 AI 超分**（`XEG_temporal_upscale`）/ 空域 AI 超分（GPU+NPU，`HMS_XEG_NeuralUpscaleParameter` / `RenderNeuralUpscale`） | XEngine Kit | 更高倍率（时域 1.25–2.0×）、更好画质 | 需要历史帧/运动信息（jitter/MV）；AI 超分有「不支持 NativeBuffer 外部纹理」的限制（以文档为准）；NPU 协同功耗 | 高（G-2 之后） |
| G-4 | **自适应 VRS**（`XEG_adaptive_vrs`） | XEngine Kit | 低对比区域降着色率，省 GPU | 需要把 VRS 接进对应 render pass；画质需对比验收 | 中 |
| G-5 | **Subpass Shading** / **HPS 高性能着色器** / **控显分离** | XEngine Kit | TBDR/Forward+ 降带宽；折叠屏交互 | 需按文档查本机支持；控显分离与渲染无关，可延后 | 中/低 |
| G-6 | **插帧 / 超帧** | 系统「游戏渲染加速服务 Graphics Accelerate Kit」超帧（内插/外插）或自研 | 30→60 / 60→120 的流畅度 | 文档写支持 Phone/Tablet（6.1.0(23) 起 TV），**PC/2in1 是否支持待核实**；自研需 MV/光流+深度+每帧多画一帧、增加延迟、HUD 要分离不能插 | 中（G-2 之后评估） |
| G-7 | **ABR 自适应 Buffer 分辨率** | Graphics Accelerate Kit | 按 GPU 负载动态调 Buffer 分辨率稳帧 | 只支持单 Buffer；需结合各 pass GPU 负载选重负载 pass；PC 可用性待核实 | 中 |
| G-8 | **OpenGTX（LTPO 动态帧率）** | Graphics Accelerate Kit | 按场景/触控/自适应控刷新率 | 需要 LTPO 屏；PC 端看是否支持 | 低 |
| G-9 | **光追：RT 阴影 / AO**（`XEG_rt_shadow_ao`，VisibleMask，FERT 求交加速 + 时空域降噪） | XEngine Kit（HarmonyOS 6.0.0(20) 起） | 替换/增强现有阴影与 AO | **需硬件支持 `VK_KHR_acceleration_structure`、`VK_KHR_ray_query`**（上机查）；要建 BLAS/TLAS、改光照 shader、接降噪 | 低（只做 POC） |
| G-10 | **光追：RT 反射**（`XEG_rt_reflection`） | XEngine Kit | 水面/金属真实反射（补 SSR 短板） | 同上；可只对水面/金属材质做 | 低（POC） |
| G-11 | **光追：RTGI**（`XEG_rtgi`，DDGI / NNGI） | XEngine Kit | 动态漫反射全局光照 | 同上 + 端云结合；移动端最重 | 最低/不做 |

## 3. 分层路线（真的开工时按这个顺序）

- **G-1 探测（1 次真机，半小时）**：读 SysCap / 枚举 XEG 扩展，把返回的特性列表存 `doc\` 或 `work\cli\` 证据（本机到底有没有超分/VRS/RT）。
- **G-2 超分（第一件做）**：present 前接空域 GPU 超分（XEG 优先，不行自研），内部分辨率可配；验收：1080p 输出下的帧时间对比 + 紧裁画质对照（hy4flash 可出图）。
- **G-3 VRS / subpass shading**：按 pass 逐项开，画质/帧率双验收。
- **G-4 插帧**：先查系统超帧在 PC/2in1 是否可用；否则评估自研（延迟、HUD 分离、伪影）。
- **G-5 光追 POC**：只选一个效果（建议 RT 阴影/AO 或水面 RT 反射），算清 GPU 成本/功耗，不值就记录并放弃（写 `doc\失败经验.md`）。
- **G-6 系统级其余项**（ABR/OpenGTX）：视 PC 支持情况接入。

## 4. 开工时要做的事（备忘）

1. 设备能力探测：SysCap 查询 `SystemCapability.Graphic.XEngine`；`HMS_XEG_EnumerateDeviceExtensionProperties` 输出全量特性名（对照 `XEG_*_EXTENSION_NAME`：`XEG_temporal_upscale`、`XEG_adaptive_vrs`、`XEG_rt_shadow_ao`、`XEG_rt_reflection`、`XEG_rtgi` 等）。
2. 确认 Vulkan 侧 XEG 接入方式（`HMS_XEG_*` 与 Vulkan command buffer 的配合；文档示例）。
3. 记录每个新特性的 env 开关（默认关，可 A/B），并遵守纪律：先计数/量化再下结论（F-047）、按段算帧率（F-045）。
4. 超分/插帧/RT 的验收都要有「同场景、同站位、同口径」的 NVN/MLN/开关前后对照图与数字，进 `doc\实验记录.md`。

## 5. 风险与纪律

- **红线不变**：链路不掺 NVN；NVN 后端不能改坏；不改 `exec.c`/`device.c`/`rpcompat.c`/`upstream`。
- 超分/插帧是「乘法」不是「加法」：先有正确且够快的底座，否则收益无法评估、问题也难定位。
- 光追不要过度投入：移动端算力/功耗墙 + BOTW 非 RT 时代资产，预期只做「部分效果 POC」。
- 所有 XEG/加速服务能力都以**本机实测支持列表**为准，文档支持范围不等于 MateBook Pro S（PC/2in1）一定支持。

## 6. 参考

- XEngine Kit 简介：https://device.harmonyos.com/cn/docs/apiref/harmonyos-guides/xengine-kit-introduction
- XEngine Kit 开发详解（超分倍率/能力范围）：https://developer.huawei.com/consumer/cn/blog/topic/03230509861486219
- 空域 GPU 超分：https://developer.huawei.com/consumer/cn/doc/harmonyos-guides/xengine-kit-gpu-spatial-upscaling
- 光线追踪阴影和环境光遮蔽：https://device.harmonyos.com/cn/docs/apiref/harmonyos-guides/xengine-kit-rt-shadow-and-ao
- 光线追踪反射开发详解：https://developer.huawei.com/consumer/cn/blog/topic/03230509936450219
- XEngine 扩展特性名表：https://developer.huawei.com/consumer/cn/doc/harmonyos-references/xengine-kit-xengine
- 游戏渲染加速服务（超帧/ABR/OpenGTX）：https://device.harmonyos.com/cn/docs/apiref/harmonyos-guides/graphics-accelerate-overview
