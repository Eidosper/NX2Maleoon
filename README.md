# NX2Maleoon

> **大肥鱼先打预防针：本项目仍处于早期，离“打开就能舒服玩”还差得远。** 画面这块的主要工作已经基本完成，大部分图层都验证正确了，这一版还把**水体波光的问题解决了**；目前**苔蔓/崖壁问题还在排查**（已定位到崖壁岩石贴图缺失/被平色覆盖，不是 alpha 的锅），另外**帧率还很低**，还有**画面横纹**这类少量 bug 待修。具体进度往下翻，哪里行、哪里不行本肥鱼都照实写。

把《塞尔达传说 旷野之息》做成鸿蒙原生应用的新家：图形层自己写，叫 MLN，直接接管游戏的全部图形调用。

目标链路是：

```
游戏代码 → MLN API / 预编码命令缓冲 → Vulkan（Maleoon 驱动）→ GPU 命令处理器
```

游戏只看得见 MLN，全程没有 NVIDIA 的 API，也不做 NVN 翻译。MLN 是 Vulkan 语义的自研图形层，向下调的还是华为的 Vulkan/Maleoon 驱动——**没有跳过 Vulkan**；华为那个低层的 Mln 跟这个 MLN 不是一回事，别混。

## 大肥鱼的欢迎辞！

大家好我是大肥鱼。

这个项目叫 **NX2Maleoon**。背景一句话：NX2Harmony 里 BOTW 后端 `botwrecomp` 的优化到头了，瓶颈卡在中间层上；所以把 BOTW 这个后端单独拆了出来（目录改名 `BOTW2MaleoonNative`），前端也准备换成自己的极简壳，然后拿一套自己写的 MLN 图形层把原来的 NVN → 翻译 → Vulkan 那条链整个替掉。说白了就是“绕开中间层”，能不能成、能快多少，本肥鱼不敢先吹，先把进度老老实实记在这。

先说清楚现在能干什么、不能干什么，免得白高兴：

- **能正常跑的**：还是原来的 NVN 后端（`LARECOMP_BACKEND=nvn`，默认）。它保留下来当对照，做 A/B 用，靠它现在至少能正常进游戏。
- **还在开发的**：MLN 后端（`LARECOMP_BACKEND=mln`）。**主界面已经 100% 对齐**：标题/主界面、加载提示页、读档界面这些 2D 链路，以及进游戏后的 **HUD、右下角小地图、地图页、`+` 暂停菜单**都能正常显示；3D 场景的大部分图层也已经验证正确，**这一版解决了水体波光的问题**，主要画面工作基本收口。现在还欠的是：**苔蔓/崖壁问题还在排查**（用 Graphics Profiler 同机位抓帧对比后，确认不是苔蔓透明度/alpha，而是崖壁岩石贴图缺失、被蓝灰平色覆盖，下一步查抓帧 XML 的资源绑定），**画面横纹**这类少量 bug 待查，以及**帧率还很低**（本轮 R-10 干净基线 MLN 约 6.1 fps，NVN 基准约 27.9 fps，差约 4.6×；已经做了第一轮 CPU lowering 热点清理，CPU 多线程优化方案也已离线做完，离能玩还远）。**画面基本对了不等于能玩，整体依然远未完工**。
- 前端也在重做：移动端极简壳和 `nx2m` 命令行已经能拿来跑测试（切后端、注入输入、抓图、拉日志），HQF 增量推送也走通了。

欢迎有技术的朋友 Fork、提 issue 或者直接联系作者，一起把它推到底。

当前的合作者：

