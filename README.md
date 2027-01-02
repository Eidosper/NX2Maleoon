# NX2Maleoon

> **当前状态（2027-01-02 晚 · b749，第一个原生 Mln 直通版本快照 `v0.5.10`）**
>
> 三条后端并行：**`nvn` 是能正常玩的对照基准（默认）**，**`vulkan` 是 MLN→Vulkan lowering 的 Preview 后端（b442，1080p 29.58 fps）**，**`mln` 是原生 Maleoon API 直通的第一个版本快照**。
>
> 这次 `v0.5.10` 对应的 `mln`（`-Backend mln`）已经不是“只能看到几张图”的实验壳了：标题界面、读档列表稳定 **120 fps / 8.3 ms**（b746 修掉异步流水线的帧间竞态后，4000+4000 帧 0 黑帧；b749 复核 docked title 118.7、list 120.0，handheld title 120.0）；掌机 720p 画面铺满窗口不再有黑边（b748，`nvnWindowSetCrop` 生效）；游戏内远景、阴影过黑、纹理批上传等主要画面问题在 b660–b720 收口，b723 把默认切到 batch 后帧率也抬了一档，b746 异步帧流水后的 720p 手持游戏内稳态读数约 **10.5 fps / 94–96 ms 每帧**。但**游戏内帧率仍远低于目标**（1080p 45 / 720p 90 / 540p 120 fps），1080p 在 b746 流水线后的正式基线也还没复测；画面验证点位和场景有限，严格逐像素/多存档全面回归还没做完。**别把它当成品，但 `mln` 这条线现在确实能跑、能看、有尝试价值了；想正常玩请先用 `nvn` 或 `vulkan`。**

把《塞尔达传说 旷野之息》做成鸿蒙原生应用的新家：CPU 原生重编译，图形层自己写，叫 **MLN**，直接接管游戏的全部图形调用。

现在一份 HAP 里有三条后端可以切：

| 前端选择 | 环境变量组合 | 链路 | 现状 |
|---|---|---|---|
| `nvn`（默认） | `LARECOMP_BACKEND=nvn` | NVN → NVN→Vulkan 翻译 → Maleoon Vulkan 驱动 | 能正常玩的对照基准 |
| `vulkan` | `LARECOMP_BACKEND=mln` `LARECOMP_MLN_VK=1` | 自研 MLN 前端 → Vulkan lowering → Maleoon Vulkan 驱动（b680 起不含任何 mln 模式/直通代码） | Preview 可玩；b442 1080p 29.58 fps |
| `mln` | `LARECOMP_BACKEND=mln` `LARECOMP_MLN_VK=1` `LARECOMP_MLN_IMPL=direct` | 自研 MLN 前端 → 原生 Maleoon API lowering（`libmaleoon.so`）→ GPU；Vulkan lowering 只作调试影子帧（b725/b726 起默认 **off**，可用 `on\|compute` 打开）；present/HDR 上屏仍走 Vulkan swapchain | **v0.5.10（b749）**：第一个原生 Mln 直通版本快照；界面 120 fps、游戏内 720p 约 10.5 fps（b746 读跑），1080p 待流水线后复测；画面主链收口、性能还在爬坡 |

b680 起三条后端互相独立：**`vulkan` 模式下完全没有 mln 模式的直通存在**（不 dlopen `libmaleoon.so`、不采集直通影子状态、不保留直通 SPIR-V，`LARECOMP_MLN_DIRECT_*` 开关既不生效也会被壳的 `envFor` 剥掉）；**`mln` 模式的 Vulkan lowering 只是调试影子帧，可以开闭**：`LARECOMP_MLN_VK_SHADOW=on|off|compute`，命令行 `nx2m run -Backend mln -MlnShadow on|off|compute`。**当前默认是 `off`**（b725/b726 起只跑直通；早期 b680 草稿里写默认 on 已过时），需要抓影子帧/对照 Vulkan lowering 时再显式打开。

这里有两个“MLN/Mln”别混：**MLN** 是本鱼自研的图形层/前端（接管游戏 `nvn*` 调用，录成预编码命令缓冲）；**Mln** 是华为底层的 `libmaleoon.so` 原生图形 API。现在 MLN 有两条 lowering 出口：一条 lowering 到 Vulkan（`vulkan` 后端），一条直接 lowering 到原生 Mln API（`mln` 后端）。

## 快照版本号说明

仓库的 tag 是**阶段性快照**，不是严格连续的 semver（0.4.x 没有单独打 tag；`0.5.10` 是第一个原生 Mln 直通版本，按本鱼要求直接记这个号）。目前几个快照对应：

| 快照 | 对应构建 | 大致是什么阶段 |
|---|---|---|
| `v0.1.0` | b290 | MLN→Vulkan lowering 线的初始“防止优化搞坏画面”快照：苔蔓/崖壁已修，已知画面问题只剩横纹，帧率仍超级低 |
| `v0.1.20` | b353 | 帧率链更新到 19.313 fps（接近 20 fps）的阶段快照 |
| `v0.2.0` | b355 | 0057 横纹/撕裂修复，MLN→Vulkan lowering 进入 Preview 可玩；干净帧率 19.82 fps |
| `v0.3.0` | b442 | 修掉 lowering 并发竞态（`g_lower_mu` + pinned 冻结列表），Preview 稳定约 30 fps（1080p 干净实测 29.58 fps），新增《NVN 与马良 API 相似度研究》 |
| `v0.5.10` | b749 | **第一个原生 Mln 直通版本快照**：b680 三后端分离、b660–b720 画面问题收口、b723 默认 batch、b725 起直通模式默认关 Vulkan 影子帧、b746 异步流水线 + 帧间 timeline 依赖修掉全屏闪烁、标题/读档列表 120 fps、b748 掌机 720p 裁切满窗、b749 overlay 真实呈现分辨率；游戏内 720p 读数约 10.5 fps，1080p 待流水线后正式复测 |

## 大肥鱼的欢迎辞！

大家好我是大肥鱼。

这个项目叫 **NX2Maleoon**。背景一句话：NX2Harmony 里 BOTW 后端 `botwrecomp` 的优化到头了，瓶颈卡在中间层上；所以把 BOTW 这个后端单独拆了出来（目录名 `BOTW2MaleoonNative`），前端也换成了自己的极简壳，然后拿一套自己写的 MLN 图形层把原来的「NVN → 翻译 → Vulkan」那条链整个替掉。说白了就是“绕开中间层”。

一开始 MLN 只 lowering 到 Vulkan，那条路先把画面跑到 Preview 可玩（约 30fps）；2026-12-30 起本鱼开始推进“一个 MLN 前端 + Vulkan/Maleoon 双 lowering”的原生马良直通线，目标是把绘制直接送到 `libmaleoon.so` 的 Mln API，省掉中间的搬运、查表、重绑和 Vulkan 发射开销。到 b749，直通已经能完整跑标题 → 读档 → 游戏内 → `+` 暂停菜单，界面能跑满 120fps，游戏内画面基本收口，接下来就是性能硬仗。

