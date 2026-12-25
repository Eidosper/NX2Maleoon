# hy4flash 杂活派单 · 第三期（NVN 基准侧）— LARECOMP_PROBE 探针基线 + 缺失 fs 实测 + 加载 pass 时间线

> 给 hy4flash：和前两期一样，**只做测试 / 拉日志 / 统计 / 出参考结论**，不改 C 代码、不重编、不装包；全程 `-Backend nvn`（MLN 侧由主 agent 自己跑）。
> 开工前先读：`doc\调试指南.md`（§3 nx2m CLI、§5 passdbg）、`doc\pass与shader功能记录.md`（§15 3D 场景 / §16 地图）、`doc\HY41任务回单\HY41F-第二期结果回单.md`。第一期派单的红线、速查、交作业格式继续有效，本文件只写第三期的新任务。
>
> **背景（2026-12-25 晚，主 agent b123 之后）**：
> - 主 agent 对齐了 NVN HUD `f13307` 与 MLN HUD `f2413`/`f10272` 的 3D 段（实验 0098，见 `doc\实验记录.md`），只找到两处结构差异：
>   ① **MLN 在游戏内每帧还在跑一个 64×64 带 depth 的 pass**（`f2413` p7 = 302 draws、`f10272` p7 = 201 draws），其 fs/vs key 集合与 NVN **加载 tips 帧** `f3522` p6（201 draws）完全一致；NVN 游戏内只有 p07 的 8 个 `fdfa1d1c`（64×64 无 depth）——被 MLN 拆成 p8–p15。
>   ② **MLN 主几何 p22 比 NVN p08 少 404 draws / 10 个 fs key**（连成整段，像是游戏自己没提交）：`477912f7`(199) `2292aa78`(96) `51dac6ea`(36) `5f131055`(26) `b356096b`(18) `80c9a5f7`(15) `30571617`(11) `69c0a04e`(1) `389c139e`(1) `140f279b`(1)；对应 vs→fs 对：`83893369→477912f7`、`9dbc440c→2292aa78`、`874a4af1→51dac6ea`、`4750422b→5f131055`、`739b9081→80c9a5f7`、`7ecf3d59→30571617`、`98b1f037→b356096b`、`2c003e4a→b356096b`、`29f6c04f→69c0a04e`、`dda62768→389c139e`、`487d8644→140f279b`。
> - MLN 的 compute dispatch 是空操作（`ms` 里 `MS_DISPATCH`），但实机 NVN（`LARECOMP_SKIP_CS=store`）也 `0 dispatches` 而画面正常 → 先不把 compute 当第一优先级。
> - 用户还补充：**画面横纹闪烁时伴随少量撕裂**（仅 MLN 侧看到，NVN 无此现象）——属主 agent 的 MLN 侧排查范围，本期不用管。
> - **b123（patch 3000049）已推送**：双后端（NVN + MLN）都加了 `LARECOMP_PROBE=1` 事件探针，输出统一前缀 `[probe] `。MLN 侧主 agent 已冒烟确认有输出（title 阶段：`rc`、`mln.syncwait`、`mln.ts`、`mln.acq`、`mln.fence`、`mln.flushrng`、`mln.invalrng`、`stats who=mln ...` 都有）。NVN 侧还没人跑过，**S1 就是第一次验证**。

## 0. 进度

