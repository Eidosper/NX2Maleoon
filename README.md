# NX2Maleoon

> **当前状态：Preview（能玩，值得一试，但还别当成品）**
>
> 大肥鱼先交个底：MLN 后端现在**已经能正常进游戏游玩**，之前已知的画面问题——水体波光、苔蔓/崖壁、横纹/撕裂（0057）——到 b355 为止都已经修复，不再是“几乎不可用”的状态，**有一定尝试价值，可以当 Preview 版本来试**。
>
> 但丑话也得说在前面：**验证过的点位和场景还比较有限，而且多为离线验证**，不保证每个存档、每个场景、长流程都覆盖到了；帧率仍高于同机早期 NVN 基准（约 27.9 fps），最新 b442 完整干净实测 **29.58 fps（1080p；720p 29.89 fps / 1440p 29.53 fps）**，较 b433 的 31.97 fps 有所回落，但比全锁模式 19.5 fps 高约 10 fps，离 45 fps 的流畅目标还差一截。遇到没覆盖到的问题很正常，欢迎反馈。

把《塞尔达传说 旷野之息》做成鸿蒙原生应用的新家：CPU 原生重编译，图形层自己写，叫 **MLN**，直接接管游戏的全部图形调用。

目标链路是：

```
游戏代码 → MLN API / 预编码命令缓冲 → Vulkan（Maleoon 驱动）→ GPU 命令处理器
```

在 MLN 后端里，游戏只看得见 MLN，全程没有 NVIDIA 的 API，也不做 NVN 翻译。MLN 是 Vulkan 语义的自研图形层，向下调的还是华为的 Vulkan/Maleoon 驱动——**没有跳过 Vulkan**；华为那个低层的 Mln 跟这个 MLN 不是一回事，别混。

## 大肥鱼的欢迎辞！

大家好我是大肥鱼。

这个项目叫 **NX2Maleoon**。背景一句话：NX2Harmony 里 BOTW 后端 `botwrecomp` 的优化到头了，瓶颈卡在中间层上；所以把 BOTW 这个后端单独拆了出来（目录名 `BOTW2MaleoonNative`），前端也换成了自己的极简壳，然后拿一套自己写的 MLN 图形层把原来的「NVN → 翻译 → Vulkan」那条链整个替掉。说白了就是“绕开中间层”，现在 MLN 这条路已经能跑进游戏了，但能快多少、能不能做到比 NVN 更舒服，还在继续抠。

## 现在能干什么（Preview 说明）

- **能正常玩的对照后端**：原来的 NVN 后端（`LARECOMP_BACKEND=nvn`，默认）。它保留下来当 A/B 基准，至少能正常进游戏。
- **可以拿来试的 Preview 后端**：自研 MLN 后端（`LARECOMP_BACKEND=mln`）。同一份 HAP 里切环境变量就能换后端：
  - **主界面 100% 对齐**：标题/主界面主视觉、透明底 logo、确定按钮、菜单文字全部对上；
  - **加载提示页、读档界面正常**：列表、缩略图、确认框，背景冻结模糊遮罩和标题残影问题也收口了；
  - **游戏内 2D 正常**：HUD、右下角小地图、地图页、`+` 暂停菜单都能正常显示；
  - **进游戏后的 3D 场景**：主体地形、角色、光照和绝大部分图层已经和 NVN 对齐；水体波光（b297）、苔蔓/崖壁（b289/b290）和横纹/撕裂 0057（b355）都已修复；
  - **但它还是 Preview**：验证点位和场景有限，多为离线验证；帧率最新 b442 完整干净实测 **29.58 fps（1080p；720p 29.89 / 1440p 29.53）**，仍高于同机早期 NVN 基准约 27.9 fps，但离 45 fps 还有距离；不保证全流程、所有存档和边角场景都没问题。**能玩 ≠ 已经打磨到成品**，本肥鱼照实写。
- **前端和工具链**：移动端极简壳、`nx2m` 命令行（切后端、注入输入、查状态、抓图、拉日志、存档点位）、HQF 增量推送都已经能用。
- **另一条实验线——原生 Mln 直通**：不是默认路径；截至 b513 已从 API 探针做到**真实游戏资源的离屏影子渲染**，b508 起读档界面完整影子合成（模糊底图 + 5 槽列表 + 缩略图/文字/logo），b509–b513 正在试常驻影子帧与批处理；WSI/HDR 上屏、整帧 gameplay 和真实性能还没收口（详见下面「原生马良（Mln）API 直通进展」）。