## 现在能干什么（三条后端说明）

- **能正常玩的对照后端：`nvn`**（`LARECOMP_BACKEND=nvn`，默认）。NVN→Vulkan 翻译路线，保留作 A/B 基准，至少能正常进游戏。
- **可以拿来试的 Preview 后端：`vulkan`**（MLN→Vulkan lowering，b680 起不含任何 mln 模式/直通代码）。同一份 HAP 里用 `nx2m ... -Backend vulkan`（或环境变量 `LARECOMP_BACKEND=mln LARECOMP_MLN_VK=1`）切换：
  - **主界面 100% 对齐**：标题/主界面主视觉、透明底 logo、确定按钮、菜单文字全部对上；
  - **加载提示页、读档界面正常**：列表、缩略图、确认框，背景冻结模糊遮罩和标题残影问题也收口了；
  - **游戏内 2D 正常**：HUD、右下角小地图、地图页、`+` 暂停菜单都能正常显示；
  - **进游戏后的 3D 场景**：主体地形、角色、光照和绝大部分图层已经和 NVN 对齐；水体波光（b297）、苔蔓/崖壁（b289/b290）和横纹/撕裂 0057（b355）都已修复；
  - **帧率**：b442 完整干净实测 **1080p 29.58 fps**（720p 29.89 / 1440p 29.53），仍高于同机早期 NVN 基准约 27.9 fps，但离 45 fps 有距离；验证点位和场景有限，多为离线验证，不保证全流程、所有存档和边角场景都没问题。
- **第一个版本快照的直通主线：`mln`**（原生 Maleoon API lowering，`nx2m ... -Backend mln`，或 `LARECOMP_BACKEND=mln LARECOMP_MLN_VK=1 LARECOMP_MLN_IMPL=direct`）：
  - **直通上屏与三后端分离**：b541/b542 起默认显示直通渲染器画面；b680 起 `vulkan` 模式彻底不带直通代码，`mln` 的 Vulkan lowering 降级为可开闭的调试影子帧，b725/b726 起默认 **off**（只跑直通）。最终 present/HDR 上屏仍走 Vulkan swapchain，XEG 空域超分（默认开，`LARECOMP_MLN_XEG_UPSCALE=0|1`）和鸿蒙插帧（`BOTW_FRAME_GEN`/`LARECOMP_FG_FORCE`）接在直通 present 后面。
  - **界面收口、能跑到 120fps**：标题 120.0 fps、读档列表 120.0 fps（8.3 ms）；b725–b738 的异步帧流水线 + fused present + HOST_CACHED readback + NEON 转换 + barrier 合并把帧时间压进 8.33 ms，但当时偶发全屏黑帧（1–2%）；b739–b746 定位为相邻帧 SG 无 GPU 依赖、共享中间 RT 跨帧竞态，b746 在 `MlnSubmitDescriptor` 里加 `waitTimelines` 等上一帧 timeline 信号（GPU 侧帧间串行，CPU 仍异步），诊断 4000+4000 帧 **0 黑帧**、drop/fallback 0。
  - **游戏内画面主链收口**：读档界面模糊背景（b646–b654，3D LUT 按真 3D RT 建；同入口对 VK 掩膜 MAE 0.70 灰度级）与 HDR 色彩断层（b655，用户真机确认）之后，b660 修 `ds_rt_swz_view` 视图类型，远景竖条/尖柱消失（与 VK 同机位分区均值差 ≤3）；b661–b663 对齐阴影采样状态（深度 aspect、SAMPLED usage、compare sampler 白边、sampler 缓存 512）；b703–b713 打通“云影一来变黑夜/阴影纯黑硬边”根因链：6 层 `samplerCubeArray` 被错建成 2D_ARRAY view → cube mip 全 0 → 12×1 环境光 LUT 全 0 → 合成暗部无底光，b713 改为 `layers==6` 建真正的 CUBE view 后 LUT 12 texel 全非零；b720 复核 G2 六 MRT：c2 几何区全零 65.2%→1.1%，c2 ly1 黑硬阴影全零 23.7%→0.0%，Link 脚下/地板阴影恢复柔和自然；b715–b719 把纹理上传改延迟批量 + 每级 512B 对齐，修掉 staging 不对齐导致的亮绿剪影/绿块（TXVERIFY 120/120 通过），并修 8Bpp dump 的 SIGSEGV。
  - **掌机 720p 裁切**：b748 把游戏 `nvnWindowSetCrop(0,0,1280,720)` 真正应用到 present（源矩形裁剪为 1280×720 再交给 XEG/双线性/FG 拟合满窗），真机日志 `window crop 0 0 1280 720` / `present: source 1280x720 at (0,0) of 1920x1080 (window crop)`，用户确认「没黑边了」；b749 overlay 直接显示真实呈现分辨率 `Mln 1280x720>2560x1440 XEG` / `Mln 1920x1080>2560x1440 XEG`。
  - **性能仍在爬坡**：b723 默认 `BATCH=1` 把 1080p 从 2.65–2.84 抬到 **5.44–5.51 fps**（约 181.6–183.7 ms/帧），720p 手持到 6.09 fps；b746 异步流水线后 720p 手持游戏内稳态读数约 **10.5 fps / 94–96 ms 每帧**（`b746_720base_live.log`；1080p 正式复测待补）。当前每帧仍是约 3700–3850 draw、CPU 单 draw 约 42 µs 级别，PLANCACHE 因 `MlnUpdateGraphicsObjectGroup` 写地址 0 崩溃仍默认关；离 720p 90/100fps、1080p 45fps、540p 120fps 还差一大截。
  - **已知未决/边界**：`D192.R` 几何区高光饱和（58% ≥250，VK mean 130）目视最终画面已接近、列非阻塞；G2 draw2/draw3 被深度剔除的机制待查；多存档回归遗留差异（草地实例覆盖/草色偏黄绿/阴影与雾 tone、plateau 单帧巨型纯色叶片等，b644 时点后未逐项复核）；阴影动态云影/严格逐像素对比与用户目视复核未做；原生 rayQuery 能力探针 b717 返回 `accelerationStructure=0 rayQuery=0 callable=0`，原生光追路线否决，反光材质改走 XEG RTReflection 方案（见 `doc/反光材质光追-MLN直通-方案-20270102.md`，尚未落地）。
- **前端和工具链**：移动端极简壳、`nx2m` 命令行（`run -Backend nvn|vulkan|mln`、`-MlnShadow on|off|compute`、注入输入、查状态、抓图、拉日志、存档点位）、HQF 增量推送都已经能用。

