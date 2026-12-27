> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%AC%AC%E4%B8%89%E6%9C%9F%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 第三期结果回单（NVN 基准侧，2026-12-25）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单-第三期.md`（S1–S3 全部完成，S3 虽标可选但已做）。
> 分工：只测 / 拉日志 / 统计 / 出参考结论，不改 C 代码、不重编、不装包；全程 `-Backend nvn`；实验号 0099–0101。
> 归档约定：派单放 `doc\HY41F任务派单\`，结果单/回单放 `doc\HY41任务回单\`，共享台账与证据目录保持原位。

## 0. 进度总览

| # | 任务 | 状态 | 结论落点 | 实验号 |
|---|---|---|---|---|
| S1 | NVN `LARECOMP_PROBE=1` 探针基线（title→tips→HUD） | ■ | 本回单 §1 + `doc\实验记录.md` | 0099 |
| S2 | 10 个「MLN 缺失 fs」NVN skipfs 实测 | ■ | `doc\pass与shader功能记录.md` §15 补 + 证据 | 0100 |
| S3 | NVN 加载→HUD 的 64×64 加载 pass 时间线 | ■ | 本回单 §3 + 证据 | 0101 |

## 1. S1 NVN `LARECOMP_PROBE=1` 探针基线（实验 0099）

运行：`run -Backend nvn -EnvExtra "LARECOMP_PROBE=1 LARECOMP_LOG_SYNC=1"`，覆盖 title → tips → HUD（HUD 后再等 25 s），
全量日志 `log\HY41F-evidence-20261225-0099-nvn-probe\HY41F-nvn-probe.log`（2,615,218 行；注意日志含主 agent 早前 MLN run，本分析只取 20:16:07 之后 + `who=nvn`）。
统计脚本：`log\HY41F-probe-analyze.py` → `log\HY41F-probe-analyze.txt`。

### 1.1 rc 槽位表（打印行是采样：首见 / 前 3 次 / prev 变化 / 每 4096 心跳；总调用取 stats 行）

| type | addr | 打印行 | 首见 t(ms)/阶段 | prev0 常态 | prev1 是否等于上一帧写入值 | 游戏改过（prev≠上次写入） |
|---:|---|---:|---|---|---|---|
| 0 | `0x3444c3010` | 2 | 44 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 0 | `0x3d5d7e050` | 2 | 64 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 0 | `0x3d5d7e060` | 2 | 66 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 0 | `0x3d5d7e080` | 2 | 79 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 0 | `0x3d5d7e090` | 2 | 82 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 0 | `0x3d5d7e0b0` | 2 | 55 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 0 | `0x3d5d7e0c0` | 2 | 60 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 16 | `0x3444c3000` | 2 | 41 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 16 | `0x3d5d7e040` | 2 | 63 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 16 | `0x3d5d7e070` | 2 | 79 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 16 | `0x3d5d7e0a0` | 2 | 55 / title | 恒 `0x0` | 1/1 对 | 0/1 |
| 1 | `0x3efdc7000` | 2 | 42731 / tips→load | `0x100000→0x300000`（+1<<20 递增） | 1/1 对 | 0/1 |
| 1 | `0x3efdc7020` | 2 | 41978 / tips→load | `0x100000→0x400000` | 1/1 对 | 0/1 |
| 1 | `0x3efdc7040` | 2 | 42326 / tips→load | `0x200000→0x500000` | 1/1 对 | 0/1 |

- **共 14 个槽**：`type=0` ×7、`type=16` ×4（title 首见），`type=1` ×3（tips→load 首见）。
- **prev 常态**：type=0/16 的 `prev0` 恒 `0x0`；type=1 的 `prev0` 每次 `+0x100000`（SAMPLES_PASSED 累加，与 b115 语义一致）。`prev1` 在 **14/14 对相邻打印行里都等于上一帧写入值** → **0/14 次游戏消费/清零 counter**（NVN 下 counter 内存一直由写入方覆盖，游戏未改过）。
- 频率：stats 行 `rc` 每 2 s 约 300（title/tips）、277–283（HUD）→ **约 140–150 次/秒**（62 条 stats 合计 16858 次）。

### 1.2 stats 表要点（62 条 `[probe] stats who=nvn`，约 2 s 一条）

| 阶段（t 范围） | 行数 | `rc` / 2s 中位（范围） | `dispatch` / 2s | `fencesync_cmd` | `[vk]` fps 中位 |
|---|---:|---|---|---|---:|
| title（0–18 s） | 8 | 300（160–490） | 0（未出现该字段） | 0 | 30.0 |
| tips/load（18–58 s） | 20 | 300（85–1050） | 0→13→117–342（t≥40.6 s 起） | 0 | 30.0 |
| HUD（58–126 s） | 34 | 277（75–283） | **210–858**（多数 750–860） | 0 | 25.9 |

**明确回答**：
1. **NVN 游戏内 dispatch 不是 0**：本轮未设 `LARECOMP_SKIP_CS`，stats 行 `dispatch` 从 t=40620 ms 起非 0（43/62 行），HUD 稳态每 2 s 约 750–860 次（≈400 次/秒），`[vk]` 周期行 `dispatches` 同步为 750–863，`[probe] ev nvn.dispatch` 最后 `n=24576`（总 24576 次 CMD_DISPATCH）。主 agent 此前「`LARECOMP_SKIP_CS=store` 下 NVN 0 dispatches」对应的是另一路径；**默认 NVN 下游戏确实提交并执行了大量 compute dispatch**，建议核对 MLN `MS_DISPATCH` 空操作是否真的无害。
2. **fencesync_cmd 每 2 s 约 0 次**：62 条 stats 行中 `fencesync_cmd` 非 0 计数为 0（该字段未打印 = 0）。
3. **`[nvn] SyncWait`（`LARECOMP_LOG_SYNC=1`）**：110 行，`#1`→`#6541` / 127 s ≈ **51 次/秒**（每 0.5 s 约 60 次）。

