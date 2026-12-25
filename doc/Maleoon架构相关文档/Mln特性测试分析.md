# Mln 特性测试日志分析

> 分析对象：`doc/Maleoon架构相关文档/Mln特性测试.txt`（104 行，RzdNX 自测日志）
> 分析日期：2026-12-25
> 关联文档：`华为马良920GPU架构分析.md`、`马良简要公开信息.md`；项目侧对照 `doc/MLN接管NVN方案-2026-12-24.md`、`doc/MLN全量交付实现方案-2026-12-24.md`、`doc/失败经验.md`、`doc/成功经验.md`

---

## 1. 结论速览

这份日志是 **RzdNX 运行时在 HarmonyOS 真机上的一组分层自测**，覆盖「native gate → NSO 链 → kernel/HLE → NVN HLE → Mln 设备与图形管线 → XComponent 呈现 → OHAudio」整条链路。

- **总体结果：23 个 `RESULT` 行中 21 PASS、2 FAIL**，另外 Mln 设备自测的 22 条细项全部 `rc=0`。
- **图形侧全绿**：Mln 设备能力、Maxwell→SPIR-V→Mln 管线、NVN 绑定布局与状态映射、UBO/顶点/纹理/索引/采样器端到端 readback、4 组 XComponent 呈现用例全部通过。
- **两处失败都在「拉起游戏」的启动链，而非图形链路**：`appletOE` HLE 复合断言 FAIL、内存内 ExeFS 启动时 `cannot map guest stack`。日志末尾 `game: idle / extract: idle / inspect: idle` 也印证本轮未真正进入游戏。
- **设备能力画像与本项目既有实测高度一致**：`BC=0`、`int64=0`、`float64=0`、`unified_type=0`、CPU/GPU 地址直通，可作为 Mln/NVN 后端选型的又一份真机能力证据。

---

## 2. 测试分组与结果统计

| # | 测试组（日志标题/结果行） | 结果 | 关键观测 |
|---|---|---|---|
| 1 | `RzdNX native gate self-test (C11 + AArch64 asm)` | PASS | `register=0 rc=0 calls=1 svc=0x7f args=0x1111,0x2222,0x3333` |
| 2 | `CHAIN RESULT`（NSO rewrite+loader+gate chain） | PASS | `nrc=0 mrc=0 gates=8 rc=0 calls=1 timer=2/1 tpidr=0x1234` |
| 3 | `RELAY RESULT`（NSO relayed chain） | PASS | `window+0x100000000` 远端窗口链 `mrc=0 rc=0` |
| 4 | `MEM RESULT` | PASS | `SetHeapSize=handled base=0x6030000000 heap=0x6030000000/0x200000`，QueryMemory/MapMemory PASS（`map=0 unmap=0`） |
| 5 | `IPC RESULT` | PASS | `ConnectToNamedPort/SendSyncRequest/TIPC/CMIF`，`handle=0x101 cmd=0x77` |
| 6 | `HLE RESULT`（time:u） | PASS | `ISystemClock::GetCurrentTime: now=1798190641` |
| 7 | `THREAD RESULT` | PASS | CreateThread/StartThread/guest stack/TLS/Wait |
| 8 | `HLE2 RESULT`（acc:u0） | PASS | `GetUserCount`、`GetLanguageCode` setter |
| 9 | `HID RESULT` | PASS | `IAppletResource → shared memory MapSharedMemory` |
| 10 | **`AM RESULT`** | **FAIL** | `appletOE → focus/IsVrMode/GetDisplayVersion/health-warning: version=1.9.0 ok=FAIL` |
| 11 | `PROFILE RESULT` | PASS | `am/set` 覆写 `1.8.2/ja/handheld/1280x720` |
| 12 | `NVN RESULT` | PASS | `nvnDeviceGetInteger(0)=55` |
| 13 | `VI/HID/AUDIO/FS RESULT` | PASS | 五项高层 HLE `vi=1 hid=1 motion=1 audio=1 fs=1` |
| 14 | `KERNEL SYNC RESULT` | PASS | `pid=1 info=1 tmem=1 waitaddr=1` |
| 15 | **`GAME LAUNCH RESULT`** | **FAIL** | 内存内 ExeFS 启动 `rc=-1 marks=0 version=190 err=game launch: cannot map guest stack` |
| 16 | `HLE3 RESULT` | PASS | `pctl restriction`、`aoc CountAddOnContent`；同段 shared font BFTTF PASS（`loadstate=1 size=342084 marker=0x18029a7f source=/system/fonts/HarmonyOS_Sans.ttf`） |
| 17 | `MAIN RESULT` | PASS | NVN shader cache / runtime(Maxwell→GLSL→SPIR-V) / program 阶段与元数据 / command buffer 录制 / queue submit+present+fence / texture+sampler pools；主线程 TLS/TLR attach |
| 18 | `RzdNX Mln device self-test (C11)` | PASS | 22 条细项全部 `rc=0`（详见 §3） |
| 19 | `Mln swapchain present test (XComponent)` | PASS | acquire/clear/present: ok |
| 20 | `Mln swapchain triangle draw+present test` | PASS | draw triangle + present: ok |
| 21 | `Mln swapchain textured present test` | PASS | 采样 4×4 纹理 → swapchain + present: ok |
| 22 | `RzdNX NVN window present -> XComponent` | PASS | `nvnQueuePresentTexture → HAP callback → Mln texture upload → swapchain present: ok` |
| 23 | `RzdNX OHAudio tone test` | PASS | 0.5s 440Hz stereo F32 音调写入并排空队列 |