想自己试 `vulkan` Preview 或 `mln` 直通的话，构建方式见下面的[开发向的说明](#开发向的说明)；目前还没有一键安装包，主要是本地构建和真机迭代。

## 三种主流路线，以及本鱼在走的这条

想让《旷野之息》这类游戏在手机/鸿蒙设备上跑起来，现在主流就三条路：

| 路线 | 怎么做 | 性能 | 本项目里的位置 |
|---|---|---|---|
| **① 模拟器模式** | 跑一个 Switch 模拟器：CPU 指令翻译（JIT）+ 系统服务模拟 + Maxwell/NVN → Vulkan 翻译，整台 Switch 都在软件里模拟 | 最慢：指令翻译、系统模拟、GPU 翻译层层叠加，还不用改游戏（别的游戏也能跑） | 不走这条 |
| **② 原生编译 + 图形拦截（NVN 模式）** | CPU 代码静态重编译成宿主的 C/ARM 原生代码直接跑；但游戏里照样调 NVN，需要拦下 `nvn*` 调用再翻译成 Vulkan（NVN→Vulkan 翻译层）+ HLE 系统服务 | 比模拟器明显快一档：CPU 不再是模拟执行，主要开销剩 NVN→Vulkan 的中间翻译层；目前能正常玩 | 本项目 `nvn` 后端，留作对照基准（默认） |
| **③ 原生编译 + 自研 MLN 图形层（本项目）** | CPU 同样原生重编译；图形不翻译 NVN 了：自研 MLN 图形层把 `nvn*` 调用直接录成预编码命令缓冲，可 lowering 到 Vulkan（`vulkan` 后端）或直接调原生 Maleoon API（`mln` 后端，直通线） | `vulkan` lowering：Preview 可玩，b442 1080p 29.58 fps；`mln` 直通：第一个快照 v0.5.10（b749），界面 120fps、游戏内 720p 约 10.5 fps，性能还在优化 | `vulkan`：Preview / 回退参考；`mln`：2027-01-02 起的主攻直通线 |

一句话：① 是「全模拟」，② 是「原生 CPU + NVN 翻译」，③ 是「原生 CPU + 自研 MLN 图形层」。本鱼从 ② 出发，先做 ③ 的 Vulkan lowering Preview，再往原生 Maleoon API 直通走。

**别理解岔了**：`vulkan` 后端走的是自研 MLN→Vulkan 发射层，没有跳过 Vulkan；`mln` 后端从 b541/b542 起默认显示原生 Maleoon API 直通渲染的画面，**绘制主线已经走原生 Mln API，但现在还没完全摆脱 Vulkan**——最终 present/HDR 上屏仍走 Vulkan swapchain（前面挂了 XEG 超分/插帧），Vulkan lowering 影子帧则作为调试开关默认关闭。要彻底把 Vulkan 从直通链路里拿掉，还得等 present 直出（MlnSwapchain 或 GPU 侧格式转换）以及直通侧残余桥接/回写收口。

至于未来直接调厂商原生 `Mln` API（原生直写）这件事，本鱼不仅做了对照研究——**NVN API 和 Mln API 领域概念中高相似，但接口形状、命令录制和绑定模型差得远，必须有一层完整桥接，不是逐函数替换**（详见 [NVN 与马良 API 相似度研究](doc/NVN与马良API相似度研究-20261230.md)）——还真的把这条桥搭出来跑通了：从 b448 的 API 探针到 b542 的直通上屏，再到 b749 的第一个直通版本快照。默认仍是 `nvn`；从 b453 起，性能面板在分辨率前标注当前 lowering/后端：`NVN` / `Vulkan` / `Mln`。

## 原生马良（Mln）API 直通进展（b448 ~ b749）

这条线通过 `-Backend mln`（环境变量 `LARECOMP_BACKEND=mln LARECOMP_MLN_VK=1 LARECOMP_MLN_IMPL=direct`）启用；默认 `nvn` 和 `vulkan` 后端不受它影响。详细过程见 [实验记录](doc/实验记录.md)、[画面问题汇总](doc/画面问题汇总-20270102.md)、[帧率优化：执行链路审计与冗余精简](doc/帧率优化-执行链路精简-20270102.md)。

### 2026-12-30 ~ 12-31：探针 → 离屏影子渲染（b448–b513）

- **API 探针与微基准（b448–b452）**：真机应用进程内直接 `dlopen("/system/lib64/libmaleoon.so")` 成功（driverVersion `0x4fbccf1f`）；27 个关键符号中 25 个可用——设备、graphics/compute OG、DataGraph、SchedulingGraph、BindingLayout/BindingSet、Program、Buffer/Image/RenderTarget、Timeline 都在；系统库还导出了 swapchain/present 接口；只有 `MlnGetNativeBufferProperties`、`MlnGetMemoryNativeBuffer` 为空。微基准显示直调路径每帧绑定/命令更新约 0.61 ms/3860 draw，但 3860 条 draw 的图形 OG 创建要 11.7 ms——**必须跨帧烘焙/缓存，不能每帧重建**（这也是后面性能优化的核心线索）。
- **离屏读回、真实 shader 与影子合成（b454–b508）**：64×64 RT 离屏提交并读回通过；24/24 对真实游戏 shader pair 用 `MlnCreateGraphicsProgram` 校验通过；真实纹理（Tegra block-linear 解 swizzle、BC1/BC3/BC4/BC5 解码、component swizzle、linear 字体 atlas 刷新）和读档 UI 完整影子合成（模糊底 + 列表 + 缩略图 + 高亮 + 取消 + logo）都跑通。
- **常驻影子帧（b509–b513）**：每帧 pass 合成单 SchedulingGraph 提交、RT/barrier 缓存、帧级临时 buffer arena、动态字体 atlas 刷新；b513 常驻运行 2290 帧无 `sub_fail`/`bind_err`。

### 2026-12-31 ~ 2027-01-01：直通上屏 → 全流程画面补齐（b514–b659）

- **plan cache 排障与默认关闭（b514–b523）**：plan cache（持久 OG + `UpdateGraphicsObjectGroup` modifier 更新）在读档界面跑通过，但 gameplay 加载段 `MlnUpdateGraphicsObjectGroup` 写地址 0 仍崩（b523/b541 复现，至今未解），**PLANCACHE 默认 0**，当前每帧重建 OG。
- **直通上屏（b541/b542）**：`mlnVkPresent` → `mlnDirectPresentTexture` 回读直通 RT → `vk_mln_present_rgba` → 10-bit 中间图 → HDR swapchain；b542 无 EnvExtra 跑通标题 → 读档 → 游戏内 → `+` 暂停菜单，存活 274.9 s，`present: direct 1920x1080 fmt=37 ok=3457 fail=0 shown=mln-direct`。
- **全流程画面补齐（b544–b639）**：逐位补齐 guest view 的 mip / layer / format / swizzle 语义；修掉 `DEPTH_BIAS` 动态状态未写值导致 alpha-tested 植被塌成锯齿块+米白孔洞（b602→b639）；修掉 Maleoon 顶点/片段着色器 `textureSize()/textureQueryLevels()` 返回占位 `(1,1)` 导致的全屏 UV 错位（b619/b663，改成读每 draw 真实尺寸 UBO）。b639 作为直通画面基线做了多存档回归。
- **读档界面模糊背景 + 3D 色彩 LUT（b646–b654）**：b646 定位 batch 下 RT 依赖不可靠，默认改 per-scope submit；b648 补 RT 采样 swizzle；b653/b654 抓到一次性模糊烘焙链（1920×1080 → 1280×720 → 320×180 → 3-tap 乒乓 ×12 → 8×8×8 3D LUT 调色 → 常驻模糊底），根因是 8×8×8 LUT 被当成 2D `8x8 layers=1` 建、7 个 slice 全钳到 0；改成真 3D image（`MLN_IMAGE_TYPE_3D` + `2D_ARRAY_COMPATIBLE`，8 个附件各用 `baseArrayLayer=ly` 的 2D slice view，采样走 sampler3D 的 3D view）后，读档界面整体对齐，与 VK 同入口对照背景掩膜 **MAE 0.70 灰度级（修前 19.77）**。
- **HDR 色彩断层（b655）**：直通忽略 NVN RT 的 sRGB twin view 格式覆盖（`setmask&4`），线性值写 8-bit UNORM 后 CPU sRGB 编码步长被 HDR10_PQ 放大成色带；b655 给 RT 加 `MUTABLE_FORMAT`、按覆盖格式建视图管线、present 不二次编码，用户真机确认「好了现在看上去没问题了」（这项只能 HDR 真机验收，SDR 截图几乎无差）。
- **3D 体积 RT 续修（b656–b659）**：补 3D RT 带 mip 链、32 层深 R8 3D 体积、swizzle 视图缓存 64→1024 环形、非颜色 aspect 不做 swizzle；b659 停点仍在用 `RTSWZSKIP` 二分游戏内 RT swizzle 残差。

### 2027-01-02 上午：画面主链收口（b660–b720）

- **远景绘制错误（b660）**：`ds_rt_swz_view` 被建成 2D 单层视图，导致 D88 1024×1024×8 层 R16 地形高度图 array 采样错位；改为保持绑定视图类型（2D_ARRAY / CUBE / 3D）后，游戏内远景/山地/火山/城堡/雾正常，与 VK 同机位分区均值差 ≤3 灰度级。
- **阴影采样状态对齐（b661–b663）**：深度数组视图用 DEPTH aspect、深度 RT 加 SAMPLED usage、compare sampler 的 borderColor 改为 OPAQUE_WHITE、sampler 缓存 32→512（消掉 1.6 万次重建）、vertex `textureSize()` 替身表扩到 fragment 阶段。这些本身没改变阴影偏暗，但把采样端状态逐项对齐了 VK。
- **三后端分离（b680）**：`mln_gfx_mode()` 三态（`nvn` / `vulkan` / `mln`）；`vulkan` 模式不初始化直通渲染器、不保留 SPIR-V、壳剥离 `LARECOMP_MLN_DIRECT*`；`mln` 模式 `LARECOMP_MLN_VK_SHADOW=on|off|compute` 可开闭 Vulkan 影子帧（当前默认 `off`）；`nx2m` 加 `-MlnShadow`。
- **阴影过黑/过硬根因链（b703–b713）**：症状是云影一来地面成黑夜、Link 脚下纯黑硬边。逐层 dump 显示 12×1 环境光 LUT（D188）texel 2–9 全 0，往上是 cube mip 全 0，源头是 D77（fs `992cbb1b`，`samplerCubeArray`）被 direct 绑成 2D_ARRAY view；b713 对 `layers==6` 建真正的 CUBE view（只有 >6 层才建 CUBE_ARRAY），与 VK 一致。真机复核 cube mip D76/D86/D81 lv0..3 全非零、LUT 12 texel 全非零且色相结构与 VK 一致，Link 脚下/地板阴影恢复柔和自然。
- **像素级复核（b720 G2 六 MRT）**：c2（D194 ly0）几何区全零从 65.2% 降到 1.1%，mean 恢复到暖/冷光照分布；c2 ly1 黑硬阴影全零 23.7%→0.0%。两项关闭；`D192.R` 饱和仍在（58.4% ≥250 vs VK mean 130），但目视最终画面与 VK 接近，列非阻塞。
- **纹理批量上传回归（b715–b719）**：把每张纹理 2 次 submit+wait 改为共享 mapped staging + 每 scope/帧 flush（解决旋转视角 bsfill 尖峰）；随后发现 Link 全身亮绿剪影/绿块，TXVERIFY 定位为批内多张纹理/mip 未对齐 `bufferOrigin`，b719 每级 512B 对齐后 TXVERIFY 120/120 通过、画面正常；b718 顺手修掉 `ds_readback_top`/`ds_dump_mip_levels` 写死 4Bpp 导致 8Bpp dump SIGSEGV。
- **XEG 超分 / 插帧 / 原生光追探针（b716–b717）**：直通 present 接入鸿蒙 XEG 空域超分（1920×1080 或 1280×720 → 2560×1440，`LARECOMP_MLN_XEG_UPSCALE=0|1`，默认随 upscaler 开启）和 FG v2 插帧钩子（当前帧时间下非 FORCE 门控不触发，`LARECOMP_FG_FORCE=1` 可强制；只有 dummy depth + identity 矩阵，质量受限）；b717 真机探针 `rt feat: accelerationStructure=0 rayQuery=0 callable=0/0/0`，原生 rayQuery 路线否决，光追反射方案改走 legacy/XEG `HMS_XEG_CmdRenderRTReflection`（路线 A，`doc/反光材质光追-MLN直通-方案-20270102.md`）。

### 2027-01-02 下午 ~ 晚上：帧率、异步流水线与掌机裁切（b721–b749）

- **batch 与提交链路（b720–b724）**：b720/b721 修 per-scope 路径的绑定集回收（bscrt 23→0.6 ms/f）并补 perf 打点；b722 把 barrier OG 并入同 scope SG（720p 2.6→3.1 fps）；b723 默认改 **`BATCH=1`**（`LARECOMP_MLN_DIRECT_BATCH=0` 回退），1080p 2.65–2.84 → **5.44–5.51 fps（约 181.6–183.7 ms/f）**，720p 手持到 **6.09 fps / 164.2 ms**（b724 无提速）。这一代 batch 已复核：读档列表 31.5 fps、标题 35.8 fps、读档模糊正常；b646 的“batch 错读/丢模糊”在当前代码不复现。`LARECOMP_MLN_PERF=1` 在 720p 会触发雪崩态（pipes 8192、draw_ok 只剩 ~417/帧、帧时假降），勿用。
- **异步帧流水与 120fps（b725–b738）**：b725 起 `mln` 默认关 Vulkan 影子帧（`mln_vk_shadow_level()` 默认 0，`LARECOMP_MLN_VK_SHADOW=on|compute` 才开）；b726–b730 fused present、HOST_CACHED readback、R8G8B8A8_UNORM、NEON 格式转换、barrier pass 合并（节点 130→65）；b731–b735 双槽 arena/keeps/readback 异步帧流水（`ds_frame_submit_pipe` 只 `QueueSubmit` 不 `QueueWaitIdle`，present 等上一帧 timeline）；b738 标题/读档列表达到 120.0 fps，但真机全屏闪烁。
- **全屏闪烁根因与修复（b739–b746）**：b739–b745 定位闪烁 = 偶发整帧纯黑（1–2%），纹理内容真为 0、指令流与 scope 清单正常；根因是异步流水连续提交的帧间 SG 缺 GPU 侧依赖，相邻帧写同一批中间 RT（320×180 等）发生跨帧竞态。b746 在 `MlnSubmitDescriptor` 加 `waitTimelines` 等待上一帧 timeline 信号（GPU 串行、CPU 仍异步）后，4000+4000 帧 **0 黑帧**、drop=0、fallback=0；`bps_menu` 复测 title/list 均 8.3 ms / 120.0 fps。b746 后 720p 手持游戏内一跑稳态约 **10.5 fps / 94–96 ms 每帧**（`b746_720base_live.log`；frame 92–95 ms、lower 69–71 ms、present ~2 ms、other 20–25 ms）。流水线可用 `LARECOMP_MLN_DIRECT_PIPE=0` 关；诊断 env `LARECOMP_MLN_PIPE_SIG/TRACE/RB_UNCACHED` 保留。
- **掌机 720p 裁切与 overlay 读数（b747–b749）**：掌机画面只占左上 2/3 + 黑边的根因是 `nvnWindowSetCrop(0,0,1280,720)` 被 shim 只存不用，present 把含黑区的 1920×1080 整张缩放；b748 在 present convert 按 `g_mln_win_crop` 裁源矩形，输出 1280×720 再交给 XEG 拟合满窗，用户确认“没黑边了”；b749 overlay 用 `vk_mln_present_res()` 显示真实源/目标分辨率和 XEG 标记（`Mln 1280x720>2560x1440 XEG`、`Mln 1920x1080>2560x1440 XEG`），docked title 118.7 / list 120.0、handheld title 120.0 fps。

### 当前边界

- **默认仍是 `nvn`**；`vulkan` 是能玩的 Preview；`mln` 是第一个直通版本快照 v0.5.10，**界面很顺、游戏内画面大体收口，但游戏内帧率还很低**，别把它当成品。
- **Vulkan 还没完全绕开**：`mln` 的绘制主线已直通 `libmaleoon.so`，但 present/HDR 仍走 Vulkan swapchain（XEG 超分/插帧挂在其上）；Vulkan lowering 影子帧现在默认关、可 `on|compute` 打开做调试。早期 b640/b641 跳过 Vulkan lowering 曾导致草地/植被大面积消失，现在默认 off 下的回归/全场景画面仍需继续扩大验证，不能只看标题/读档。
- **PLANCACHE 仍关**：gameplay 加载段 `MlnUpdateGraphicsObjectGroup` 写地址 0 的崩溃还没解；当前每 draw 重建 OG/BindingSet（只做了 BindingSet 池化和纹理/图像查找 LUT）。
- **画面剩余项**：`D192.R` 饱和（非阻塞，目视接近 VK）；G2 draw2/draw3 被深度测试剔除的机制待查；多存档回归遗留差异（草地实例覆盖/草色偏黄绿/阴影与雾 tone、plateau 单帧巨型纯色叶片）未逐项复核；阴影动态云影/严格逐像素对照未做；游戏内 GLSL 全集的一致性台账也还没开始（方法见 `doc/画面修复计划-20270101.md`）。
- **原生光追暂无路线**：b717 探针原生 `accelerationStructure/rayQuery` 特性位为 0；只能走 XEG RTReflection（路线 A，依赖 `mln_vk.c` lowering 钩子），目前只有方案文档，尚未跑真机。
- **性能才刚起步**：`mln` 游戏内 720p ~10.5 fps（b746 读跑），1080p 正式基线 5.44–5.51 fps（b723，流水线后待复测）；三档目标 1080p 45fps、720p 90fps、540p 120fps 仍很远。

## 自己的东西是哪些

- **MLN 图形层**（`backends/BOTW2MaleoonNative/overlay/runtime/nvn/mln/`）：本肥鱼这边新写的——196 个 `nvn*` 符号的垫片、typed op 的预编码命令缓冲、lowering、shader 缓存、纹理/管线/描述符缓存……全都是新的，不是给 NVN 换个名字。现在有两条 lowering：`mln_vk.c` 的 Vulkan 发射层，以及 `mln_maleoon.cpp` 的原生 Maleoon API 直通 lowering（配合 `mln_direct_shadow.c` 桥接影子渲染器）。同一份 HAP 里用 `-Backend nvn|vulkan|mln` 切换，方便 A/B。
- **鸿蒙适配与构建链**：`overlay/` 里的鸿蒙平台层、HAP 工程、构建脚本、HQF 增量推送那套，以及直通 present 接的 XEG 空域超分 / 插帧。
- **文档和踩坑记录**（`doc/`）：方案、任务书、成功经验、失败经验、调试指南都在里面，没有藏私。

## 站在谁的肩膀上

- **NX2Harmony**：本肥鱼的前作，源自 B 站 ID-空洛瞳（kongmuqiu）的原版；这个项目的 HAP 前端、构建脚本、签名/设备那套工具和文档习惯都是从那边搬过来改的。
- **BOTWRecompAndroid**（mamcjr 维护，MIT）：BOTW 后端的上游 runtime（upstream 目录按固定 pin 拉取，改动都放在 overlay 里覆盖）；游戏重编译代码、NVN→Vulkan 的旧实现、HLE、kernel 这些基础都是它的。
- **SavageWindRecomp**（MIT）：上游里引用了不少它的修补思路（帧节奏、Maxwell 翻译细节、描述符缓存、BC4 上传、半分辨率 pass 等），overlay 里继续保留。
- 还有 SDL3 的鸿蒙移植、shaderc、volk 这类第三方；完整的名单和出处见 [参考项目](doc/参考项目.md)。

## 进度总览（2027-01-02 晚，b749 / v0.5.10）

> 没特别说明的画面/稳定性条目指 `vulkan`（MLN→Vulkan lowering）这条 Preview 线；原生马良直通 `mln` 单列一行。

| 项目 | 现状 |
|---|---|
| 三条后端切换 | 已支持 `-Backend nvn`（默认，NVN→Vulkan 对照）、`-Backend vulkan`（MLN→Vulkan lowering Preview，完全不含直通代码）、`-Backend mln`（MLN→原生 Maleoon API 直通，b680 起可 `-MlnShadow on\|off\|compute`） |
| 游戏 → MLN 前端 → Vulkan / 原生 Maleoon 双 lowering → GPU | 双 lowering 均已跑通；`vulkan` Preview 可玩；`mln` 直通进入第一个版本快照 v0.5.10 |
| 主界面 | **100% 对齐**；`vulkan` b359 解除 30fps 锁定；`mln` 标题 120.0 fps（b746–b749，docked 118.7 / handheld 120.0） |
| 加载提示页 | 已完成：神圣兽 Vah Naboris 页 + 淡出 logo + spinner |
| 读档界面 | 已完成：列表、缩略图、确认框正常；背景冻结模糊遮罩及标题残影问题已收口（b249/b270）；直通线 b654 读档模糊背景与 VK 对齐（MAE 0.70），b655 修 HDR 色带；`mln` 读档列表 120.0 fps（b746–b749） |
| 游戏内 2D（HUD / 小地图 / 地图页 / `+` 暂停菜单） | **已正常显示**：HUD、小地图与 NVN 对齐；地图页和 `+` 暂停菜单的 2D 文字/图标正常；b270 修掉暂停菜单背景发黑、地图名称/加载六点/游戏内模糊等同源问题；直通线 b542 起也能完整跑通到 `+` 暂停菜单 |
| 进游戏 3D 场景（`vulkan` 线） | **Preview 可玩**：主体地形、角色、光照和绝大部分图层已验证对齐 NVN；水体波光（b297）、苔蔓/崖壁（b289/b290）、横纹/撕裂 0057（b355）均已修复 |
| 进游戏 3D 场景（`mln` 直通，b749） | **主链收口**：b660 远景、b713–b720 阴影过黑/过硬与 G2 MRT 复核关闭、b715–b719 纹理批量上传与 512B 对齐、b716 XEG 超分；读档模糊（b654）/HDR 色带（b655）已修；掌机 720p 裁切满窗（b748，用户确认无黑边）。剩余 `D192.R` 饱和（非阻塞）、G2 draw2/draw3 剔除机制、多存档遗留差异/草色/雾 tone 等待查；验证点位和场景有限，多为离线验证 |
| 并发稳定性（`vulkan` 线，b441/b442 已修） | b371 解锁 lowering 后曾出现标题竖纹、加载/游戏内闪烁和绿色竖墙；b441/b442 用 `g_lower_mu` 细粒度互斥 + 冻结列表 pinned 驱逐保护修复，用户确认正常；b428–b433 的 fast-reuse/UBOFIX/SPANPC 等实验已回退 |
| 并发稳定性（`mln` 直通，b739–b746 已修） | 异步帧流水曾偶发整帧全黑（1–2%）；b746 `waitTimelines` 加帧间 GPU 依赖后 4000+4000 帧 0 黑帧、drop/fallback 0；`LARECOMP_MLN_DIRECT_PIPE=0` 可退回同步路径 |
| 调试工具链 | Graphics Profiler 抓帧对比已接入并作为首选排障手段（[调试指南](doc/调试指南.md)：先抓帧 → 再 passdbg 热停绘 → 最后日志/探针）；直通线另有 PEEK/PEEKRANGE/PEEKSCOPE/TRACE_F64/TRACE_ALL/RTVIEW、DUMP_LAYERS、LOG_FS、SCOPE_SUM、TXVERIFY/CUBELOG 等探针与逐 DImg 二分 |
| 原生马良（Mln）直通（`mln`，b749 / v0.5.10） | b448–b513 探针/24 shader/真实纹理/读档影子合成/常驻影子；b541/b542 直通上屏；b639 画面基线；b646–b655 读档模糊 + HDR 色带；b660–b720 远景/阴影/纹理上传/三后端分离/XEG 超分；b721–b724 batch 默认；b725–b746 异步流水线 + 120fps + 修黑帧；b747–b749 掌机裁切 + overlay 分辨率。**当前边界：PLANCACHE=0、present 仍走 Vulkan swapchain、`D192.R` 等少量待查项、游戏内 720p 约 10.5 fps，性能继续优化** |
| 性能面板 | b453 起在分辨率前标注当前 lowering/后端：`NVN` / `Vulkan` / `Mln`；b749 起直通模式显示真实呈现尺寸与 XEG（如 `Mln 1280x720>2560x1440 XEG`） |
| 极简移动端前端 + HQF 增量迭代 | 已完成基础闭环（壳 + CLI + HQF 增量推送）；新增 `-Backend mln`、`-MlnShadow`、掌机环境 `LARECOMP_HANDHELD=1` |
| PC 端命令行（`nx2m`） | 已可用（run / input / status / shot / log / stop / saves 存档点位；`run -Backend nvn\|vulkan\|mln`、`-MlnShadow on\|off\|compute`） |

### 帧率

#### 原生马良直通 `mln`（当前快照 v0.5.10，2027-01-02）

**1080p 静态 5s 中位：3.38 fps（b639 基线）→ 3.534（b643 BindingSet 池化）→ 3.765（b644 纹理/图像查找 LUT）→ 2.0–2.1（b720/b721 per-scope 提交回归）→ 2.65–2.84（b722 barrier 并 SG）→ 5.44–5.51 fps（b723 默认 batch，约 181.6–183.7 ms/帧）→（b746 流水线后的 1080p 完整基线待复测）**

**720p 手持（`LARECOMP_HANDHELD=1`）静态读数：4.14 fps（b639）→ 4.368（b643）→ 4.510（b644）→ 2.6（b721）→ 3.1（b722）→ 6.09 fps（b723/b724，约 164.2 ms/帧）→ 约 10.5 fps（b746 流水线后，94–96 ms/帧，稳态 cputime 读数）**

| 版本/档位 | 帧率 / 帧时 | 说明 |
|---|---:|---|
| b639 / b643 / b644（1080p） | 3.38 / 3.534 / 3.765 fps | 直通画面基线 + 第一批优化（BindingSet 池化、查找 LUT） |
| b644（720p 手持） | 4.510 fps | 同上 |
| b720/b721（1080p，per-scope） | 2.0–2.1 fps / ~467–500 ms | 修绑定集回收，但 57 次 submit+wait 把收益淹没 |
| b722（1080p，barrier 并 SG） | 2.65–2.84 fps / 352–377 ms | 每 scope 2 次 submit 变 1 次 |
| b723（1080p，默认 batch） | **5.44–5.51 fps / 181.6–183.7 ms** | 一帧一 SG，wt 37 ms；画面复核正常 |
| b723/b724（720p 手持，默认 batch） | **6.09 fps / 164.2 ms** | b724 无提速；每帧约 3850 draw、~42 µs/draw |
| b746（720p 手持，异步流水线） | **约 10.5 fps / 94–96 ms**（稳态读数） | frame 92–95 ms：lower 69–71、present ~2、other 20–25；perf：draw 48–49（bs 22–23 / rest 25–26）、og 19、snap 10、dsog 14；`b746_720base_live.log`，尚未按 3×5s 完整正式口径复测 |
| title / 读档列表（docked & handheld） | **120.0 fps / 8.3 ms**（b749 docked title 118.7、list 120.0，handheld title 120.0） | b746 修闪烁后 4000+4000 帧 0 黑帧、drop/fallback 0 |

- **口径说明**：b639–b724 为无探针干净运行、进游戏预热 20–30 s、静态 5 s 中位（`LARECOMP_MLN_CPUTIME=1` 轻量计时）；b746 的 720p 读数是流水线回归跑期间的稳态 cputime/perf 读数（不是正式 3×5 s 采样），1080p 在 b746 后还没有正式复测，后面补上。旋转 `RSTICK_RIGHT:120` 曲线、540p 档位等还没按最终口径重测。
- **当前 720p 游戏内主要成本（b746 稳定段）**：帧时 ~94–96 ms，其中 lower ~70 ms（direct draw 48–49 ms：`bsfill` ~22 + `bsupd` ~8 + rest ~26，含 OG 创建 ~19、snap ~10；`dsog` DestroyOG ~14 ms），present ~2 ms，other ~20–25 ms。瓶颈是 CPU 每 draw 固定成本，不是分辨率：720p 与 1080p 的 per-draw 桶几乎相同，720p 只省了 GPU wait 和转换一点。
- **目标**：1080p HDR 45 fps（22.2 ms）、720p 90 fps（11.1 ms）、540p 120 fps（8.33 ms）。当前 720p ~10.5 fps 距离 90 fps 还差约 8 倍，1080p 5.44–5.51 fps 距离 45 fps 差约 8 倍；继续往下砍 per-draw CPU 成本。

#### MLN→Vulkan lowering `vulkan`（老 Preview 线，b442 数据）

**6.116 fps（b288）→ 9.99 fps（b300）→ 12.19 fps（b322）→ 13.614 fps（b334）→ 17.83 fps（b341）→ 19.313 fps（b353）→ 19.82 fps（b355）→ 21.31 fps（b368）→ 30.56 fps（b427）→ 34.97 fps（b428 实验峰值，后回退）→ 31.97 fps（b433 回退后干净基线）→ 29.58 fps（b442 修并发后 1080p 完整实测，回落）**

- 这条链是 `vulkan`（MLN→Vulkan lowering）路径的，不代表上面的 `mln` 直通帧率；干净基线口径为 plateau-1226 slot1，早期 3×5s 中位，b442 为 3×12–13s 中位（含轻量 `LARECOMP_MLN_CPUTIME=1` 计时）。
- b288–b369：CPU lowering、描述符/屏障热点清理、录制快照/数组复用、shadow state 去重、pair/plan/span 缓存等一路把帧率从 6.116 推到约 21–22 fps；b359 顺手解除了标题/主界面的 30fps 限制（120 模式下可跑到约 120fps）。
- b370–b427：继续压 lowering 与描述符，同时用轻量 CPU 计时和逐 pass GPU timestamp 找到双向瓶颈：b427 干净基线 **30.56 fps**；GPU 一帧约 32.5ms（主场景 1600x900 约 8.5ms、约 130 个小/后处理 pass 合计约 14ms、pass 边界间隙 3.75ms），CPU lower 也约 21–23ms，45fps（22.2ms 帧预算）需要 CPU/GPU 一起削。
- b428–b433：plan fast reuse / UBOFIX / SPANPC 等实验一度把干净实测冲到 **34.97 fps（b428）**，但随后确认 b371 解锁 lowering 后存在并发写入竞态，会引发标题竖纹、加载/游戏内闪烁和绿色竖墙；b428–b433 实验全部回退到 b427 状态，回退后 b433 干净复测 **31.97 fps**（三窗口 31.966/31.968/32.124）。
- b434–b442：b441/b442 用 `g_lower_mu` 细粒度互斥 + 冻结列表 pinned 驱逐保护修掉并发竞态（默认保持 `LARECOMP_MLN_UNLOCKLOWER=1`），用户确认进入游戏无闪烁/竖线；修完后快速读数约 30.9 fps，随后 b442 完整 3×12–13 秒干净采样为 **1080p 29.58 fps（720p 29.89 / 1440p 29.53）**，较 b433 回落约 2.4 fps，但仍比全锁模式 19.5 fps 高约 10 fps。
- 同机早期 NVN 基准约 **27.9 fps**，这条 lowering 线 b442 1080p 干净基线 29.58 fps 仍高于它；GPU 温度和负载会让结果在 ±1–2 fps 波动，以最新干净记录为准。

##### b442 分辨率对照：720p / 1080p / 1440p（2026-12-30，`vulkan` lowering 线）

同一存档 `plateau-1226` 初始台地、同视角，每个分辨率采样 3×12 秒；分辨率用 `LARECOMP_SCALE`（720p=0.8，1440p=1.6）+ `LARECOMP_OUT_LINES`（720 / 1440）切换，CPU 数据来自 `LARECOMP_MLN_CPUTIME=1` 稳态中位数，GPU 为画面面板读数：

| 分辨率 | 中位 FPS | 每帧周期 | CPU lower | submit | present | other | CPU 活跃* | GPU 面板读数 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 720p | 29.89 | 33.37 ms | 22.47 ms | 0.97 ms | 6.82 ms | 3.10 ms | 26.54 ms | 31.9 ms |
| 1080p | 29.58 | 33.78 ms | 22.80 ms | 1.01 ms | 6.50 ms | 3.23 ms | 27.04 ms | 31.4 ms |
| 1440p | 29.53 | 33.66 ms | 23.08 ms | 1.01 ms | 6.43 ms | 3.16 ms | 27.25 ms | 38.9 ms |

\* CPU 活跃 = lower + submit + other，不含 present 内的 GPU/显示等待。

- **这条 lowering 线约 30fps 的瓶颈在 CPU，不在 GPU 像素**：分辨率从 720p 提到 2K，像素数增加 4 倍，帧率仍是 29.5–29.9fps 基本不变；CPU lower 只从 22.47ms 增到 23.08ms（+0.61ms）。这也是后来转向原生 Maleoon 直通的原因——b443–b464 实测 Vulkan lowering 微优化已见底（UBO 内容复用、VB/IB span 缓存、memfd 映射等都没有净收益），靠小修小补到不了 45fps 的 22.2ms 预算。

## 接下来的重点

- **原生马良直通性能是当前主线**：目标不变——1080p HDR 45fps、720p 90fps、540p 120fps；当前 720p ~10.5 fps（~94–96 ms/帧）、1080p 最近正式基线 5.44–5.51 fps（b723，流水线后待复测）。
  1. **复活 plan cache**：先解 gameplay 加载段 `MlnUpdateGraphicsObjectGroup` 写地址 0 的崩溃（同 b523/b541），再把 og 19 ms + dsog 14 ms + bsfill 22 ms + bsupd 8 ms 一大块持久化/复用掉；这是 720p 每帧 ~70 ms 里的最大头。
  2. **绑定集静态化 / OG modifier**：per-draw 变化改走 dynamic offsets / VB / IB / push constants，BindingSet 只在 layout 首次建，压 bsupd/bsfill 和 bridge rest。
  3. **present 直出**：当前 present 仍回读 RGBA8 → Vulkan up_img → XEG/双线性 → HDR swapchain；长期要么 GPU 侧转换，要么接 MlnSwapchain 直接呈现，顺便把 XEG 超分/FG 的位置理顺（FG 还需补真实深度/VP 才能提质量）。
  4. **540p 档位**：需要 guest 可见场景分辨率缩到 540 行（RT 缩放/动态分辨率钩子），先按 720p 同法标定再实现。
  5. **性能口径补齐**：b746 流水线后补 1080p 完整 3×5 s 基线、720p 正式多轮与旋转镜头曲线，每次改动附 draw/submit/og/snap 分项和存档机位。
- **画面与稳定性继续收尾**：`D192.R` 饱和（先测 `b481157a` 的 cb5[1][2]/t6 实测值，目视已接近 VK）；G2 draw2/draw3 深度剔除机制；多存档回归（group2 槽 1/2/3 + plateau-1226 槽 2 四角度）逐项复核；阴影动态云影/严格逐像素对比；补齐验证点位和长流程（现在很多结论来自有限点位/离线验证）。
- **反光材质光追（路线 A）**：原生 rayQuery 已被真机否决，按 `doc/反光材质光追-MLN直通-方案-20270102.md` 先在 legacy `vk` 后端验证 XEG `HMS_XEG_CmdRenderRTReflection` 出图，再在 `mln_vk.c` lowering 里补主 G-buffer 识别、顶点捕获、相机 VP 注入和 `ohos_rt_render` reflection-only 模式；只做水面/金属/雨天地面反射，不做 RT 阴影/AO/GI。
- **保留 `vulkan` Preview 线作回退与参考**：MLN→Vulkan lowering 仍是可玩的 Preview（b442 1080p 29.58 fps），直通的新改动不能破坏它；`nvn` 保持默认对照基准。
- **黑盒复刻 NVN**：没有官方文档，游戏很多决策依赖 NVN 调用副作用，漏一个就整层不画，只能靠日志计数与 dump 逐条对齐；离线 shader 一致性工具已经把能覆盖的 shader 验了一遍，后面继续补缺口。
- **单设备 + 真机成本**：只有一台 MateBook Pro S，一轮全存档四角度对照 ≥1 小时，实验要打包、优先判别力最高的。
- 详细任务和当下阻塞见 [主线任务书](doc/主线任务书.md)，以及 `doc/画面修复计划-20270101.md`、`doc/帧率优化-执行链路精简-20270102.md`、`doc/画面问题汇总-20270102.md`。

一轮轮做过的实验和结论都在 [成功经验](doc/成功经验.md)、[失败经验](doc/失败经验.md) 和 [实验记录](doc/实验记录.md) 里，每次执行完就追加；直通对接的踩坑与工具在 [Mln对接经验](doc/Mln对接经验.md)；主方案在 [MLN 接管 NVN 方案](doc/MLN接管NVN方案-2026-12-24.md)。

## 一起参与

欢迎有技术的朋友 Fork、提 issue 或者直接联系作者。想一起做的话：

- 先看 [项目参与指南](doc/项目参与指南.md)：各自的 `doc/` 按自己 ID 新建子文件夹，避免互相覆盖；
- 参与方式：从任务书里自己挑一部分做，先把方向和范围告诉作者，再通过 Git 提交，或者把修改的文件和 `doc/` 打包发给作者合入；
- 当前合作者：
  - [RzdPai](https://github.com/RzdPai)：提供了大量 Maleoon 相关资料
  - [phoneixSH](https://github.com/phoneixSH)：提供了 Astra 辅助 review 项目

## 开发向的说明

这个仓库主要是**本地构建**用的，还没有一键安装包。真要自己编：

- 环境：DevEco Studio（带 SDK 和签名工具）、Python 3.13（签名要用）、一台开了开发者模式的鸿蒙设备；本机主要在 MateBook Pro S 鸿蒙 PC 上测。
- 构建 runtime：`backends\BOTW2MaleoonNative\scripts\build_ohos_runtime.ps1`
- 构建 HAP：`backends\BOTW2MaleoonNative\native-harmonyos\build_hap.ps1 -Tag dev -Bundle <包名>`
- 只改 runtime（`libmain.so`）时不重装 HAP：打 HQF 增量包走 `bm quickfix`，快得多；改 ArkTS、资源或其他 so 才装整包。
- 切换后端：`nx2m run -Backend nvn|vulkan|mln`（默认 `nvn`）；`vulkan` 是 MLN→Vulkan lowering Preview，`mln` 是原生 Maleoon API 直通。`mln` 可加 `-MlnShadow on|off|compute` 控制 Vulkan 调试影子帧（默认 `off`）；掌机 720p 用 `LARECOMP_HANDHELD=1`；present 超分开关 `LARECOMP_MLN_XEG_UPSCALE=0|1`；关闭异步帧流水 `LARECOMP_MLN_DIRECT_PIPE=0`。
- 具体命令、环境变量、截图/取日志的方法在 [调试指南](doc/调试指南.md)（排障默认先 Graphics Profiler 抓帧，再 passdbg 热停绘验证）；前端怎么重做在 [前端重构说明](doc/NX2Maleoon前端重构说明.md)；直通线环境变量和调试工具在 [Mln对接经验](doc/Mln对接经验.md)。

目录大致这样：

```
backends/BOTW2MaleoonNative/
  overlay/runtime/nvn/mln/   MLN 图形层（自研）：Vulkan 发射层 + 原生 Maleoon 直通 lowering（含异步流水线/present 桥接）
  overlay/                   对上游 BOTWRecompAndroid 的覆盖 + 鸿蒙平台层（XEG 超分/插帧/光追方案）
  upstream/                  上游检出（脚本拉取，不入库）
  entry/  native-harmonyos/  鸿蒙 HAP 工程与构建脚本
  scripts/  prebuilt-ohos/   构建脚本与预编译依赖
doc/                         方案、经验、调试指南、参考项目、参与指南、实验记录
```

`log/`、`work/`、`prepared/`、`temp/` 都是本地产物，已在 `.gitignore` 里，不随仓库分发。

## 不包含什么

- **不带游戏本体、密钥、存档**，也不带重编译出来的 `botwgame.so`。请用你自己合法拥有的《旷野之息》1.9.0 文件。
- 许可：各上游的许可见 [参考项目](doc/参考项目.md)；本仓库自己的 LICENSE 还没定，先别当它已经开源了。
