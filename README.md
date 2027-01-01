# NX2Maleoon

> **当前状态：三条后端并行——`nvn` 是对照基准，`vulkan` 是能玩的 MLN→Vulkan Preview，`mln` 是正在攻的原生马良直通主线**
>
> 大肥鱼先交个底：想正常进游戏，先选 `nvn` 或 `vulkan`。`vulkan` 是之前那条自研 MLN 图形层 lowering 到 Vulkan 的 Preview 线，到 b355 已知画面问题收口，b442 干净实测 **1080p 29.58 fps**（720p 29.89 / 1440p 29.53）。
>
> 新的主力线 `mln`（原生马良直通）截至 2027-01-01 的 **b659** 已经能直接把画面渲出来并上屏，从标题 → 读档 → 游戏内 → 暂停菜单全流程跑通；读档界面模糊背景（b654）和 HDR 色彩断层（b655，用户真机确认）已经收口。但直通线还有两个大坑没填完：**游戏内部分层/半透明阴影/RT swizzle 残差仍在排查（b656–b659 进行中）**，以及**性能还很低**——最近干净基线 b644 只有 **1080p 3.77 fps / 720p 手持 4.51 fps**，离 45/90/120 fps 目标还差约 12–20 倍，优化才开头。所以 `mln` 目前是“能跑通、正在收尾”的实验主线，不是能舒服玩的版本。

把《塞尔达传说 旷野之息》做成鸿蒙原生应用的新家：CPU 原生重编译，图形层自己写，叫 **MLN**，直接接管游戏的全部图形调用。

现在一份 HAP 里有三条后端可以切：

| 前端选择 | 环境变量组合 | 链路 | 现状 |
|---|---|---|---|
| `nvn`（默认） | `LARECOMP_BACKEND=nvn` | NVN → NVN→Vulkan 翻译 → Maleoon Vulkan 驱动 | 能正常玩的对照基准 |
| `vulkan` | `LARECOMP_BACKEND=mln` `LARECOMP_MLN_VK=1` | 自研 MLN 前端 → Vulkan lowering → Maleoon Vulkan 驱动 | Preview 可玩；b442 1080p 29.58 fps |
| `mln` | `LARECOMP_BACKEND=mln` `LARECOMP_MLN_VK=1` `LARECOMP_MLN_IMPL=direct` | 自研 MLN 前端 → 原生 Maleoon API lowering（`libmaleoon.so`）→ GPU；Vulkan lowering 目前仍保留作影子帧，present/HDR 仍走 Vulkan swapchain | 2027-01-01 b659：直通上屏、全流程能跑；画面收尾中；b644 基线 1080p 3.77 / 720p 4.51 fps |

这里有两个“MLN/Mln”别混：**MLN** 是本鱼自研的图形层/前端（接管游戏 `nvn*` 调用，录成预编码命令缓冲）；**Mln** 是华为底层的 `libmaleoon.so` 原生图形 API。现在 MLN 有两条 lowering 出口：一条 lowering 到 Vulkan（`vulkan` 后端），一条直接 lowering 到原生 Mln API（`mln` 后端）。

## 大肥鱼的欢迎辞！

大家好我是大肥鱼。

这个项目叫 **NX2Maleoon**。背景一句话：NX2Harmony 里 BOTW 后端 `botwrecomp` 的优化到头了，瓶颈卡在中间层上；所以把 BOTW 这个后端单独拆了出来（目录名 `BOTW2MaleoonNative`），前端也换成了自己的极简壳，然后拿一套自己写的 MLN 图形层把原来的「NVN → 翻译 → Vulkan」那条链整个替掉。说白了就是“绕开中间层”。

一开始 MLN 只 lowering 到 Vulkan，那条路先把画面跑到 Preview 可玩（约 30fps）；2026-12-30 起本鱼开始推进“一个 MLN 前端 + Vulkan/Maleoon 双 lowering”的原生马良直通线，目标是把绘制直接送到 `libmaleoon.so` 的 Mln API，省掉中间的搬运、查表、重绑和 Vulkan 发射开销。现在直通已经能渲染上屏跑全流程，但画面还没完全对齐、帧率也还很低，正在继续抠。

## 现在能干什么（三条后端说明）