| # | 任务 | 状态 | 结论落点 | 结果一行 |
|---|---|---|---|---|
| S1 | NVN `LARECOMP_PROBE=1` 探针基线（title → tips → HUD） | ■ | `doc\HY41任务回单\HY41F-第三期结果回单.md` + 证据 `log\HY41F-evidence-20261225-0099-nvn-probe\` | 2026-12-25 14 个 rc 槽、0/14 次游戏消费 counter、HUD dispatch 750–860/2s（默认路径）、fencesync_cmd 0；落 `HY41F-第三期结果回单.md` §1 + 0099 |
| S2 | 10 个「MLN 缺失 fs」NVN skipfs 实测 | ■ | `doc\pass与shader功能记录.md` §15 补 + 实验记录新一条 | 2026-12-25 10 个 key 全部 0.65×–1.03× 噪声、无显著变化；落 §15 补 + 0100 |
| S3 | NVN 加载 → HUD 的 64×64 加载 pass 时间线（可选，时间够再做） | ■ | `HY41F-第三期结果回单.md` + 证据 `…-0100-…\` | 2026-12-25 5 时刻 dump 确认 64x64 带 depth pass 只在加载/过渡期时有时无、进 HUD 即稳定消失；落 `HY41F-第三期结果回单.md` §3 + 0101 |

## 1. 红线 / 速查（前两期同款）

- 设备鸿蒙 PC MateBook Pro S：**绝不** `power-shell suspend` / 按电源键 / uinput 唤醒；结束只 `nx2m.ps1 stop`。每轮收尾 `passdbg_cli.py skipfs ""`、`attctl ""`、`stop`。
- 只用 NVN，不改源码、不 build、不 install。一切走 `nx2m.ps1` / `passdbg_cli.py`。b123 已推送，**不要重装**。
- **文件名一律 `HY41F-` 前缀**；证据目录 `log\HY41F-evidence-20261225-<编号>-<代号>\`；实验编号从 **0099** 往后接（0094–0097 是第二期，0098 是主 agent 的）；`doc\实验记录.md` 末尾追加 `## 00NN 代号（2026-12-25）`；文档只追加不删改旧内容。
- 快捷命令：
  ```powershell
  $env:HDC_SERVER_PORT = '8710'
  $cli  = 'D:\NX2Maleoon\backends\BOTW2MaleoonNative\scripts\nx2m.ps1'
  $py   = 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe'
  $pdbg = 'D:\NX2Maleoon\tools\passdbg_cli.py'
  pwsh -File $cli run -Backend nvn -EnvExtra "LARECOMP_PROBE=1" -MinFrames 500 -TimeoutSec 240
  pwsh -File $cli input "A:24"; Start-Sleep 3; pwsh -File $cli input "A:10"; Start-Sleep 2; pwsh -File $cli input "A:10"
  # 等 12~15 s 是加载 tips 页；再等 20~30 s 进游戏 HUD（HUD 后多等 ≥20 s 再拉 log，保证 in-game 段有足够采样）
  pwsh -File $cli shot "D:\NX2Maleoon\log\HY41F-evidence-…\HY41F-xxx.jpeg"
  pwsh -File $cli log  "D:\NX2Maleoon\log\HY41F-evidence-…\HY41F-xxx.log"
  & $py $pdbg skipfs "9f7e15ce" ; & $py $pdbg skipfs ""
  ```
- `-EnvExtra` 多个键值用**空格**分隔（如 `"LARECOMP_PROBE=1 LARECOMP_LOG_SYNC=1"`）。
- 现有 NVN 基准 dump：`log\HY41F-evidence-20261225-0083-nvn-2d-states\{f13307_index.txt(HUD), f17672_index.txt(暂停), f3522_index.txt(tips加载), f12670_index.txt(另一加载帧), f1177_index.txt(标题)}`。
- 拿不准就写「待复测」，别猜；所有结论要能对应一个证据文件。

## 2. 任务详情

### S1 NVN `LARECOMP_PROBE=1` 探针基线