想自己试 MLN 后端的话，构建方式见下面的[开发向的说明](#开发向的说明)；目前还没有一键安装包，主要是本地构建和真机迭代。

## 三种主流路线，以及本鱼在走的这条

想让《旷野之息》这类游戏在手机/鸿蒙设备上跑起来，现在主流就三条路：

| 路线 | 怎么做 | 性能 | 本项目里的位置 |
|---|---|---|---|
| **① 模拟器模式** | 跑一个 Switch 模拟器：CPU 指令翻译（JIT）+ 系统服务模拟 + Maxwell/NVN → Vulkan 翻译，整台 Switch 都在软件里模拟 | 最慢：指令翻译、系统模拟、GPU 翻译层层叠加，还不用改游戏（别的游戏也能跑） | 不走这条 |
| **② 原生编译 + 图形拦截（NVN 模式）** | CPU 代码静态重编译成宿主的 C/ARM 原生代码直接跑；但游戏里照样调 NVN，需要拦下 `nvn*` 调用再翻译成 Vulkan（NVN→Vulkan 翻译层）+ HLE 系统服务 | 比模拟器明显快一档：CPU 不再是模拟执行，主要开销剩 NVN→Vulkan 的中间翻译层；目前能正常玩 | 本项目 `LARECOMP_BACKEND=nvn`，留作对照基准（默认） |
| **③ 原生编译 + 自研 MLN 图形层直接接管（本项目）** | CPU 同样原生重编译；图形不翻译 NVN 了：自研 MLN 图形层（Vulkan 语义）把 `nvn*` 调用直接录成预编码命令缓冲，lowering 后由自己的发射层直接调 Vulkan（华为 Maleoon 驱动） | 理论上限最高：省掉 NVN→Vulkan 逐条翻译/映射的中间层开销；目前 **Preview 可玩**，画面主要问题已收口，最新 b442 完整干净实测 **29.58 fps（1080p；720p 29.89 / 1440p 29.53）**，仍高于同机早期 NVN 基准约 27.9 fps，正在按 45 fps 方案继续优化 | `LARECOMP_BACKEND=mln`，Preview / 持续开发中 |

一句话：① 是「全模拟」，② 是「原生 CPU + NVN 翻译」，③ 是「原生 CPU + 自研 MLN 图形层直连 Vulkan 驱动」。本鱼从 ② 出发，目标是 ③——绕开 NVN→Vulkan 中间层，能快多少拿实测说话，不先吹。

**别理解岔了**：③ 没有跳过 Vulkan，也不是华为那个底层 `Mln` 接口。MLN 只是把原来的 NVN→Vulkan 翻译层换成自己的「预编码命令缓冲 + 发射层」，最后仍然走 `vkCmd*` / `vkQueueSubmit` 到华为自带的 Vulkan/Maleoon 生产驱动上（HDR Vivid、XEG、LSFG、帧率 pacing 这些系统效果链也照旧保留）——省掉的是中间翻译层，不是驱动。

至于以后要不要直接用厂商原生 `Mln` API（原生直写），本鱼也做过对照研究：**NVN API 和 Mln API 领域概念中高相似，但接口形状、命令录制和绑定模型差得远，必须有一层完整桥接，不是逐函数替换**；详见 [NVN 与马良 API 相似度研究](doc/NVN与马良API相似度研究-20261230.md)。

2026-12-30 到 12-31 这条线已经从探针推进到**真实游戏资源的离屏影子渲染**：底座、真实 shader、真实纹理上传和读档界面完整影子合成都已验证，b509–b513 正在试常驻影子帧与批处理（详见下面「原生马良（Mln）API 直通进展」）。目标仍是“一个 MLN 前端 + Vulkan/Maleoon 双 lowering”，默认 Vulkan 路径不变；另外从 b453 起，性能面板会在分辨率前标注当前 lowering/后端：`NVN` / `Vulkan` / `Mln`。

## 原生马良（Mln）API 直通进展（2026-12-30 ~ 12-31，b513）

这条线目前是 **opt-in 实验路径**，默认 Vulkan 后端和正常游玩不受影响；尚未接 WSI/HDR present 替换默认呈现。

### 已验证的里程碑

- **API 探针与微基准（b448–b452）**：在真机应用进程内直接 `dlopen("/system/lib64/libmaleoon.so")` 成功（driverVersion `0x4fbccf1f`）；27 个关键符号中 25 个可用——`MlnCreateDevice`、graphics/compute OG、DataGraph、SchedulingGraph、BindingLayout/BindingSet/UpdateBindingSets、Program/ProgramInterface、Buffer/Image/RenderTarget、Timeline 全部存在；系统库还导出了 `MlnCreateDisplaySurface`、`MlnCreateSwapchain`、`MlnAcquireNextImage`、`MlnQueuePresentSwapchain`；只有 `MlnGetNativeBufferProperties`、`MlnGetMemoryNativeBuffer` 为空（外部内存零拷贝暂时不可用）。

| 操作 | 实测耗时 | 折算 |
|---|---:|---:|
| `MlnUpdateBindingSets` × 4000 | 0.516 ms | 129 ns/次 |
| 创建/销毁计算 OG × 1000 | 1.850 ms | 1.85 µs/OG |
| 创建图形 program（缓存后） | 0.909 ms | 首次 18.5 ms |
| 创建含 1 条 draw 的图形 OG | 0.069 ms | 69 µs |
| 创建含 3860 条 draw 的图形 OG | 11.690 ms | 3.03 µs/cmd |
| 更新 3860 条 draw 的 OG modifier | 0.130 ms | 33.7 ns/cmd |
| `MlnUpdateBindingSets` × 3860 | 0.480 ms | 124 ns/次 |

  直调路径每帧绑定/命令更新约 **0.61 ms/3860 draw**，明显低于当前 Vulkan lowering 的 plan data 6.0 ms + desc 查表/绑定约 3.5 ms；但 3860 条 draw 的图形 OG 创建要 **11.7 ms**，必须跨帧烘焙/缓存，不能每帧重建。

- **P1 离屏读回与帧 dump（b454–b456）**：64×64 RGBA8 离屏 RT 上提交 1 个 draw 的 graphics OG，再用 barrier OG（COLOR_ATTACHMENT→TRANSFER_SRC）+ transfer OG（copy image→buffer）提交并 `QueueWaitIdle`；中心像素 `(60,65,130,255)`、角落清屏色 `(26,51,76,255)`，16384 字节中 16332 非零（hash `d4e714cb`），确认能画进 RT 并读回。b456 接入 PNG 帧 dump（`LARECOMP_MLN_FRAMEDUMP=<every N>[:<max>]` 或触发文件 `android/framedump_req`），已实测 1920×1080 标题画面完整 dump（3.7 MB PNG，`f5923_1920x1080.png`）。
- **直通底座 + 真实 shader（b469–b477）**：新增 `mln_maleoon.cpp/.h` 作为与 Vulkan emitter 并列的第二 lowering 后端，设备/队列/显存/绑定/Program/RenderTarget/Graphics OG→DataGraph→SchedulingGraph/上传读回全部跑通；64×64 离屏自检 PASS；**24/24 对真实游戏 shader pair 通过直调 `MlnCreateGraphicsProgram` 校验**（踩到 `programInterface` 必须挂 `bindingLayouts`，否则驱动内 SIGSEGV）。
- **真实纹理 + 读档 UI 影子渲染（b478–b491）**：影子渲染器在下沉（lowering）后旁路复制一份走原生 Mln，离屏单帧重放并读回 RT。真实纹理上传已支持 Tegra block-linear 解 swizzle、BC1/BC3/BC4/BC5 解码、component swizzle、sampler 映射，以及 CPU 写入的线性字体 atlas 动态刷新（b491 修掉把字体 atlas 误按 block-linear 解 swizzle 导致的乱码）；b491 读档界面实际执行 **241 draw / 65 scope（sub=64）/ 24 shader program / 25 次纹理上传**，`prog_fail`/`tex_skip`/`miss_tex` 全 0，标题、5 槽日期地点、缩略图、选中框、自动保存、取消文字均出现在影子合成中。
- **读档界面完整影子合成（b497–b508）**：定位并修掉背景被抹黑的两个根因：① 桥接 hooks 缺 `update_uniform`，blur draw 读到的 64KB driver-const 永远是最后一次写，UV 越界 clamp 到 `(1,1)`（b497 修复）；② 影子只在触发帧 active，转场帧产生的跨帧常驻 RT 没被渲染，之后被当全零 guest 纹理上传，全屏抹黑（b504 定位到 draw#96）；b508 新增 `LARECOMP_MLN_DIRECT_ADAPTIVE=1`，遇到从未见过的新 RT 身份自动唤醒影子渲染并保留 8 帧。b508 读档界面合成完整（模糊底图 + “读取哪个数据？” + 5 槽日期地点/缩略图/高亮/自动保存 + 取消 + 右侧 logo），RT0 `nonblack≈808 万`（另一次 run 794 万）、`alpha_nz=1,952,960/2,073,600`。
- **常驻影子帧与批处理（b509–b513，进行中）**：从单次抓帧推进到 `LARECOMP_MLN_DIRECT_ALWAYS=1` 常驻影子模式：每帧 pass 合成一个 SchedulingGraph 提交、RT 缓存、barrier OG 缓存、帧级临时 buffer arena、动态字体 atlas 页写跟踪刷新；b513 常驻运行 2290 帧无 `sub_fail`/`bind_err`，读档界面影子捕获完整出图。影子侧每帧成本约 `draw 4.37ms + bind 1.89ms + 其余 2.41ms + submit 8.88ms`（其中 wait 6.64ms），这是 Vulkan 正常渲染旁路的开销，不代表最终直通帧率。

### 当前边界

- 默认仍是 Vulkan；**WSI/HDR present 未接**，还没有直接用 Mln 上屏。
- **整帧 gameplay 影子捕获仍未验证**：b478 时代 3683 draw / 532 纹理曾触发 DEVICE_LOST / 驱动 SIGSEGV，需要常驻烘焙/批处理和格式补齐后再复测；3D 纹理、多 mip/layer 目前只传 level0/layer0，`fmt 0x2A/0x3F/0x4B/0x97` 等仍缺支持。
- 读档界面**背景源图**暂时不同：shadow 是模糊 key art（含标题菜单残影），NVN 参考是模糊的实机画面；合成层已对齐，底图来源还要处理。
- 性能：直调微基准好看，但 b513 的常驻影子是旁路开销，**真正替换 Vulkan 并接 present 后的 CPU/GPU 成本与帧率还没测**；下一步继续收口批处理/缓存，再接 WSI/HDR 与 gameplay 验证。

## 自己的东西是哪些

- **MLN 图形层**（`backends/BOTW2MaleoonNative/overlay/runtime/nvn/mln/`）：本肥鱼这边新写的——196 个 `nvn*` 符号的垫片、typed op 的预编码命令缓冲、lowering、到 Vulkan 的发射层、shader 缓存、纹理/管线/描述符缓存……全都是新的，不是给 NVN 换个名字。同一份 HAP 里用环境变量 `LARECOMP_BACKEND=nvn|mln` 切后端，方便 A/B。
- **鸿蒙适配与构建链**：`overlay/` 里的鸿蒙平台层、HAP 工程、构建脚本、HQF 增量推送那套。
- **文档和踩坑记录**（`doc/`）：方案、任务书、成功经验、失败经验、调试指南都在里面，没有藏私。

## 站在谁的肩膀上

- **NX2Harmony**：本肥鱼的前作，源自 B 站 ID-空洛瞳（kongmuqiu）的原版；这个项目的 HAP 前端、构建脚本、签名/设备那套工具和文档习惯都是从那边搬过来改的。
- **BOTWRecompAndroid**（mamcjr 维护，MIT）：BOTW 后端的上游 runtime（upstream 目录按固定 pin 拉取，改动都放在 overlay 里覆盖）；游戏重编译代码、NVN→Vulkan 的旧实现、HLE、kernel 这些基础都是它的。
- **SavageWindRecomp**（MIT）：上游里引用了不少它的修补思路（帧节奏、Maxwell 翻译细节、描述符缓存、BC4 上传、半分辨率 pass 等），overlay 里继续保留。
- 还有 SDL3 的鸿蒙移植、shaderc、volk 这类第三方；完整的名单和出处见 [参考项目](doc/参考项目.md)。

## 进度总览（2026-12-31 更新）

### 画面与功能

| 项目 | 现状 |
|---|---|
| 游戏 → MLN API / 预编码命令缓冲 → Vulkan → GPU，链路里没有 NVN/NVIDIA | MLN 后端已可切换并真正接管（不再回退 NVN） |
| 同一 HAP 可切 NVN / MLN 做 A/B | 已支持（`LARECOMP_BACKEND=nvn\|mln`） |
| 主界面 | **100% 对齐**（2026-12-29 确认）：主视觉、透明底 logo、确定按钮、菜单文字全部对上；b359 解除标题/主界面 30fps 锁定，120 模式下可跑到约 120fps |
| 加载提示页 | 已完成：神圣兽 Vah Naboris 页 + 淡出 logo + spinner |
| 读档界面 | 已完成：列表、缩略图、确认框正常；背景冻结模糊遮罩及标题残影问题已收口（b249/b270） |
| 游戏内 2D（HUD / 小地图 / 地图页 / `+` 暂停菜单） | **已正常显示**：HUD、小地图与 NVN 对齐；地图页和 `+` 暂停菜单的 2D 文字/图标正常；b270 修掉暂停菜单背景发黑、地图名称/加载六点/游戏内模糊等同源问题 |
| 进游戏 3D 场景 | **Preview 可玩**：主体地形、角色、光照和绝大部分图层已验证对齐 NVN；**水体波光已解决**（b297 默认修复水面/光照 pass 提交流程）；**苔蔓/崖壁已解决**（b289/b290 颜色反馈采样快照修复，采样当前颜色附件时改为采样快照）；**横纹/撕裂 0057 已解决**（b355 修复 present 提交同步竞态，性能测试全程未再出现） |
| 已知画面问题 | 此前已知问题均已修复（到 b355）；**但验证点位、场景有限，多为离线验证**，暂未发现其他已知画面问题不代表所有场景都绝对没问题 |
| 并发稳定性（b441/b442 已修） | b371 解锁 lowering 后曾出现标题竖纹、加载/游戏内闪烁和绿色竖墙，根因是 lowering 读取的共享 UBO/纹理池/program 等被其他线程并发改写；b441/b442 用 `g_lower_mu` 细粒度互斥 + 冻结列表 pinned 驱逐保护修复，用户确认正常；b428–b433 的 fast-reuse/UBOFIX/SPANPC 等实验已回退，高风险开关默认关闭 |
| 调试工具链 | Graphics Profiler 抓帧对比已接入并作为首选排障手段（[调试指南](doc/调试指南.md)：先抓帧 → 再 passdbg 热停绘 → 最后日志/探针） |
| 原生马良（Mln）直通（实验路径） | 已打通设备/绑定/Program/OG 提交 + 24/24 真实 shader 校验 + 真实纹理（deswizzle/BC 解码/swizzle/sampler/动态 atlas）；b497–b508 修掉 `update_uniform` 缺钩子与跨帧 RT 缺失两个背景抹黑根因后，读档界面完整影子合成（RT0 `nonblack≈808 万`）；b509–b513 常驻影子模式跑 2290 帧无失败，影子侧每帧约 draw 4.37ms + bind 1.89ms + submit 8.88ms；默认仍走 Vulkan，WSI/HDR、gameplay 整帧与真实性能未收口 |
| 性能面板 | b453 起在分辨率前标注当前 lowering/后端：`NVN` / `Vulkan` / `Mln` |
| 极简移动端前端 + HQF 增量迭代 | 已完成基础闭环（壳 + CLI + HQF 增量推送） |
| PC 端命令行（`nx2m`） | 已可用（run / input / status / shot / log / stop / saves 存档点位） |

### 帧率（已反超早期 NVN 基准，下一站 45 fps）

干净基线（plateau-1226 slot1；早期为 3×5s 中位，b442 分辨率对照为 3×12–13s 中位；b4xx 含每帧 2–3 次 `clock_gettime` 的轻量 `LARECOMP_MLN_CPUTIME=1` 计时）：

**6.116 fps（b288）→ 9.99 fps（b300）→ 12.19 fps（b322）→ 13.614 fps（b334）→ 17.83 fps（b341）→ 19.313 fps（b353）→ 19.82 fps（b355）→ 21.31 fps（b368）→ 30.56 fps（b427）→ 34.97 fps（b428 实验峰值，后回退）→ 31.97 fps（b433 回退后干净基线）→ 29.58 fps（b442 修并发后 1080p 完整实测，回落）**

- b288–b369：CPU lowering、描述符/屏障热点清理、录制快照/数组复用、shadow state 去重、pair/plan/span 缓存等一路把帧率从 6.116 推到约 21–22 fps；b359 顺手解除了标题/主界面的 30fps 限制（120 模式下可跑到约 120fps）。
- b370–b427：继续压 lowering 与描述符，同时用轻量 CPU 计时和逐 pass GPU timestamp 找到双向瓶颈：b427 干净基线 **30.56 fps**；GPU 一帧约 32.5ms（主场景 1600x900 约 8.5ms、约 130 个小/后处理 pass 合计约 14ms、pass 边界间隙 3.75ms），CPU lower 也约 21–23ms，45fps（22.2ms 帧预算）需要 CPU/GPU 一起削。
- b428–b433：plan fast reuse / UBOFIX / SPANPC 等实验一度把干净实测冲到 **34.97 fps（b428）**，但随后确认 b371 解锁 lowering 后存在并发写入竞态，会引发标题竖纹、加载/游戏内闪烁和绿色竖墙；b428–b433 实验全部回退到 b427 状态，回退后 b433 干净复测 **31.97 fps**（三窗口 31.966/31.968/32.124）。
- b434–b442：b441/b442 用 `g_lower_mu` 细粒度互斥 + 冻结列表 pinned 驱逐保护修掉并发竞态（默认保持 `LARECOMP_MLN_UNLOCKLOWER=1`），用户确认进入游戏无闪烁/竖线；修完后快速读数约 30.9 fps，随后 b442 完整 3×12–13 秒干净采样为 **1080p 29.58 fps（720p 29.89 / 1440p 29.53）**，较 b433 回落约 2.4 fps，但仍比全锁模式 19.5 fps 高约 10 fps——修 bug 的代价可控，不是拿帧率换稳定。
- 同机早期 NVN 基准约 **27.9 fps**，MLN 当前 1080p 干净基线 29.58 fps 仍高于它；GPU 温度和负载会让结果在 ±1–2 fps 波动，以最新干净记录为准。下一步目标 **45 fps**，详见下面的[接下来的重点](#接下来的重点)。

#### b442 分辨率对照：720p / 1080p / 1440p（2026-12-30）

同一存档 `plateau-1226` 初始台地、同视角，每个分辨率采样 3×12 秒；分辨率用 `LARECOMP_SCALE`（720p=0.8，1440p=1.6）+ `LARECOMP_OUT_LINES`（720 / 1440）切换，CPU 数据来自 `LARECOMP_MLN_CPUTIME=1` 稳态中位数，GPU 为画面面板读数：

| 分辨率 | 中位 FPS | 每帧周期 | CPU lower | submit | present | other | CPU 活跃* | GPU 面板读数 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 720p | 29.89 | 33.37 ms | 22.47 ms | 0.97 ms | 6.82 ms | 3.10 ms | 26.54 ms | 31.9 ms |
| 1080p | 29.58 | 33.78 ms | 22.80 ms | 1.01 ms | 6.50 ms | 3.23 ms | 27.04 ms | 31.4 ms |
| 1440p | 29.53 | 33.66 ms | 23.08 ms | 1.01 ms | 6.43 ms | 3.16 ms | 27.25 ms | 38.9 ms |

\* CPU 活跃 = lower + submit + other，不含 present 内的 GPU/显示等待。

- **当前约 30fps 的瓶颈在 CPU，不在 GPU 像素**：分辨率从 720p 提到 2K，像素数增加 4 倍，帧率仍是 29.5–29.9fps 基本不变；CPU lower 只从 22.47ms 增到 23.08ms（+0.61ms）。
- **CPU 每帧固定开销约 26.5–27.3ms**：lower 22.5–23.1ms 叠加 submit/other 约 4ms；再加 present 的 6.4–6.8ms（含 GPU/显示等待），每帧周期约 33.4–33.8ms，正好卡在约 30fps。
- **GPU 对低分辨率不敏感，1440p 开始吃紧**：720p 到 1080p GPU 面板几乎不变（31.9→31.4ms），到 1440p 升至 38.9ms；但 720p 降分辨率帧率完全不涨，说明当前 30fps 上限首先由 CPU 决定，继续降分辨率拿不到更高帧率。
- 因此下一步主线仍是压 CPU lower：先砍掉这每帧约 22–23ms 的固定 lowering 成本；要冲 1080p 45fps（22.2ms/帧预算），CPU 侧至少还要再省约 10ms。

## 接下来的重点

- **冲 45 fps（头号任务，主攻转向原生 Mln 直通）**：30fps 门槛已经过了，但 b442 完整干净采样为 1080p 29.58 fps（720p 29.89 / 1440p 29.53），离 45fps（22.2ms 帧预算）还差一截。b443–b464 实测 Vulkan lowering 微优化已经见底：lower 21–23ms + driver submit/present 约 6–8ms + other 2–4ms，UBO 内容复用、VB/IB span 缓存、memfd 映射等都没有净收益，靠小修小补到不了 22.2ms。因此 b465 起正式把主攻转向“一个 MLN 前端 + Vulkan/Maleoon 双 lowering”的原生 Mln 直通；Vulkan 路径保留为参考、回退和调试基线。
- **原生 Mln 直通（双 lowering 影子渲染阶段）**：已完成相似度研究、真机探针/微基准、24/24 真实 shader 校验、真实纹理上传，以及 b508 读档界面完整影子合成；b509–b513 正在验证常驻影子帧、单 SchedulingGraph 批处理、RT/barrier 缓存和动态 atlas 页写跟踪。下一步先把 gameplay 整帧影子跑稳（解决格式/3D/mip/layer 缺口和历史 DEVICE_LOST 风险）并处理背景源图差异，再接 WSI/HDR present 和真实性能验收。
- **扩大验证覆盖**：现在验证点位和场景有限，多为离线验证；后续要把更多存档点位、场景和长流程在真机上跑一遍，重点盯 MLN 与 NVN 的回归对照，补齐边角场景。
- **黑盒复刻 NVN**：没有官方文档，游戏很多决策依赖 NVN 调用副作用，漏一个就整层不画，只能靠日志计数与 dump 逐条对齐；离线 shader 一致性工具已经把能覆盖的 shader 验了一遍，后面继续补缺口。
- **单设备 + 真机成本**：只有一台 MateBook Pro S，一轮全存档四角度对照 ≥1 小时，实验要打包、优先判别力最高的。
- 详细任务和当下阻塞见 [主线任务书](doc/主线任务书.md)。

一轮轮做过的实验和结论都在 [成功经验](doc/成功经验.md) 和 [失败经验](doc/失败经验.md) 里，每次执行完就追加；主方案在 [MLN 接管 NVN 方案](doc/MLN接管NVN方案-2026-12-24.md)。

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
- 具体命令、环境变量、截图/取日志的方法在 [调试指南](doc/调试指南.md)（排障默认先 Graphics Profiler 抓帧，再 passdbg 热停绘验证）；前端怎么重做在 [前端重构说明](doc/NX2Maleoon前端重构说明.md)。

目录大致这样：

```
backends/BOTW2MaleoonNative/
  overlay/runtime/nvn/mln/   MLN 图形层（自研）
  overlay/                   对上游 BOTWRecompAndroid 的覆盖 + 鸿蒙平台层
  upstream/                  上游检出（脚本拉取，不入库）
  entry/  native-harmonyos/  鸿蒙 HAP 工程与构建脚本
  scripts/  prebuilt-ohos/   构建脚本与预编译依赖
doc/                         方案、经验、调试指南、参考项目、参与指南
```

`log/`、`work/`、`prepared/`、`temp/` 都是本地产物，已在 `.gitignore` 里，不随仓库分发。

## 不包含什么

- **不带游戏本体、密钥、存档**，也不带重编译出来的 `botwgame.so`。请用你自己合法拥有的《旷野之息》1.9.0 文件。
- 许可：各上游的许可见 [参考项目](doc/参考项目.md)；本仓库自己的 LICENSE 还没定，先别当它已经开源了。