- **能正常玩的对照后端：`nvn`**（`LARECOMP_BACKEND=nvn`，默认）。NVN→Vulkan 翻译路线，保留作 A/B 基准，至少能正常进游戏。
- **可以拿来试的 Preview 后端：`vulkan`**（MLN→Vulkan lowering）。同一份 HAP 里用 `nx2m ... -Backend vulkan`（或环境变量 `LARECOMP_BACKEND=mln LARECOMP_MLN_VK=1`）切换：
  - **主界面 100% 对齐**：标题/主界面主视觉、透明底 logo、确定按钮、菜单文字全部对上；
  - **加载提示页、读档界面正常**：列表、缩略图、确认框，背景冻结模糊遮罩和标题残影问题也收口了；
  - **游戏内 2D 正常**：HUD、右下角小地图、地图页、`+` 暂停菜单都能正常显示；
  - **进游戏后的 3D 场景**：主体地形、角色、光照和绝大部分图层已经和 NVN 对齐；水体波光（b297）、苔蔓/崖壁（b289/b290）和横纹/撕裂 0057（b355）都已修复；
  - **帧率**：b442 完整干净实测 **1080p 29.58 fps**（720p 29.89 / 1440p 29.53），仍高于同机早期 NVN 基准约 27.9 fps，但离 45 fps 有距离；验证点位和场景有限，多为离线验证，不保证全流程、所有存档和边角场景都没问题。
- **正在攻的直通主线：`mln`**（原生 Maleoon API lowering，`nx2m ... -Backend mln`，或 `LARECOMP_BACKEND=mln LARECOMP_MLN_VK=1 LARECOMP_MLN_IMPL=direct`）：
  - **已直通上屏**（b541/b542）：`mln` 模式默认显示直通渲染器的画面；Vulkan lowering 保留作影子帧（guest 纹理写回等副作用还依赖它），最终 present/HDR 上屏仍走 Vulkan swapchain。标题 → 读档 → 游戏内 → `+` 暂停菜单全流程存活 274.9s，`present: direct 1920x1080 fmt=37 ok=3457 fail=0 shown=mln-direct`。
  - **界面收口**：读档界面模糊背景在 b646–b654 修好（per-scope submit、RT 采样 swizzle、8x8x8 3D 色彩 LUT 按真 3D RT 建）；b654 背景与 VK 同入口对照掩膜 **MAE 0.70 灰度级（修前 19.77）**，槽 1/槽 3 两轮复核。b655 修 sRGB twin view 的格式覆盖，HDR 屏暗部色彩断层消失，**用户真机确认「好了现在看上去没问题了」**。
  - **还没收口**：游戏内部分层、半透明阴影全黑、RT swizzle 残差仍在排查（画面修复计划 P1/P2；b656–b659 正在用逐 DImg 二分定位）；3D 体积 RT 的 mip 链和 32 层深度支持 b656–b658 刚补上，仍未回归完。
  - **性能还很低**：最近干净基线 b644 只有 **1080p 3.765 fps / 720p 手持 4.510 fps**（绑定集池化 + 纹理/图像查找 LUT 之后）；PLANCACHE 因 loading 段 `MlnUpdateGraphicsObjectGroup` 写地址 0 崩溃默认关，每帧还在重建 OG/BindingSet，且 Vulkan lowering 影子帧和直通渲染两份开销同时跑。直通线目前是实验主线，不是能舒服玩的版本。
- **前端和工具链**：移动端极简壳、`nx2m` 命令行（`run -Backend nvn|vulkan|mln`、注入输入、查状态、抓图、拉日志、存档点位）、HQF 增量推送都已经能用。