**探针是什么**（b123 新增，代码在 `overlay\runtime\nvn\vulkan\nvn_probe.c`；同一份代码 NVN / MLN 共用，日志格式一样，方便直接 diff）：
- 开：`-EnvExtra "LARECOMP_PROBE=1"`（不设或设 0 = 完全关，无开销）。可选再加 `LARECOMP_LOG_SYNC=1` 打 NVN 的 SyncWait（每 60 次一行 `[nvn] SyncWait #N`）。
- 关掉后 log 里会看到这些行（前缀都是 `[probe] `）：
  - `[probe] on`（启动）
  - `[probe] rc who=nvn t=<ms> #=<总序号> type=<u32> addr=0x<hex> prev=0x<旧0>/0x<旧1> -> 0x<写0>/0x<写1> n=<该槽第几次>`：每一次 `ReportCounter`（**写之前**内存里两个 u64 旧值 = `prev`；**写之后** = `->`）。触发打印的条件：该 (type,addr) 槽第一次出现、前 3 次、以及 **prev 与上次写入值不同**（= 游戏在上一次写入之后动过这块内存：清零/改成别的 → 说明游戏消费过这个 counter），外加每 4096 次一条心跳；每 run 上限 12000 行。
  - `[probe] ev <tag> t=<ms> n=<序号> a= b= c= d=`：NVN 侧目前只有 `nvn.dispatch`（a=gx b=gy c=gz，每条 `CMD_DISPATCH` 都计，但前 24 条 + 每 256 条才打一行）；预计极少/0。
  - `[probe] stats who=nvn f=<frame> t=<ms> | rc=<n> dispatch=<n> fencesync_cmd=<n>`：与 `[vk] t=... frame ...` 同节拍（约 2 s 一次）的计数；只有非 0 的项才打。
  - NVN 侧 **没有**给 syncwait / fencesync（nvnQueueFenceSync）/ acquireTexture / InvalidateMappedRange 等加探针（它们在 upstream `objects.c`，不在 overlay 里，这期不动）；这些 NVN 侧用现有工具：`LARECOMP_LOG_SYNC=1` 看 SyncWait、`[vk] ... wait Xms ... flushes` 看等待。
- 看前先确认：b123 已经在机器上（patch 3000049），直接 `run -Backend nvn -EnvExtra "LARECOMP_PROBE=1 LARECOMP_LOG_SYNC=1"`。

**步骤**：
1. 按上面流程 NVN 跑到游戏内 HUD，HUD 画面稳定后**再多等 ≥20 s**（让 in-game 段有 ≥10 条 stats 行）；期间任意时刻拍 1–2 张 `shot`。
2. `nx2m.ps1 log` 拉全量 log 存 `log\HY41F-evidence-20261225-0099-nvn-probe\HY41F-nvn-probe.log`，`stop`。
3. 写一个小脚本（放 `log\HY41F-*.py`）把 `[probe]` 行汇总成表，落 `doc\HY41F任务回单\HY41F-第三期结果回单.md`：
   - **rc 槽位表**：`type | addr | 总调用 | 每秒约几次 | 首见时刻/阶段（title/tips/HUD，可用 t 与 tips 时刻对照）| prev 常态（例如 prev0 恒为 0 还是被游戏清零；prev1 是不是上一帧的写入值）| 游戏改过（prev≠上次写入）的次数/占比`。特别把 `type=0 / 1 / 16` 分列清楚（NVN 已知会出 0、1、16 三种 type）。
   - **stats 表**：每次 stats 行的 rc / dispatch / fencesync_cmd 数；明确回答：NVN 游戏内 dispatch 是不是真的一直 0；fencesync_cmd（CMD_FENCE_SYNC）每 2 s 约有几次。
   - **阶段对比**：title 阶段 vs tips 阶段 vs HUD 阶段，rc 调用频率/槽位个数是否变化；游戏是不是在 HUD 阶段仍然每帧读 counter（prev 被改/清零）。
   - **探针副作用检查**：开 probe 的帧率与不开时（`[vk] t=... frame` 行）是否一致；画面截图正常。
4. 另落 `doc\实验记录.md` 一条 `## 0099 nvn-probe-…（2026-12-25）`。

### S2 10 个「MLN 缺失 fs」NVN skipfs 实测