**统计口径**：以 `RESULT:` 行计 21 PASS / 2 FAIL；以细项计，除 `AM` 与 `GAME LAUNCH` 外，所有 `rc=0` 与 `ok` 断言均通过，无半途崩溃或超时迹象。

---

## 3. 设备与驱动能力画像

自测头四行给出了 Mln 设备的核心能力基线：

```
driver=0xb910b669 unified_type=0 heap=11244 MB
features: multiDrawIndirect=1 BC=0 ETC2=1 ASTC=1 int64=0 float64=0 aniso=1
dynIdx: sampled=1 ssbo=1 simg=1 ubo=1 maxDrawIndirect=4294967295
4KB buffer: rc=0 cpu=0x70dff59000 gpu=0x70dff59000 match=YES
```

| 能力项 | 值 | 含义与对后端的影响 |
|---|---|---|
| `driver=0xb910b669` | 驱动标识 | 需与项目 G0 判红的 v500 驱动、MateBook Pro S（Maleoon 935）/ XT2（Maleoon 955）基线核对是否同一版本，不宜跨机直接套用结论 |
| `unified_type=0` + `heap=11244 MB` | 统一内存、约 11 GB 堆 | 与架构文档「主处理器和 GPU 硬件缓存一致性 / 统一内存」一致 |
| `4KB buffer cpu==gpu match=YES` | 地址直通 | **零拷贝成立**：CPU 指针可直接作为 GPU 地址使用；对应项目 M1 硬约束 A（缓冲地址直通 guest 虚拟地址） |
| `BC=0` | 不支持 BC1–BC7 硬件采样 | 必须 CPU 解码成 RGBA8/R8/RG8 等通用格式再上传（与项目 `b107` 引入 `bcdec`、`S-019` 结论一致） |
| `int64=0` / `float64=0` | Shader 无 64 位整数/浮点能力 | Maxwell 翻译前必须设 `maxwell_no_int64`，否则 SPIR-V 带 `Int64` capability 被驱动拒建管线（对应项目 `b59→b60` 失败经验） |
| `ETC2=1` `ASTC=1` `aniso=1` | 原生支持 | 移动端常用压缩格式与各向异性过滤可用 |
| `multiDrawIndirect=1` | 支持 | 有利于压低大量 draw call 的提交开销（项目 M1 热点：`nvnBufferGetAddress` 213,040/s、`nvnCommandBufferBindUniformBuffer` 105,870/s） |
| `dynIdx` 四项全 1 | sampled / ssbo / simg / ubo 动态索引全开 | descriptor 动态索引无能力短板 |
| `maxDrawIndirect=4294967295` | 无低上限 | 实际仍受 buffer 容量与校验约束，需按真实游戏大 batch 压测 |

---

## 4. Mln 设备自测 22 条细项拆解

所有细项均 `rc=0`，可按能力域归为五类：

**① 零拷贝与计算**
- `4KB buffer: rc=0 cpu=0x70dff59000 gpu=0x70dff59000 match=YES`
- `zero-copy compute (1024 uint32 +1): rc=0`

**② 压缩纹理与上传**
- `BC7 decode -> RGBA8 optimal image (transfer upload) -> sample: rc=0`
- `BC1 native image (block + transfer upload) sample: rc=0`
- `NVN BC4 2-level texture upload: rc=0`
- `NVN texture object -> Mln upload: rc=0`