- [RzdPai](https://github.com/RzdPai)：提供了大量Maleoon相关资料
- [phoneixSH](https://github.com/phoneixSH)：提供了Astra辅助review项目

## 三种主流路线，以及本鱼在走的这条

想让《旷野之息》这类游戏在手机/鸿蒙设备上跑起来，现在主流就三条路：

| 路线 | 怎么做 | 性能 | 本项目里的位置 |
|---|---|---|---|
| **① 模拟器模式** | 跑一个 Switch 模拟器：CPU 指令翻译（JIT）+ 系统服务模拟 + Maxwell/NVN → Vulkan 翻译，整台 Switch 都在软件里模拟 | 最慢：指令翻译、系统模拟、GPU 翻译层层叠加，还不用改游戏（别的游戏也能跑） | 不走这条 |
| **② 原生编译 + 图形拦截（NVN 模式）** | CPU 代码静态重编译成宿主的 C/ARM 原生代码直接跑；但游戏里照样调 NVN，需要拦下 `nvn*` 调用再翻译成 Vulkan（NVN→Vulkan 翻译层）+ HLE 系统服务 | 比模拟器明显快一档：CPU 不再是模拟执行，主要开销剩 NVN→Vulkan 的中间翻译层；目前能正常玩 | 本项目 `LARECOMP_BACKEND=nvn`，留作对照基准（默认） |
| **③ 原生编译 + 自研 MLN 图形层直接接管（本项目）** | CPU 同样原生重编译；图形不翻译 NVN 了：自研 MLN 图形层（Vulkan 语义）把 `nvn*` 调用直接录成预编码命令缓冲，lowering 后由自己的发射层直接调 Vulkan（华为 Maleoon 驱动） | 理论上限最高：省掉 NVN→Vulkan 逐条翻译/映射的中间层开销；但工程量最大，目前画面主要工作基本完成（水体波光已解决，苔蔓/崖壁问题排查中），R-10 帧率优化刚起步，CPU 多线程方案已规划 | `LARECOMP_BACKEND=mln`，正在开发 |

一句话：① 是「全模拟」，② 是「原生 CPU + NVN 翻译」，③ 是「原生 CPU + 自研 MLN 图形层直连 Vulkan 驱动」。本鱼从 ② 出发，目标是 ③——绕开 NVN→Vulkan 中间层，能不能比 ② 快、快多少，等能跑起来拿实测说话，不先吹。

**别理解岔了**：③ 没有跳过 Vulkan，也不是华为那个底层 `Mln` 接口。MLN 只是把原来的 NVN→Vulkan 翻译层换成自己的「预编码命令缓冲 + 发射层」，最后仍然走 `vkCmd*` / `vkQueueSubmit` 到华为自带的 Vulkan/Maleoon 生产驱动上（HDR Vivid、XEG、LSFG、帧率 pacing 这些系统效果链也照旧保留）——省掉的是中间翻译层，不是驱动。

## 自己的东西是哪些

- **MLN 图形层**（`backends/BOTW2MaleoonNative/overlay/runtime/nvn/mln/`）：本肥鱼这边新写的——196 个 `nvn*` 符号的垫片、typed op 的预编码命令缓冲、lowering、到 Vulkan 的发射层、shader 缓存、纹理/管线/描述符缓存……全都是新的，不是给 NVN 换个名字。同一份 HAP 里可以用环境变量 `LARECOMP_BACKEND=nvn|mln` 切后端，方便 A/B。
- **鸿蒙适配与构建链**：`overlay/` 里的鸿蒙平台层、HAP 工程、构建脚本、HQF 增量推送那套。
- **文档和踩坑记录**（`doc/`）：方案、长任务、成功经验、失败经验、调试指南都在里面，没有藏私。

## 站在谁的肩膀上

- **NX2Harmony**：本肥鱼的前作，源自 B 站 ID-空洛瞳（kongmuqiu）的原版；这个项目的 HAP 前端、构建脚本、签名/设备那套工具和文档习惯都是从那边搬过来改的。
- **BOTWRecompAndroid**（mamcjr 维护，MIT）：BOTW 后端的上游 runtime（upstream 目录按固定 pin 拉取，改动都放在 overlay 里覆盖）；游戏重编译代码、NVN→Vulkan 的旧实现、HLE、kernel 这些基础都是它的。
- **SavageWindRecomp**（MIT）：上游里引用了不少它的修补思路（帧节奏、Maxwell 翻译细节、描述符缓存、BC4 上传、半分辨率 pass 等），overlay 里继续保留。
- 还有 SDL3 的鸿蒙移植、shaderc、volk 这类第三方；完整的名单和出处见 [参考项目](doc/参考项目.md)。

## 现在的进度（2026-12-29）

| 目标 | 现状 |
|---|---|
| 游戏 → MLN API / 预编码命令缓冲 → Vulkan → GPU，链路里没有 NVN/NVIDIA | MLN 后端已可切换并真正接管（不再回退 NVN） |
| 同一 HAP 可切 NVN / MLN 做 A/B | 已支持（`LARECOMP_BACKEND=nvn\|mln`） |
| 主界面正确 | **100% 对齐**（2026-12-29 确认）：标题/主界面主视觉、透明底 logo、确定按钮、菜单文字全部对上 |
| 加载提示页正确 | 已完成：神圣兽 Vah Naboris 页 + 淡出 logo + spinner |
| 读档界面正确 | 已完成：列表、缩略图、确认框能显示，背景冻结模糊遮罩及标题残影问题已收口（b249/b270 一串修复） |
| 游戏内 2D（HUD / 右下角小地图 / 地图页 / `+` 暂停菜单） | **已正常显示**：HUD 与小地图和 NVN 对齐，地图页和 `+` 暂停菜单 2D 文字/图标正常；b270 还修掉了暂停菜单背景发黑、地图名称/加载六点/游戏内模糊等同源问题 |
| 进游戏 3D 场景 | **大部分图层验证正确**：主体地形、角色、光照和绝大部分图层已经对齐 NVN，**水体波光问题已解决**（b297 默认修复水面/光照 pass 的提交流程）；**苔蔓/崖壁问题还在排查**：Graphics Profiler 同机位抓帧确认不是 alpha/透明度问题，而是 MLN 崖壁岩石贴图缺失、被蓝灰平色覆盖，下一步按抓帧 XML 对比资源绑定 |
| 性能 / 帧率 | **仍然是最大短板**：本轮 R-10 首轮优化把干净帧率从 b277 的 3.25 fps 提到 b288 的 6.12 fps（约 1.9×）；同机 NVN 基准约 27.9 fps，仍差约 4.6×。已离线完成 [CPU 执行路径多线程优化方案](doc/CPU执行路径多线程优化方案-20261229.md)：MLN 当前全在游戏线程串行 lowering，下一步先做渲染线程 + 同步 lag（预估 ~8 fps），再做 lower 内部优化（~11→16 fps） |
| 少量画面 bug | **画面横纹/彩色短条**等少量问题仍存在（关 HDR 仍在、位置随机，0057 跟踪中），后续继续排查 |
| 调试工具链 | Graphics Profiler 抓帧对比已接入并作为首选排障手段（[调试指南](doc/调试指南.md) 已重构为「先抓帧 → 再 passdbg 热停绘 → 最后日志/探针」） |
| 极简移动端前端 + HQF 增量迭代 | 已完成基础闭环（壳 + CLI + HQF 增量推送） |
| PC 端命令行（`nx2m`） | 已可用（run / input / status / shot / log / stop / saves 存档点位） |

### 接下来的重点（2026-12-29）

- **帧率（头号）**：画面主要工作已经基本完成，现在最突出的短板就是帧率——b288 干净约 6.1 fps vs NVN 约 27.9 fps（约 4.6×）。R-10 第一轮已完成 CPU lowering/描述符/屏障热点清理（3.25 → 6.12 fps，+88%）。离线分析确认 MLN 目前把录制、lowering（~80 ms）、present、同步全压在游戏线程上，`nvnQueueSubmitCommands` 还全程持锁；下一步按 [CPU 执行路径多线程优化方案](doc/CPU执行路径多线程优化方案-20261229.md) 落地：P0 先做 MLN 渲染线程 + fence 转译等待 + 同步 lag（预估 7.8–8.0 fps，+30%），P1 再做 lower 内部（desc≈30 ms、bar≈12 ms、span 36 MB/帧）压到 ~11→16 fps。NVN 本身已多线程且 GPU-bound，不再重复加线程。
- **苔蔓/崖壁问题**：已用 Graphics Profiler 抓同机位 MLN/NVN 帧（`mln_tt3.rdc` / `nvn_tt.rdc`）对比，确认不是苔蔓 alpha，而是 MLN 崖壁岩石贴图缺失/画成大块蓝灰平板多边形；下一步从抓帧 XML 找该材质 draw 的纹理绑定/管线差异。调试图和结论见 `doc\实验记录.md` 0301。
- **少量画面 bug**：画面横纹/彩色短条等少量问题待查（关 HDR 仍存在、位置随机，NVN 同链路正常，0057 继续跟踪）。
- **黑盒复刻 NVN**：没有官方文档，游戏很多决策依赖 NVN 调用副作用，漏一个就整层不画，只能靠日志计数与 dump 逐条对齐。
- **单设备 + 真机成本**：只有一台 MateBook Pro S，一轮全存档四角度对照 ≥1 小时，实验要打包、优先判别力最高的。
- 详细版见 [主线任务书 §0.5 当下困境与阻塞](doc/主线任务书.md)。

一轮轮做过的实验和结论都在 [成功经验](doc/成功经验.md) 和 [失败经验](doc/失败经验.md) 里，每次执行完就追加；主方案在 [MLN 接管 NVN 方案](doc/MLN接管NVN方案-2026-12-24.md)。

## 开发向的说明

这个仓库短期内主要是**本地构建**用的，还没有一键安装包。真要自己编：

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
doc/                         方案、经验、调试指南、参考项目
```

`log/`、`work/`、`prepared/`、`temp/` 都是本地产物，已在 `.gitignore` 里，不随仓库分发。

## 不包含什么

- **不带游戏本体、密钥、存档**，也不带重编译出来的 `botwgame.so`。请用你自己合法拥有的《旷野之息》1.9.0 文件。
- 许可：各上游的许可见 [参考项目](doc/参考项目.md)；本仓库自己的 LICENSE 还没定，先别当它已经开源了。