- 目的：MLN 主几何（p22）里完全没出现在 NVN p08 里的 10 个 fs（404 draws），想知道它们画的是什么对象——这样一旦 MLN 能提交它们，就知道该看哪块画面对不对。
- key 清单（括号里是 NVN `f13307` p8 的 draw 数）：
  `477912f7`(199) `2292aa78`(96) `51dac6ea`(36) `5f131055`(26) `b356096b`(18) `80c9a5f7`(15) `30571617`(11) `69c0a04e`(1) `389c139e`(1) `140f279b`(1)
  （对应 vs→fs 对见本文件开头的背景段，写回单时一并列上。）
- 步骤：NVN 进游戏 HUD，等画面稳定 → 先拍 2 张 `shot`（before-before 噪声基线）→ 对每个 key：`shot before` → `skipfs "<key8>"` → 等 1 s → `shot after` → `skipfs ""` → 恢复确认。**一次只停一个 key**。
- 每个 key 写：一句话「肉眼看到什么消失了/没变」+ `mad`（before vs after）与噪声基线对比（≥3 倍噪声才算显著）。
  - 提示：`477912f7` 199 draws 是大头（多半是整类植被/岩石/水面/远景之一），`69c0a04e / 389c139e / 140f279b` 只有 1 draw，没变化就如实写「无明显变化」。
  - 先查 `doc\pass与shader功能记录.md` §15：0094 已测过的 13 个 key（`65060efc 9f7e15ce 3c36bf2a 1f8a373b 9fa04516 0b135b39 769c4581 0f2db3c5 0f502061 50fc37ed e06c1d47 58287608 …`）不重测；若清单里的 key 在 §15 已有记录直接引用。
- 落盘：`doc\pass与shader功能记录.md` §15 末尾追加「**§15 补：MLN/NVN 缺失 fs（NVN skipfs 实测，实验 0100）**」小表（key | draws | 现象 | mad | 噪声基线），证据目录 `log\HY41F-evidence-20261225-0100-nvn-missing-fs\`（每 key 一对 before/after + 汇总对比图 + 一个 `HY41F-missing-fs-diff.txt`）。`doc\实验记录.md` 追加 `## 0100 …`。

### S3（可选，时间够再做）NVN 加载 → HUD 的 64×64 加载 pass 时间线

- 已知：NVN tips 帧 `f3522` 有 p6（64×64 带 depth，201 draws），NVN HUD `f13307` 没有这个 pass（只有 p07 的 8 个 `fdfa1d1c`）；MLN 游戏内却每帧还有这个 64×64 pass。
- 要做的：NVN 跑一次（`-EnvExtra "LARECOMP_PROBE=1"` 不必须），在 `run` 之后按时间抓 3–4 个 passdump：
  1) 开始游戏后 ~3 s（加载早期）
  2) ~10–12 s（tips 页）
  3) ~20 s（过渡/可能进游戏）
  4) HUD 稳定后
  每次：`req_next` → 等下一帧 dump 落盘 → `pull "…\HY41F-load-pass-timeline\"`。记录每次的 `status.frames` 与 tip 时刻（可对照 `[probe] stats` / `[vk] frame` 行）。
- 产出：一个表 `dump 帧号 | 时刻/阶段 | 有没有 64×64 带 depth 的 pass | draws 数 | 主要 fs key 前 3`；结论写清「NVN 里这个 pass 是在哪一帧/什么阶段消失的（进游戏前/一进游戏就没有？）」。
- 落盘：`doc\HY41F任务回单\HY41F-第三期结果回单.md` 一节 + 证据 `log\HY41F-evidence-20261225-0101-nvn-loadpass-timeline\`。若时间不够/抓不到，如实写「未做/未抓到」。

## 3. 交作业

- 回单：`doc\HY41任务回单\HY41F-第三期结果回单.md`（进度表 + S1/S2/S3 结论 + 待复测 + 证据索引）。**文件名前缀 `HY41F-`**。
- 每任务在 `doc\实验记录.md` 追加 `## 00NN 代号（2026-12-25）`（S1=0099，S2=0100，S3=0101）；共享表改动写进对应 `doc\pass与shader功能记录.md` 新节/§15 补。
- 收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`），**不要锁屏**。