**③ 着色器翻译与管线**
- `runtime Maxwell SPIR-V -> Mln graphics pipeline: rc=0`
- `NVN -> Mln binding layout mapping: rc=0`
- `GLSL UBO shaders -> Mln pipeline (2 binding sets): rc=0`

**④ NVN 命令流到 Mln 的端到端读回**
- `graphics 64x64 clear+triangle: rc=0`
- `GLSL UBO draw -> Mln 64x64 readback: rc=0`
- `NVN test program (GLSL) -> Mln UBO draw: rc=0`
- `NVN command buffer UBO draw -> Mln readback: rc=0`
- `NVN queue submit UBO draw -> Mln readback: rc=0`
- `GLSL vertex buffer+UBO+texture -> Mln 64x64 readback: rc=0`
- `NVN command buffer indexed vertex+texture+sampler draw -> Mln readback: rc=0`

**⑤ 状态映射（6 大项）**
- `channel mask`、`blend`、`polygon cull`、`depth state + D32 attachment`、`viewport`、`scissor` → 全部 `Mln pipeline: rc=0`

**解读**：这组用例的价值在于**从 NVN 语义到 Mln 管线不是单点打通，而是「翻译 + 绑定布局 + 状态机 + 提交 + 读回」成链通过**。特别是 `NVN command buffer indexed vertex+texture+sampler draw -> Mln readback` 与 `NVN queue submit UBO draw -> Mln readback`，已经覆盖了实际游戏帧的基本组成单元。

**需要注意的一处表面矛盾**：`features: BC=0` 与 `BC1 native image (block + transfer upload) sample: rc=0` 并存。可能解释为驱动仅允许 BC1 格式做 transfer 用途、或该用例内部走了 CPU 解码/格式回退，但日志本身未给出 `VkFormat` 与 `tiling` 细节。**按项目 `b107` 的实测教训（BC 块直传导致 p26 花屏），仍应把「BC 统一 CPU 解码为 RGBA8/R8/RG8 后上传」作为默认策略**，不要仅凭这条 `rc=0` 启用原生 BC 采样。

---

## 5. 呈现链路分析

四条 XComponent 用例逐层递进，全部 PASS：

1. `acquire/clear/present` —— 交换链基础闭环；
2. `draw triangle + present` —— 图形绘制结果上屏；
3. `sample 4x4 texture -> swapchain + present` —— 纹理采样结果上屏；
4. `nvnQueuePresentTexture -> HAP callback -> Mln texture upload -> swapchain present` —— **最关键的一条**：证明 NVN 窗口呈现纹理可通过 HAP 回调接入 Mln 上传并上屏，即 NVN→Mln 的窗口/呈现桥接可行。

这与本项目 S11「present 探针」的目标（`mlnVkPresent` → `vk_mln_present_image()`，与 legacy 共用同一平台 swapchain）方向一致，可作为窗口对接的参考实现路径。

---

## 6. 两处失败分析

### 6.1 `AM RESULT: FAIL` —— appletOE HLE 复合断言未通过

```
kernel HLE appletOE -> focus/IsVrMode/GetDisplayVersion/health-warning: version=1.9.0 ok=FAIL
AM RESULT: FAIL
```

- **观测**：`version=1.9.0` 已被正确读出（与另一处 `version=190` 相互印证，190 即 1.9.0 的版本编码），但整条复合断言 `ok=FAIL`。
- **推断**：`focus` / `IsVrMode` / `GetDisplayVersion` / `health-warning` 四项中至少一项返回值或事件行为不符合预期；由于版本值正确，嫌疑集中在 **health-warning（健康警告确认状态）** 或 **focus/IsVrMode 的状态事件同步**。此处为基于日志的推断，需拆开四项分别打点确认。
- **影响**：属于系统服务 HLE 模拟缺口，不直接影响 Mln 图形能力；但游戏启动流程通常会查询 focus、VR 模式与健康警告， unresolved 会阻塞正常进入游戏。

### 6.2 `GAME LAUNCH RESULT: FAIL` —— 内存内 ExeFS 启动无法映射 guest stack

```
kernel in-memory exefs launch: rc=-1 marks=0 version=190 err=game launch: cannot map guest stack
GAME LAUNCH RESULT: FAIL
```

