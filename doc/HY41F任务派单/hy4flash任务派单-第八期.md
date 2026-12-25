# hy4flash 任务派单 · 第八期：走 NVN 把「林克」的 shader 分出来

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第八期结果回单.md`；证据放 `log\HY41F-evidence-20261226-<编号>-<代号>\`；文件名一律 `HY41F-` 前缀。
> 前置：读 `doc\HY41任务回单\HY41F-第七期结果回单.md` 的 7-2 表（204 fs 全量清单）与 7-4/7-5/7-6 结论、`doc\实验记录.md` 0126–0129。
> 基线：设备当前 **b146（patch 3000071）**；`onlyfs` 仍不可用（7-1 证实两侧都不生效），本轮只用 **`skipfs`**。设备上可能还有主 agent 最后一次 run 的 app 在跑，先 `nx2m.ps1 stop` 再起。
> 本轮分工：**只做 NVN 侧的观测/截图/dump，不改任何 C 代码**。C 代码修改归主 agent。

## 背景（为什么这轮走 NVN）

- 主 agent 在 MLN 侧已把「fan + 躯干缺失」收敛到 **3 个 4 影响蒙皮 VS：`7324d87d` / `f65d0f66` / `93704614`**（b136–b138）：整 key 折叠后 fan 消失、林克躯干缺失（头/发/短裤/腿由别的 key 画）。
- 但 MLN 上的探针结果自相矛盾：用 pkl dump（`log\_b127_blocks.pkl` 的 8850-index draw：#2/#4/#6）离线算 4 骨 LBS + cb3 view/proj 得到「画面中心 ±0.11 NDC 的小块、w≈6」的**正常躯干**；真机 MLN 探针把同一公式写进 VS 却得到细长斜条（`skin4`，b144 干净态）/几乎不可见（`onebone`，b145）/未见明显覆盖（`attr`，b146）。`LARECOMP_MLN_NOSPAN=1` 不改善 → 快照缓存不是原因。
- 所以需要 **NVN 金样侧的硬事实**先把「林克身上每个部位到底是哪些 (vs,fs) 画的」钉死，再把 NVN 侧这些 shader 的原文/状态拿出来对照。

**已知：MLN 侧 13 个蒙皮 VS key → 对应 fs**（来自 7-2 的 NVN f13307 index 表，NVN 同 key）：

| vs key（蒙皮） | 配的 fs key | 影响数 | 备注（MLN 观察） |
|---|---|---|---|
| `7324d87d` | `1ad85f81` | 4 | n=8850，fan 源（躯干） |
| `f65d0f66` | `a9d55e44` | 4 | n=3696，fan 源 |
| `93704614` | `9d7eb31a` | 4 | n=1236，fan 源 |
| `0beaa31d` | `1ad85f81` | 3 | n=2016（同 fs 的另 1 笔） |
| `5630e27c` | `03a88d65`、`87956ce5` | 3 | 一 vs 配两 fs |
| `c0a0418e` | `9d7eb31a` | 3 | |
| `1409da1c` | `24f79f0f` | 3 | |
| `3697ec06` | `65060efc` | 2 | |
| `ba59e0d6` | `fb806e57`、`72d279c0` | 2 | 一 vs 配两 fs |
| `d1a6084b` | `9d7eb31a` | 2 | |
| `8f413222` | `72d279c0`、`f8c41dd8` | 1 | |
| `68a3fa64` | `af04e183` | 1 | |
| `033e5a61` | `cdcdd945` | 1 | |

→ 去重后的 fs 集合 = `1ad85f81, a9d55e44, 9d7eb31a, 03a88d65, 87956ce5, 24f79f0f, 65060efc, fb806e57, 72d279c0, f8c41dd8, af04e183, cdcdd945`（12 个）。
注意：有些 fs 也配了别的非蒙皮 vs（如 `65060efc` 有 206 笔 `0f9526f0`）→ skipfs 停整个 fs 会连带停掉别的物体，看画面时把「林克缺了什么」和「别的什么变了」分开记。

## 任务

### HY41F-8-1【P0】NVN HUD 洞内：12 个林克 fs 逐个 skipfs → 「部位 ↔ key」映射（本单核心）

- 起法：`nx2m.ps1 stop` → `nx2m.ps1 run -Backend nvn -TimeoutSec 120 -MinFrames 600` → `input "A:24"` → 4 s → `input "A:10"` → 3 s → `input "A:10"` → ~35 s 到 HUD 洞内（复苏神庙横幅淡出后的稳态；同前几期流程）。
- 先拍 `HY41F-8-1-nvn-base.jpeg`（林克 + 洞窟完整）。
- 然后**一次只 skip 一个 fs**：`py -3.13 tools\passdbg_cli.py skipfs <fs8>` → 等 4–5 s → `shot`（`HY41F-8-1-nvn-skip-<fs8>.jpeg`）→ `skipfs ""` → 等 3 s → 下一个。**全程不要 stop/run 重启**。共 12 个 fs。
- 每个 fs 回单写一行：`fs key | 停后林克缺了什么（头/发/躯干/手臂/短裤/腿/脚/背带剑鞘…哪个）| 其它非林克物体有没有变 | 结论`。
- **必须明确回答**：
  1. **NVN 上停哪（几）个 fs 会让林克的「躯干」消失？**（= 躯干是哪些 key 画的；对照上表 3 个 4 影响 key）。
  2. `1ad85f81` 在 NVN 上停掉会怎样（它含 686(0beaa31d)+687(7324d87d) 两笔）——在 NVN 上是否也只剩「细束」或整块躯干消失？
  3. 有没有哪个 fs 停了是「林克整条消失」或「只剩轮廓/影子」的（说明它被共用）——记清楚。
- 如果某次停绘后画面是「全屏噪点/全黑」这类异常，等 5 s 重拍一张再记，别下结论。

### HY41F-8-2【P0】NVN 侧林克 shader 的 GLSL 原文 dump + 与 MLN dump 比对

- 起法：`nx2m.ps1 stop` → `nx2m.ps1 run -Backend nvn -EnvExtra "LARECOMP_SAVE_MSL=1" -TimeoutSec 120 -MinFrames 600` → 同 8-1 进洞内 → 等 10 s。
- NVN 的 `save_glsl()` 落盘在设备：`/data/app/el2/100/base/nx2h.ujx94pc.botw/haps/entry/files/build/glsl/<code_addr>_vs.glsl` / `_fs.glsl`（**文件名是 16 进制 code 地址、无 0 填充**，不是 key）。
- 拉回本地（hdc `file recv`，或你惯用的方式），放到你的证据目录。**先清空/备份设备上旧的 build/glsl**（里面有 MLN 的 8 位 key 名 dump，别混）再跑更干净。
- 要做的比对：
  1. 在 NVN dump 里找出**林克 13 个蒙皮 VS 的 vs GLSL**：按「内容含 `a6` 输入 / `uvec4 cb6[...]` / `cbr(`」筛 vs，再按**文件大小**对 MLN 的 `work\cli\b146\glsl\` / `log\b125_glsl\`（`7324d87d_vs.glsl` 59937B、`f65d0f66_vs.glsl` 60119B、`93704614_vs.glsl` 59551B）。
  2. **第一个问题：NVN 上这几个 key 的 GLSL 与 MLN 的 dump 是否逐字节一致**（diff）？一致/不一致都要写清楚；不一致就把 diff 片段贴回单。
  3. 顺带对一下 fs（`1ad85f81` 对应 `work\cli\b146\glsl\1ad85f81_fs.glsl`，10803B）是否也一致。
  4. 若 NVN 的 dump 目录名/文件数太多，只需回报「找到哪几个（文件名+大小）」「和 MLN 同名文件是否一致」即可。

### HY41F-8-3【P1】NVN HUD 帧：林克相关 draw 清单（pass / 序号 / n）

- 用 `passdbg_cli.py req_next` + `pull` 拉一帧 NVN HUD 的 passdump index（或直接用旧 `log\HY41F-evidence-20261225-0083-nvn-2d-states\f13307_index.txt`，若帧状态一致）。
- 把 13 个（或 NVN 上实际有的）蒙皮 vs 的 draw 行整理成表：`pass 号 | draw 序号 | vs | fs | n | 备注`。
- 结合 8-1 的映射，标出「哪几笔是躯干」。另：若 index 里出现**上表 13 个之外**、n 很小（几百~几千）、疑似人形物体的 draw，也列出来（宁多勿漏）。

### HY41F-8-4【P1】（可选）NVN 上「洞里只剩林克」的截图

- 用 8-1/8-3 结论构造 skipfs 黑名单（≤64 键），把洞里除林克外的主要 3D 物体停掉 → 得到「只剩林克」的画面 `HY41F-8-4-nvn-link-only.jpeg`（HUD 2D 可留可停）。做不干净就说明原因，不要硬凑。

## 交付

- 回单 `doc\HY41任务回单\HY41F-第八期结果回单.md`：8-1 的「部位 ↔ fs key」表 + 3 个必答问题；8-2 的 diff 结论；8-3 的表。
- 证据目录 `log\HY41F-evidence-20261226-<编号>-<代号>\`（文件 `HY41F-` 前缀）。
- 收尾：`skipfs ""` 清干净 → `nx2m.ps1 stop` 停 app（**不要锁屏**）；设备保持解锁。
- 如果 8-1 先跑完，可以先回一段中间结论（尤其「躯干是哪些 fs」）。