想自己试 `vulkan` Preview 的话，构建方式见下面的[开发向的说明](#开发向的说明)；目前还没有一键安装包，主要是本地构建和真机迭代。

## 三种主流路线，以及本鱼在走的这条

想让《旷野之息》这类游戏在手机/鸿蒙设备上跑起来，现在主流就三条路：

| 路线 | 怎么做 | 性能 | 本项目里的位置 |
|---|---|---|---|
| **① 模拟器模式** | 跑一个 Switch 模拟器：CPU 指令翻译（JIT）+ 系统服务模拟 + Maxwell/NVN → Vulkan 翻译，整台 Switch 都在软件里模拟 | 最慢：指令翻译、系统模拟、GPU 翻译层层叠加，还不用改游戏（别的游戏也能跑） | 不走这条 |
| **② 原生编译 + 图形拦截（NVN 模式）** | CPU 代码静态重编译成宿主的 C/ARM 原生代码直接跑；但游戏里照样调 NVN，需要拦下 `nvn*` 调用再翻译成 Vulkan（NVN→Vulkan 翻译层）+ HLE 系统服务 | 比模拟器明显快一档：CPU 不再是模拟执行，主要开销剩 NVN→Vulkan 的中间翻译层；目前能正常玩 | 本项目 `nvn` 后端，留作对照基准（默认） |
| **③ 原生编译 + 自研 MLN 图形层（本项目）** | CPU 同样原生重编译；图形不翻译 NVN 了：自研 MLN 图形层把 `nvn*` 调用直接录成预编码命令缓冲，可 lowering 到 Vulkan（`vulkan` 后端）或直接调原生 Maleoon API（`mln` 后端，直通线） | `vulkan` lowering：Preview 可玩，b442 1080p 29.58 fps；`mln` 直通：已直通上屏跑全流程，b644 基线 1080p 3.77 / 720p 手持 4.51 fps，画面和性能都在收尾 | `vulkan`：Preview / 持续开发；`mln`：2027-01-01 主攻实验线 |

一句话：① 是「全模拟」，② 是「原生 CPU + NVN 翻译」，③ 是「原生 CPU + 自研 MLN 图形层」。本鱼从 ② 出发，先做 ③ 的 Vulkan lowering Preview，再往原生 Maleoon API 直通走。

**别理解岔了**：`vulkan` 后端走的是自研 MLN→Vulkan 发射层，没有跳过 Vulkan；`mln` 后端从 b541/b542 起默认显示原生 Maleoon API 直通渲染的画面，**绘制主线已经绕过 Vulkan，但现在还没完全摆脱 Vulkan**——Vulkan 仍承担 present/HDR swapchain 上屏，并且当前仍作为影子帧执行 Vulkan lowering 的写回副作用（草地/植被等 swizzle 纹理写回还依赖它，b640/b641 实测直接跳过会缺草，见本地 `doc/实验记录.md`）。所以现在是“直通渲染 + Vulkan 上屏/写回辅助”，不是纯单 API；等直通侧自己接管写回后，才能把 Vulkan 影子帧彻底拿掉。

至于未来直接调厂商原生 `Mln` API（原生直写）这件事，本鱼不仅做了对照研究——**NVN API 和 Mln API 领域概念中高相似，但接口形状、命令录制和绑定模型差得远，必须有一层完整桥接，不是逐函数替换**（详见 [NVN 与马良 API 相似度研究](doc/NVN与马良API相似度研究-20261230.md)）——还真的把这条桥搭出来跑通了：从 b448 的 API 探针到 b542 的直通上屏，再到 b654/b655 读档界面模糊背景、HDR 色彩断层收口（详见下面「原生马良（Mln）API 直通进展」）。默认仍是 `nvn`；从 b453 起，性能面板在分辨率前标注当前 lowering/后端：`NVN` / `Vulkan` / `Mln`。

## 原生马良（Mln）API 直通进展（2026-12-30 ~ 2027-01-01，b659）

这条线通过 `-Backend mln`（环境变量 `LARECOMP_BACKEND=mln LARECOMP_MLN_VK=1 LARECOMP_MLN_IMPL=direct`）启用；默认 `nvn` 和 `vulkan` 后端不受它影响。

### 2026-12-30 ~ 12-31：探针 → 离屏影子渲染（b448–b513）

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

  直调路径每帧绑定/命令更新约 **0.61 ms/3860 draw**，明显低于 Vulkan lowering 的 plan data 6.0 ms + desc 查表/绑定约 3.5 ms；但 3860 条 draw 的图形 OG 创建要 **11.7 ms**，必须跨帧烘焙/缓存，不能每帧重建。

- **P1 离屏读回与帧 dump（b454–b456）**：64×64 RGBA8 离屏 RT 上提交 1 个 draw 的 graphics OG，再用 barrier OG（COLOR_ATTACHMENT→TRANSFER_SRC）+ transfer OG（copy image→buffer）提交并 `QueueWaitIdle`；中心像素 `(60,65,130,255)`、角落清屏色 `(26,51,76,255)`，16384 字节中 16332 非零（hash `d4e714cb`），确认能画进 RT 并读回。b456 接入 PNG 帧 dump（`LARECOMP_MLN_FRAMEDUMP=<every N>[:<max>]` 或触发文件 `android/framedump_req`），已实测 1920×1080 标题画面完整 dump（3.7 MB PNG）。
- **直通底座 + 真实 shader（b469–b477）**：新增 `mln_maleoon.cpp/.h` 作为与 Vulkan emitter 并列的第二 lowering 后端，设备/队列/显存/绑定/Program/RenderTarget/Graphics OG→DataGraph→SchedulingGraph/上传读回全部跑通；64×64 离屏自检 PASS；**24/24 对真实游戏 shader pair 通过直调 `MlnCreateGraphicsProgram` 校验**（踩到 `programInterface` 必须挂 `bindingLayouts`，否则驱动内 SIGSEGV）。
- **真实纹理 + 读档 UI 影子渲染（b478–b491）**：影子渲染器在下沉（lowering）后旁路复制一份走原生 Mln，离屏单帧重放并读回 RT。真实纹理上传已支持 Tegra block-linear 解 swizzle、BC1/BC3/BC4/BC5 解码、component swizzle、sampler 映射，以及 CPU 写入的线性字体 atlas 动态刷新（b491 修掉把字体 atlas 误按 block-linear 解 swizzle 导致的乱码）。
- **读档界面完整影子合成（b497–b508）**：修掉 `update_uniform` 缺钩子与跨帧 RT 缺失两个抹黑根因；b508 读档界面影子合成完整（模糊底 + “读取哪个数据？” + 5 槽日期地点/缩略图/高亮/自动保存 + 取消 + 右侧 logo）。
- **常驻影子帧与批处理（b509–b513）**：切到 `LARECOMP_MLN_DIRECT_ALWAYS=1` 常驻影子模式：每帧 pass 合成一个 SchedulingGraph 提交、RT 缓存、barrier OG 缓存、帧级临时 buffer arena、动态字体 atlas 页写跟踪刷新；b513 常驻运行 2290 帧无 `sub_fail`/`bind_err`。

### 2026-12-31 ~ 2027-01-01：直通上屏 → 全流程画面收尾（b514–b659）

- **plan cache 排障与默认关闭（b514–b523）**：b516 起做 plan cache（持久 OG + `UpdateGraphicsObjectGroup` modifier 更新），读档界面曾跑通并省下每帧 rebuild；但 b520–b523 连续修了两个驱动崩溃点——`DImg.view_arr` 未初始化把垃圾 view 指针交给驱动，以及 `nvb==0` 的 draw 仍带 `VERTEX_BUFFERS` modifier 导致驱动在 `UpdateGraphicsObjectGroup` 写地址 0。之后在 gameplay 加载段又确认 `MlnUpdateGraphicsObjectGroup` 写地址 0 崩溃（与具体 modifier 无关），b541 起 **PLANCACHE 默认改 0**，当前每帧仍重建 OG。
- **直通上屏（b541/b542）**：`mlnVkPresent` → `mlnDirectPresentTexture`（持久 host-visible buffer 回读被呈现的 guest window texture 的直通 RT，CPU 转 RGBA8）→ `vk_mln_present_rgba`（RGBA8 up_img → present shader → 10-bit 中间图 → HDR swapchain）。`mln` 模式默认显示直通输出，Vulkan lowering 保留作影子帧；b542 无 EnvExtra 跑通标题 → 读档 → 游戏内 → `+` 暂停菜单，存活 274.9s，`present: direct 1920x1080 fmt=37 ok=3457 fail=0 shown=mln-direct`。当时暂停菜单背景模糊还缺失、读档界面模糊底也不对，后面继续修。
- **全流程画面补齐（b544–b639）**：把 guest view 的 `setmask` 四位语义逐位补齐——mip（b548/b587 多 mip RT + 全覆盖 mip 视图）、layer（b576 数组纹理全 layer 视图）、format（sRGB twin view，b655 完整落地）、swizzle（b647/b648 RT 采样 `ds_rt_swz_view`）；并修了两类影响全屏的隐蔽 bug：`ds_dyn_state` 声明了从不写的 `DEPTH_BIAS`/`DEPTH_BIAS_ENABLE` 导致驱动读垃圾值、alpha-tested 植被随机塌成锯齿块+米白孔洞（b602→b639）；Maleoon 顶点着色器里 `textureSize()`/`textureQueryLevels()` 返回占位 `(1,1)` 导致全屏 VS 派生 uv 整体错位（b619 改写为读取每 draw 填的真实尺寸 UBO `DsTexSz`）。b639 与 VK 参考做了多存档回归，作为直通画面基线（但游戏内缺层/半透明阴影等问题仍在后面的画面修复计划里继续收）。
- **读档界面模糊背景 + 3D 色彩 LUT（b646–b654）**：b646 定位到同帧多 pass 合并单次 submit（batch）时 RT 依赖不可靠，默认改 **per-scope submit**；b648 RT 采样套用 guest view swizzle（alpha→ONE），消掉大部分右侧菜单残影；b653/b654 抓到“按 A 打开列表瞬间”的一次性烘焙链（1920×1080 → 1280×720 → 320×180 → 3-tap 乒乓模糊 ×12 → 8×8×8 3D LUT 调色 → 常驻 320×180 模糊底），发现 8×8×8 色彩 LUT 被当 2D `8x8 layers=1` 建、7 个 slice 全被钳到 0。改为 **NVN target 2 3D 体积 RT 按真 3D image 建（`MLN_IMAGE_TYPE_3D` + `2D_ARRAY_COMPATIBLE`），8 个附件用 `baseArrayLayer=ly` 的 2D slice view，采样走 sampler3D 的 3D 视图 + 3D swizzle view**。b654 后读档界面 = 整屏彩色模糊 key art + 模糊 logo + 列表，暗蓝平底/残影/过曝全消失；与 VK 同入口现场对照，背景掩膜 **MAE 0.70 灰度级（修前 19.77）**，背景均值 VK (58.5,53.9,63.5) vs b654 (58.5,53.8,63.4)，槽 1/槽 3 两轮复核通过。
- **HDR 色彩断层（b655）**：b654 后用户真机反馈颜色对了但暗部渐变有可见色彩断层，SDR 截图看不出、VK 后端没有。根因是直通忽略了 NVN RT 的 sRGB twin view 格式覆盖（`setmask&4`，NVN view 0x38 → VK `R8G8B8A8_SRGB`）：线性值直接写进 8-bit UNORM 仅有 20 个线性码，present CPU sRGB 编码步长 1.5–2.5 码，被 HDR10_PQ 输出放大成色带（HDR 是放大器不是根因）。b655 给 RT 图加 `MUTABLE_FORMAT`，新增 `ds_img_fmt_view` 按覆盖格式建 RT/采样视图、管线按 `sRGB` 建、present 对 `srgb_rt` 图不再二次编码。dump 同块背景从 20 个线性码变为 63 个 sRGB 码（步长 1 码），**用户真机目视确认「好了现在看上去没问题了」**（该项只能 HDR 真机验收，SDR 截图几乎无差）。
- **3D 体积 RT 续修（b656–b659，进行中）**：b656 修 3D 体积 RT 带 mip 链时 slice view 的 `baseMipLevel` 落在单 mip 图上导致驱动在 `QueueSubmit` 崩溃（32×32×16 F32 体积按 mip 0..N-1 逐 slice 渲染）；b657–b659 补 32 层深 R8 3D 体积（原来切片上限 16，32×32×32 被截断）、修 swizzle 视图缓存满后每次 lookup 重建 `CreateImageResourceView` 的泄漏/变慢、非颜色 aspect 不做 component swizzle；目前在用 `RTSWZSKIP` 对游戏内和读档界面的 RT swizzle 逐 DImg 二分，游戏内残差还没收口。

### 当前边界

- **默认仍是 `nvn`**；`vulkan` 是之前能玩的 Preview；`mln` 直通已直通上屏但**性能仍很低、游戏内画面仍在收尾**，别把它当成品。
- **Vulkan 还没完全绕开**：`mln` 的绘制主线已直通 `libmaleoon.so`，但 present/HDR 仍走 Vulkan swapchain；Vulkan lowering 目前还作为影子帧执行写回副作用（草地/植被等 swizzle 纹理写回依赖它），所以每帧实际跑 「Vulkan lowering 影子 + 直通渲染」两份。b640/b641 试过 `LARECOMP_MLN_DIRECT_ONLY` 跳过 Vulkan lowering，结果草地/植被大面积消失（Vulkan 图形 pass 的写回不能跳），已证伪并保留为 A/B 开关。
- **PLANCACHE 仍关**：gameplay 加载段 `MlnUpdateGraphicsObjectGroup` 写地址 0 的崩溃还没解；当前每 draw 重建 BindingSet/OG（b643 只池化了 BindingSet，b644 加了纹理/图像查找 LUT）。
- **画面未全对齐**：标题界面、读档界面（标题→A→列表）和 HDR 输出已对齐；游戏内还有缺层、半透明阴影全黑、RT swizzle 残差等在排查（见本地 `doc/画面修复计划-20270101.md` P1/P2）。验证点位少、多为单存档/离线验证。
- **性能才刚起步**：b644 干净基线 1080p 3.765 fps / 720p 手持 4.510 fps；三档目标 1080p 45fps、720p 90fps、540p 120fps 仍很远，详见下面的直通帧率节。

## 自己的东西是哪些

- **MLN 图形层**（`backends/BOTW2MaleoonNative/overlay/runtime/nvn/mln/`）：本肥鱼这边新写的——196 个 `nvn*` 符号的垫片、typed op 的预编码命令缓冲、lowering、shader 缓存、纹理/管线/描述符缓存……全都是新的，不是给 NVN 换个名字。现在有两条 lowering：`mln_vk.c` 的 Vulkan 发射层，以及 `mln_maleoon.cpp` 的原生 Maleoon API 直通 lowering（配合 `mln_direct_shadow.c` 桥接影子渲染器）。同一份 HAP 里用 `-Backend nvn|vulkan|mln` 切换，方便 A/B。
- **鸿蒙适配与构建链**：`overlay/` 里的鸿蒙平台层、HAP 工程、构建脚本、HQF 增量推送那套。
- **文档和踩坑记录**（`doc/`）：方案、任务书、成功经验、失败经验、调试指南都在里面，没有藏私。

## 站在谁的肩膀上

- **NX2Harmony**：本肥鱼的前作，源自 B 站 ID-空洛瞳（kongmuqiu）的原版；这个项目的 HAP 前端、构建脚本、签名/设备那套工具和文档习惯都是从那边搬过来改的。
- **BOTWRecompAndroid**（mamcjr 维护，MIT）：BOTW 后端的上游 runtime（upstream 目录按固定 pin 拉取，改动都放在 overlay 里覆盖）；游戏重编译代码、NVN→Vulkan 的旧实现、HLE、kernel 这些基础都是它的。
- **SavageWindRecomp**（MIT）：上游里引用了不少它的修补思路（帧节奏、Maxwell 翻译细节、描述符缓存、BC4 上传、半分辨率 pass 等），overlay 里继续保留。
- 还有 SDL3 的鸿蒙移植、shaderc、volk 这类第三方；完整的名单和出处见 [参考项目](doc/参考项目.md)。

## 进度总览（2027-01-01 更新）

> 没特别说明的画面/稳定性条目指 `vulkan`（MLN→Vulkan lowering）这条 Preview 线；原生马良直通 `mln` 单列一行。

| 项目 | 现状 |
|---|---|
| 三条后端切换 | 已支持 `-Backend nvn`（默认，NVN→Vulkan 对照）、`-Backend vulkan`（MLN→Vulkan lowering Preview）、`-Backend mln`（MLN→原生 Maleoon API 直通） |
| 游戏 → MLN 前端 → Vulkan / 原生 Maleoon 双 lowering → GPU | 双 lowering 均已跑通；`vulkan` 可玩，`mln` 已直通上屏但性能/游戏内画面收尾中 |
| 主界面 | **100% 对齐**（2026-12-29 确认）：主视觉、透明底 logo、确定按钮、菜单文字全部对上；b359 解除标题/主界面 30fps 锁定，120 模式下可跑到约 120fps |
| 加载提示页 | 已完成：神圣兽 Vah Naboris 页 + 淡出 logo + spinner |
| 读档界面 | 已完成：列表、缩略图、确认框正常；背景冻结模糊遮罩及标题残影问题已收口（b249/b270）；直通线 b654 读档模糊背景与 VK 对齐（MAE 0.70），b655 修 HDR 色带 |
| 游戏内 2D（HUD / 小地图 / 地图页 / `+` 暂停菜单） | **已正常显示**：HUD、小地图与 NVN 对齐；地图页和 `+` 暂停菜单的 2D 文字/图标正常；b270 修掉暂停菜单背景发黑、地图名称/加载六点/游戏内模糊等同源问题；直通线 b542 起也能完整跑通到 `+` 暂停菜单 |
| 进游戏 3D 场景（`vulkan` 线） | **Preview 可玩**：主体地形、角色、光照和绝大部分图层已验证对齐 NVN；**水体波光已解决**（b297）；**苔蔓/崖壁已解决**（b289/b290）；**横纹/撕裂 0057 已解决**（b355） |
| 已知画面问题（`vulkan` 线） | 此前已知问题均已修复（到 b355）；**但验证点位、场景有限，多为离线验证**，暂未发现其他已知画面问题不代表所有场景都绝对没问题 |
| 并发稳定性（`vulkan` 线，b441/b442 已修） | b371 解锁 lowering 后曾出现标题竖纹、加载/游戏内闪烁和绿色竖墙，根因是 lowering 读取的共享 UBO/纹理池/program 等被其他线程并发改写；b441/b442 用 `g_lower_mu` 细粒度互斥 + 冻结列表 pinned 驱逐保护修复，用户确认正常；b428–b433 的 fast-reuse/UBOFIX/SPANPC 等实验已回退，高风险开关默认关闭 |
| 调试工具链 | Graphics Profiler 抓帧对比已接入并作为首选排障手段（[调试指南](doc/调试指南.md)：先抓帧 → 再 passdbg 热停绘 → 最后日志/探针）；直通线另有 PEEK/PEEKRANGE/PEEKSCOPE/TRACE_F64/TRACE_ALL/RTVIEW 等探针与逐 DImg 二分 |
| 原生马良（Mln）直通（`mln` 实验主线） | b448–b513 完成探针/24 shader/真实纹理/读档影子合成/常驻影子；b541/b542 **直通上屏**并跑通全流程；b639 画面基线；b646–b654 修读档模糊背景（3D LUT）；b655 修 HDR 色带（用户确认）；b656–b659 继续补 3D 体积 RT 的 mip/32 层并排查游戏内残差。**当前边界：PLANCACHE=0、Vulkan 影子帧仍保留、游戏内画面收尾中、帧率仍很低** |
| 性能面板 | b453 起在分辨率前标注当前 lowering/后端：`NVN` / `Vulkan` / `Mln` |
| 极简移动端前端 + HQF 增量迭代 | 已完成基础闭环（壳 + CLI + HQF 增量推送） |
| PC 端命令行（`nx2m`） | 已可用（run / input / status / shot / log / stop / saves 存档点位；`run -Backend nvn\|vulkan\|mln`） |

### 帧率

#### 原生马良直通 `mln`（b644 干净基线，2027-01-01）

**1080p 静态 5s 中位：3.38 fps（b639 基线）→ 3.534 fps（b643 BindingSet 池化）→ 3.765 fps（b644 图像/纹理查找 LUT）**

**720p 手持（`LARECOMP_HANDHELD=1`）静态 5s 中位：4.14 fps（b639）→ 4.368 fps（b643）→ 4.510 fps（b644）**

| 档位（b644） | 静态 5s（两窗） | 旋转 `RSTICK_RIGHT:120` 均值 / 最低 | perf 中位帧时 |
|---|---:|---:|---:|
| 1080p | **3.765 fps**（3.689 / 3.841） | 3.404 / 2.396 fps | 270.3 ms |
| 720p 手持 | **4.510 fps**（4.566 / 4.453） | 4.048 / 3.002 fps | 221.5 ms |

- 口径：无探针干净运行，进游戏预热 20–30s，连续 5s 静态帧数；旋转为 `RSTICK_RIGHT:120` 期间约 1s 轮询的瞬时 fps（均值/最低）。b639 是直通画面基线，b643/b644 是第一批性能优化，仍离三档目标（1080p 45fps、720p 90fps、540p 120fps）差约 12–20 倍。
- **b644 1080p 分项（约 270ms/帧）**：draw 68.41ms（bind fill 33.86，其中 snap 10.91；rest 33.69）、submit 68.75ms（排队 4.86；wait 39.88；destroy 23.09，其中 DestroyOG 22.19）、OG 26.34ms（约 3761 个/帧）、keep 0.65ms；另有约 **95ms 未归因**（Vulkan lowering 影子帧 + guest CPU + present）。CPU 提交侧是大头，且每帧 Vulkan lowering 影子和直通渲染两份同时跑。
- **b640/b641 证伪**：`LARECOMP_MLN_DIRECT_ONLY` 跳过 Vulkan lowering 后画面草地/植被大面积消失（Vulkan 图形 pass 的 swizzle 写回 guest heap 是直通采样的数据来源），即使保留 compute 也不行。所以不能靠直接关掉 Vulkan lowering 拿那 ~40–95ms，得让直通侧自己产出写回或缩小影子的职责。
- b643 BindingSet 池化把 `CreateBindingSet`（7.27ms）和 `DestroyBindingSet`（25.33ms）压到接近 0（b643 1080p 3.534fps）；b644 纹理/图像查找 LUT 把 bsfill 37.59→32.98ms，帧时 295.6→270.3ms。剩余最大块：OG 生命周期约 48.5ms/帧（CreateOG 26.3 + DestroyOG 22.2）、bsfill 33.9、rest 33.7、wt 39.9、未归因约 95ms。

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

- **原生马良直通先收画面正确性**：画面修复计划 P1“游戏内缺层，逐个 shader 与 Vulkan 行为一致”和 P2“半透明阴影全黑”还在进行；b656–b659 正在补 3D 体积 RT 的 mip/32 层支持并用 `RTSWZSKIP` 二分游戏内/读档界面的 RT swizzle 残差。每批修完都要跑 group2 槽 1/2/3 + plateau-1226 槽 2 的多存档四角度回归，画面有回归先修画面。
- **直通性能从 b644 基线往上抠（三档目标：1080p 45fps / 720p 90fps / 540p 120fps）**：
  1. **复活 plan cache**：先把 gameplay 加载段 `MlnUpdateGraphicsObjectGroup` 写地址 0 的崩溃解掉（或 loading 段降级、进 gameplay 首帧再启用），目标是回收每帧约 48.5ms 的 OG 创建/销毁开销；
  2. **压每 draw CPU 成本**：b644 仍剩 bsfill 33.9ms（含 snap 10.9ms）+ rest 33.7ms；继续做描述符签名缓存、UBO 增量更新/去重快照、桥接 State 精简；
  3. **削 submit wait 与 Vulkan 影子开销**：wait 39.9ms 要分清是 GPU 真实耗时还是队列/同步空等；约 95ms 未归因里是 Vulkan lowering 影子 + guest CPU + present；长期要让直通侧自己产出 swizzle 写回，才能缩掉/去掉每帧的 Vulkan lowering 影子帧（b640/b641 已证明不能直接关）；
  4. **540p 档位**：需要 guest 可见场景分辨率缩到 540 行（RT 缩放/动态分辨率钩子），先按 720p 同法标定再实现。
  - 所有帧率数字按用户定的口径报：无探针干净运行、预热 20–30s，静态 5s 平均 + 连续旋转镜头 5s 平均/最低（1% low 另注），并附 draw/submit/og/snap 分项与存档机位。
- **保留 `vulkan` Preview 线作回退与参考**：MLN→Vulkan lowering 仍是 `vulkan` 后端可玩 Preview（b442 1080p 29.58 fps），用于对照画面、回退和调试；直通的新改动不能破坏它。
- **扩大验证覆盖**：现在验证点位和场景有限，多为离线验证；后续要把更多存档点位、场景和长流程在真机上跑一遍，重点盯直通与 VK/NVN 的回归对照，补齐边角场景。
- **黑盒复刻 NVN**：没有官方文档，游戏很多决策依赖 NVN 调用副作用，漏一个就整层不画，只能靠日志计数与 dump 逐条对齐；离线 shader 一致性工具已经把能覆盖的 shader 验了一遍，后面继续补缺口。
- **单设备 + 真机成本**：只有一台 MateBook Pro S，一轮全存档四角度对照 ≥1 小时，实验要打包、优先判别力最高的。
- 详细任务和当下阻塞见 [主线任务书](doc/主线任务书.md)，以及本地的 `doc/画面修复计划-20270101.md`、`doc/长任务-帧率优化-20270101.md`。

一轮轮做过的实验和结论都在 [成功经验](doc/成功经验.md)、[失败经验](doc/失败经验.md) 和 [实验记录](doc/实验记录.md) 里，每次执行完就追加；直通对接的踩坑与工具在本地 `doc/Mln对接经验.md`；主方案在 [MLN 接管 NVN 方案](doc/MLN接管NVN方案-2026-12-24.md)。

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
- 切换后端：`nx2m run -Backend nvn|vulkan|mln`（默认 `nvn`）；`vulkan` 是 MLN→Vulkan lowering Preview，`mln` 是原生 Maleoon API 直通实验线。
- 具体命令、环境变量、截图/取日志的方法在 [调试指南](doc/调试指南.md)（排障默认先 Graphics Profiler 抓帧，再 passdbg 热停绘验证）；前端怎么重做在 [前端重构说明](doc/NX2Maleoon前端重构说明.md)；直通线环境变量和调试工具在本地 `doc/Mln对接经验.md`。

目录大致这样：

```
backends/BOTW2MaleoonNative/
  overlay/runtime/nvn/mln/   MLN 图形层（自研）：Vulkan 发射层 + 原生 Maleoon 直通 lowering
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