### 1.3 阶段对比与探针副作用

- **rc 调用频率/槽位**：title 与 tips 阶段均为 ~300 rc/2s、11–14 槽（tips→load 新增 3 个 `type=1` 槽）；HUD 阶段 ~277 rc/2s、无新槽打印（全部槽已收敛，`prev1 = 上一帧写入值`）。HUD 阶段游戏**仍持续调用 rc，但没有清零/消费 counter**。
- **副作用检查**：开 probe 的 `[vk]` 帧率中位数 title 30.0、HUD 25.9，与第二期不开 probe 的 30.0 / 26.0 一致；4 张截图（`HY41F-probe-title/tips/hud/hud2.jpeg`）画面正常。

## 2. S2 10 个「MLN 缺失 fs」NVN skipfs 实测（实验 0100）

噪声基线 `mad=3.29`（`frac>12=6.45%`），显著阈值 ≥3× 噪声 = 9.87。10 个 key 全部逐个 `skipfs` 后 `mad=2.16–3.33`（0.65×–1.01× 噪声），**无一显著**：肉眼前后无稳定可辨变化（仅草叶随风动态）。
其中 `477912f7`(199d) 沿用 0094 实测（mad=2.83，1.03× 噪声）；其余 9 个（`2292aa78`(96)、`51dac6ea`(36)、`5f131055`(26)、`b356096b`(18)、`80c9a5f7`(15)、`30571617`(11)、`69c0a04e`(1)、`389c139e`(1)、`140f279b`(1)）本轮新测。
**结论**：这 404 draws 单停均不可见，推测被后续 pass 覆盖或仅影响极小/动态细节，并非 3D 花屏直接主因（对比 0094 的 4 个显著 key）。完整表（含 vs→fs 对）见 `doc\pass与shader功能记录.md` §15 补，证据 `log\HY41F-evidence-20261225-0100-nvn-missing-fs\`。

## 3. S3 加载→HUD 的 64×64 加载 pass 时间线（实验 0101）

NVN 按 `run → A:24 → A:10 → A:10` 流程在 5 个时刻抓 passdump，重点查「**c0 64x64 0x3f/vk122 + `depth: 64x64 vk126`**」的加载 pass（相对恒定存在的 p7/p10/p12 等 8 draws `fdfa1d1c` 64x64 无 depth pass）：

| dump 帧 | 时刻/阶段 | 64×64 带 depth pass | draws | 主要 fs 前 3 | 64×64 无 depth `fdfa1d1c` pass |
|---|---|---|---:|---|---|
| f560 | title | 无 | — | — | 无（标题页 58p/92d） |
| f1389 | 加载早期（t1，5p/34d） | **p1**（ser2 64x64 + depth ser3 vk126） | 3 | `0a70cc5f` / `1517a78e` / `556d06cb` 各 1 | p2 8d |
| f1877 | tips（t2，86p/4724d） | **无** | — | — | p10 8d |
| f1989 | 过渡（t3，105p/5169d） | **p11**（ser15 64x64 + depth ser16 vk126） | **357** | `4bff396a`×105、`8b46c30f`×50、`0e4d72be`×46 | p12 8d |
| f2938 | HUD 稳态（t4，97p/4825d） | **无** | — | — | p7 8d |

对照既有基准：`f3522`（0083 tips 帧）有 p6 201d 带 depth + p7 8d；`f13307`（0083 HUD）只有 p7 8d。

**结论**：NVN 的 64×64 带 depth 加载 pass（201–357 draws）**只在加载/过渡阶段出现，且时有时无**（t2 tips 无、t3 过渡有），**一进游戏 HUD 就稳定消失**；HUD 仅保留 8 draws 的 `fdfa1d1c` 64×64 无 depth pass。MLN 在游戏内每帧仍跑这个 64×64 带 depth pass（0098 的 ①），属多画了加载阶段遗留 pass，需主 agent 判断与花屏的因果关系。
证据：`log\HY41F-evidence-20261225-0101-nvn-loadpass-timeline\`（`HY41F-timeline.txt`、`HY41F-load-pass-timeline\f560/f1389/f1877/f1989/f2938_index.txt`、`HY41F-t4-hud.jpeg`）。

## 4. 待复测（如实保留，未猜）

- 10 个缺失 fs 的具体对象：需「组合停绘」或在 MLN 侧同帧逐 pass PNG 对照才能归类。
- `type=1` rc 槽的 prev0 在 14 对打印样本里持续 `+0x100000`（未清零）；更长时段（>2 min）是否出现游戏消费/清零、以及 `LARECOMP_SKIP_CS=store` 下 dispatch 归零与默认路径的差异对画面的影响，待主 agent 对照 MLN 探针日志。
- 64×64 带 depth 加载 pass 在 t2/t3 之间时有时无的触发条件（与加载子阶段相关），需结合游戏加载状态日志进一步定位。

## 5. 证据索引（`log\`，全部 `HY41F-` 前缀）

| 目录 | 内容 |
|---|---|
| `HY41F-evidence-20261225-0099-nvn-probe\` | 全量探针日志 + 4 张阶段截图 + 步骤时间 |
| `HY41F-evidence-20261225-0100-nvn-missing-fs\` | 噪声基线 + 9 组 `HY41F-missing-<key>-before/after.jpeg` + 拼图 + `HY41F-missing-fs-diff.txt` |
| `HY41F-evidence-20261225-0101-nvn-loadpass-timeline\` | 5 份时间点 dump + `HY41F-timeline.txt` + HUD 截图 |

一次性脚本：`log\HY41F-probe-analyze.py`（结果 `log\HY41F-probe-analyze.txt`）。
收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`）。
