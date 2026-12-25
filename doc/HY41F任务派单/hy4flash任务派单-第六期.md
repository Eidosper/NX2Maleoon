# hy4flash 任务派单 · 第六期

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第六期结果回单.md`；证据放 `log\HY41F-evidence-20261225-<编号>-<代号>\`；文件名前缀一律 `HY41F-`。
> 前置：先读 `doc\实验记录.md` 的 **0106–0110** 和 `doc\pass与shader功能记录.md` §19（第五期结论 + 主 agent 复核）。
> 本轮测试基线：设备上已推 **b127（patch 3000052，b126+b127 合并）**；MLN 用 `nx2m.ps1 run -Backend mln`，NVN 用 `-Backend nvn`。进游戏流程同前：run → `input "A:24"` → 3s → `input "A:10"` → 2s → `input "A:10"` → 等 ~45s 到 HUD 洞内。

## 背景（主 agent 已做到哪 / 为什么派这期）

- 0106（第五期 5-1）：**draw 686（vs `0beaa31d`, ic=2016, fs `1ad85f81`）是大面积 fan 唯一主因**；687（ic=8850）无贡献；跳 686 后洞窟恢复，只残一条右上细束（另源）。
- 0107（5-2 复核）：`1ad85f81` 的 **c0 本来就是常数**（`0x3d50d0d1, cb7[35][2], 0, 0`），真数据在 c1（材质）/c3（法线编码）→ magenta/uv 变体无鉴别力，5-2 的「c0 常数化不能消 fan」不能当作排除 FS 的依据。
- 0108/0110：NVN 同两笔 draw 的状态（RT/VP/SC/blend/cm）与 MLN 一致、cb3 前 16B 逐位一致；**但 NVN 那 672B cb6 的 14 根骨骼互不相同，MLN b125 dump 同块 14 根几乎全同**（687 的 112 根两侧都正常）。686 前半顶点数据自洽（权重和=1，骨索引只用 6/7）。
- 0109（5-4）：**p022 的 c0 里 fan 已是平色扇面** → fan 是 686 的几何覆盖面。
- ⇒ 现在需要**全量数据**在 CPU 上按 `0beaa31d` VS 语义重算 2016 个顶点投影（「数据⇒应为小模型」还是「数据⇒就是扇形」）。b125 dump 截在 1024B（IB 只有前 512 个索引、顶点流只有前 128B=16 顶点），所以主 agent 在 **b127** 加了 `LARECOMP_MLN_DF_FULL=<bytes>` 放开各 hex dump 的截断上限，并补了 FS/VS 其余常量块（cb5/cb6/cb7）hex。**这期就是跑 b127 拿全量数据**。

## 任务

### HY41F-6-1【P0】MLN b127：跑一次 HUD，拿全量 dfsk dump（IB/顶点流/cb6/cb7）

- 命令（示例，按 nx2m.ps1 实际参数写）：
  ```
  pwsh -File <cli> run -Backend mln -EnvExtra "LARECOMP_MLN_DUMPFS=1ad85f81 LARECOMP_MLN_DUMPFS_FROM=2000 LARECOMP_MLN_DF_FULL=65536" -MinFrames 500 -TimeoutSec 240
  ```
  然后按基线流程进到 HUD 洞内（HUD 帧的 draw 数≈4133）。`DUMPFS_FROM` 给一个已进游戏后的帧号（比如 2000，能保证前 6 次命中都落在 HUD 帧；不确定就先不设，看命中的 `dfsk #` 行是不是 `n=2016`/`n=8850`）。
- 结束后 `nx2m.ps1 log <证据目录>\HY41F-6-1-b127-dump.log` 拉整份 log（**文件较大，预期 ~几百 KB 的 dfsk 行**，一并放到证据目录）。
- 回单里写清：
  - log 路径 + 大小；`dfsk #` 命中次数（应 ≤6）与每行摘要（`n=2016` / `n=8850`）。
  - 抽查命令（写进回单）：`dfsk ib+` 行数（全量应为 `ib` 4032B → 63 行）；`dfsk vb0+` / `vb1+` / `vb2+` 行数（3680/5520/3680 B → 58/87/58 行）；`dfsk cb6+` 行数；新块 `uni1_4(cb7)`、`uni0_2(cb5)`、`uni1_2(cb5)`、`uni1_3(cb6)`、`uni0_0(cb3)` 是否都在。
  - 若 b127 启动崩/没出现 dfsk 行/行数不对：**立刻回单给主 agent**（不要自己改代码）。
- 不需要你分析顶点，拉回数据即可（主 agent 本地做 CPU 重算）。

### HY41F-6-2【P0】定位「跳 686 后残留的右上细束」是哪一笔 draw

- 0103 已知：单停 `1ad85f81`（686+687 都不画）后右上细束**还在** → 细束是另一个 fs 的某个 draw。
- 做法：在 MLN HUD 帧用 `LARECOMP_MLN_DRAWMIN/DRAWMAX` 按 draw 序号二分（或对 p22 其它 fs 用 skipfs 二分），找到让细束消失/出现的那笔（或最小闭区间）。
- 交付：细束 draw 的序号区间 + 它的 vs/fs key（`dlog` 里有）+ ic + 截图（`HY41F-6-2-*.jpeg`）。

### HY41F-6-3【P1】NVN：cb6 的 14 根骨骼是否随帧变（排除“时刻差”）

- 在 NVN HUD 帧对 ic=2016 那笔（vs `0beaa31d`、fs `1ad85f81`）连抓两个不同帧（如 `LARECOMP_DEBUG_FRAME=1800` 与 `1805`）的 cb6（672B）内容（`cbdump` 行，同 5-3）。
- 对比：同帧内 14 根是否互异（已知是）；两帧之间是否变化（若变 → 说明骨骼每帧在动，MLN 侧「14 根全同」基本可锁为实锤差异）。
- 顺带：`LARECOMP_PROBE=1` 下 NVN 每帧 dispatch 次数（与 MLN 的 14 次对照），只记录。

### HY41F-6-4【P2】NVN cb5 尺寸差异核对（只记录）

- 5-3 见：cb5 NVN 256B vs MLN 624B。确认两者内容是否同一份（前 256B 一致？）还是常量 bank 编号映射不同（对应我们 uni 槽位 i+3 的标号）。写清结论即可，不深挖。

## 交付
- 回单 `doc\HY41任务回单\HY41F-第六期结果回单.md`：每条写「做了什么 / 看到什么 / 结论 / 证据路径」。
- 证据目录 `log\HY41F-evidence-20261225-<编号>-<代号>\`。
- 全部测试结束 `nx2m.ps1 stop` 停 app（**不要锁屏**）。