- **观测**：`rc=-1`、`marks=0`、`version=190`（1.9.0），错误信息明确指向 `cannot map guest stack`，发生在 ExeFS 内存加载后的 guest 栈映射阶段。
- **与 `THREAD RESULT: PASS` 不矛盾**：线程自测中的 `guest stack` 是小型、受控的栈；游戏主进程的栈尺寸/地址范围/权限要求大得多。结合 `MEM RESULT` 的 `base=0x6030000000 heap=0x6030000000/0x200000`，可疑方向包括：栈大小超过当前 `SetHeapSize` 可用区间、栈地址与堆/映射窗口冲突、页对齐或内存权限标志不匹配、`marks=0` 提示的映射表/标记尚未建立。**以上均为待核实假设，需查看 MapMemory 参数与返回码定位**。
- **影响**：这是**端到端游戏验证的硬阻塞**。末端 `game: idle / extract: idle / nsp: .../game.nsp / update: (空) / keys: .../prod.keys / inspect: idle` 表明本轮只跑了自测台，未拉起游戏本体、未做 NSP 提取或检查。

---

## 7. 与 NX2Maleoon 项目的交叉印证

| 日志证据 | 项目侧对应事实 | 结论 |
|---|---|---|
| `BC=0` | `[vk-cap] ... BC 0 ASTC 1`；b107 CPU 解码 BC4 根除 p26 花屏；S-019 压缩纹理原生上传 | 能力基线一致，**BC 必须 CPU 解码** |
| `int64=0 float64=0` | b59 `SPV01: Unsupported capability (11)` → b60 设 `maxwell_no_int64` | 翻译器全局开关必须按设备能力预设 |
| `unified_type=0` + `cpu==gpu match=YES` | M1 硬约束 A：缓冲地址直通 guest 虚拟地址，禁止拷贝 | 零拷贝路线成立 |
| `NVN shader runtime (Maxwell->GLSL->SPIR-V)` + `runtime Maxwell SPIR-V -> Mln graphics pipeline` | `mln_shader.c` + `maxwell_translate_bounded` | 翻译→管线链路有独立真机证据 |
| `NVN window present -> XComponent` | S11 present 探针 / `mlnVkPresent` | 窗口桥接可行，可参考其回调顺序 |
| `multiDrawIndirect=1`、动态索引全开 | M1 调用面热点（bind / address 高频） | 具备批提交与 descriptor 动态索引能力基础 |

**边界提醒**：本日志全部是最小用例（64×64 clear+triangle、1024 uint32 compute、4×4 纹理），**未覆盖**真实游戏的复杂着色器、多渲染目标、大尺寸/压缩纹理、多线程并发、计算→图形同步与长时间稳定性/性能；且 `driver=0xb910b669` 与项目基线设备/驱动是否一致尚待核对。因此它证明的是「Mln 基础能力可用」，而非「游戏可跑、性能达标」。

---

## 8. 建议的后续动作

| 优先级 | 动作 | 目的 |
|---|---|---|
| P0 | 拆开 `appletOE` 四子项分别断言，定位 `ok=FAIL` 的具体项（优先 health-warning / focus） | 消除启动链 HLE 缺口 |
| P0 | 定位 `cannot map guest stack`：打印 ExeFS 启动时的 stack base/size、MapMemory 参数与返回码、`SetHeapSize` 后的堆边界、以及 `marks=0` 的含义 | 解除游戏拉起硬阻塞 |
| P1 | 核实 `BC1 native image ... rc=0` 实际使用的 `VkFormat`/tiling 与是否走了解码；将 `BC=0`、`int64=0`、`float64=0` 固化为设备能力门禁，联动 `bcdec` 与 `maxwell_no_int64` | 避免 BC 花屏与 Int64 管线失败复发 |
| P1 | 确认 `driver=0xb910b669` 对应的芯片/驱动版本，与项目 G0 判红（v500）及 MateBook Pro S / XT2 基线做一次能力矩阵对齐 | 保证结论可跨设备引用 |
| P2 | 将 22 条 Mln 用例扩展为压力/回归集：多 RT、D32/深度+模板组合、MSAA、大纹理、compute→graphics barrier、连续多帧 present、多线程并发 | 从「最小用例 PASS」推进到「真实帧可跑」 |
| P2 | 与 `LARECOMP_MLN_SELFTEST` 用例编号和证据格式对齐，并记录每个用例实际调用到的代码路径 | 防止「selftest 全 PASS 但新路径一次没执行」（`失败经验.md` F-005） |
