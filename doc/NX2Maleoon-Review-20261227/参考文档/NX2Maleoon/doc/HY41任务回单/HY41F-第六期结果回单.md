> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%AC%AC%E5%85%AD%E6%9C%9F%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 第六期结果回单（2026-12-25）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单-第六期.md`（HY41F-6-1 ~ 6-4）
> 基线：设备 b127（patch 3000052，b126+b127 合并）；MLN `-Backend mln`、NVN `-Backend nvn`。
> 实验号：0111（6-1）、0112（6-2）、0113（6-3/6-4）。全部测试结束 `skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`），未锁屏、未改 C 代码。

## 进度

| 条目 | 状态 | 一句话结论 |
|---|---|---|
| HY41F-6-1【P0】b127 全量 dfsk dump | ■ | 6 次命中（3×2016 / 3×8850）全量落盘，IB/VB0-2/cb6/cb7 及 5 个新块全部无截断 |
| HY41F-6-2【P0】右上细束 draw 定位 | ■ | 多笔叠加；最后必要单笔 `draw #689`（p22 local#358, vs `f65d0f66`, fs `a9d55e44`, ic=3696）；最小闭合集合 16 个 key |
| HY41F-6-3【P1】NVN cb6 两帧对比 + dispatch | ■ | NVN 14 骨帧内互异、1800→1805 全部元素大变 → MLN「14 骨全同」为实锤数据差异；dispatch 14–16/帧 |
| HY41F-6-4【P2】NVN cb5 尺寸差异 | ■ | 同一份常量 bank：MLN `uni0_2(cb5)` 624B 的前 256B 与 NVN 256B cb5 数值逐项一致，属绑定长度差而非 bank 编号映射差 |

---

## HY41F-6-1【P0】MLN b127 全量 dfsk dump（实验 0111）

- **做了什么**：`nx2m.ps1 run -Backend mln -EnvExtra "LARECOMP_MLN_DUMPFS=1ad85f81 LARECOMP_MLN_DUMPFS_FROM=2000 LARECOMP_MLN_DF_FULL=65536"`，按固定序列进 HUD 洞内（frames=2227，draw≈4133），`nx2m.ps1 log` 拉整份设备日志。
- **看到什么**：
  - log：`log\HY41F-evidence-20261225-0111-mln-6-1-dffull\HY41F-6-1-b127-dump.log`，**295 MB / 2,836,902 行**（含设备自启动以来的累积历史；本轮命中为末尾 `22:42:21.519–.880`）。
  - `dfsk #` 本轮命中 **6 次（≤6）**，交替 3×`n=2016`（#1/#3/#5，vs `3d9ecc700`）与 3×`n=8850`（#2/#4/#6，vs `3d9e17300`），fs 同为 `3d9e15800`，`flags=200002`、`cbsz1=0/256`；`vb0`：2016 笔 `3680B`、8850 笔 `14520B`。
  - 为便于主 agent 本地重算，另抽取本轮 6 次完整 dfsk 块到 `HY41F-6-1-dfsk-full.txt`（973,379 B）与统计 `HY41F-6-1-dfsk-summary.txt`。
  - **每笔行数核对（#1 n=2016 / #2 n=8850，`df_hex` 每 64B 一行，DF_FULL=65536 无截断）**：

    | tag | #1 (n=2016) 行数 / 字节 | #2 (n=8850) 行数 / 字节 | 预期 |
    |---|---|---|---|
    | `dfsk ib+` | 64 / 4048B（=4032B 满 63 行 + 16B 尾行；`ic*2+16`） | 277 / 17716B | 全量 ✓ |
    | `dfsk vb0+` | 58 / 3680B | 227 / 14520B | 58 ✓ |
    | `dfsk vb1+` | 87 / 5520B | 341 / 21780B | 87 ✓ |
    | `dfsk vb2+` | 58 / 3680B | 227 / 14520B | 58 ✓ |
    | `dfsk cb6+`（VS 骨骼 uni[0][3]） | 11 / 672B（14 骨） | 84 / 5328B（112 骨） | 全量 ✓ |
    | `uni0_0(cb3)` / `uni1_0(cb3)` | 37 / 2336B 各 | 37 / 2336B 各 | ✓ |
    | **新块** `uni1_4(cb7)` | 10 / 624B | 10 / 624B | 在 ✓ |
    | **新块** `uni0_2(cb5)` / `uni1_2(cb5)` | 10 / 624B、71 / 4512B | 同 | 在 ✓ |
    | **新块** `uni1_3(cb6)` / `uni1_1(cb4)` | 9 / 576B、1 / 16B | 同 | 在 ✓ |
    | **新块** `uni0_10(cb13)` | 1 / 32B | 1 / 32B | 在 ✓ |

  - 派单要求的 5 个新块 `uni1_4(cb7)`、`uni0_2(cb5)`、`uni1_2(cb5)`、`uni1_3(cb6)`、`uni0_0(cb3)` **全部存在**。
- **抽查命令（在证据目录执行）**：
  ```
  grep -a -c "\[mln\] dfsk #" HY41F-6-1-b127-dump.log
  grep -a -c "22:42:21.*\[mln\] dfsk #" HY41F-6-1-b127-dump.log   # 6
  grep -a "\[mln\] dfsk ib+" HY41F-6-1-dfsk-full.txt | wc -l        # 1023 = 3*64 + 3*277
  grep -a "\[mln\] dfsk vb0+" HY41F-6-1-dfsk-full.txt | wc -l       # 855  = 3*58 + 3*227
  grep -a "\[mln\] dfsk vb1+" HY41F-6-1-dfsk-full.txt | wc -l       # 1284 = 3*87 + 3*341
  grep -a "\[mln\] dfsk vb2+" HY41F-6-1-dfsk-full.txt | wc -l       # 855  = 3*58 + 3*227
  grep -a "\[mln\] dfsk cb6+" HY41F-6-1-dfsk-full.txt | wc -l       # 285  = 3*11 + 3*84
  grep -a -E "\[mln\] dfsk uni[01]_[0-9]+\(cb[0-9]+\)" HY41F-6-1-dfsk-full.txt | sed -E "s/.*dfsk (uni[0-9]+_[0-9]+\(cb[0-9]+\)).*/\1/" | sort -u
  ```
  单笔精确行数请用 `HY41F-6-1-dfsk-summary.txt` 中「#1 / #2 per-tag」表（每 3 帧重复一组）。
- **结论**：b127 `DF_FULL=65536` 生效，全量 IB/3 条顶点流/cb6/cb7/新 uniform 块齐全无截断，可交主 agent 本地按 `0beaa31d` VS 语义重算 2016 顶点。未出现启动崩或行数异常。
- **证据路径**：`log\HY41F-evidence-20261225-0111-mln-6-1-dffull\`（`HY41F-6-1-b127-dump.log`、`HY41F-6-1-dfsk-full.txt`、`HY41F-6-1-dfsk-summary.txt`、`HY41F-6-1-hud.jpeg`）；抽取脚本 `log\HY41F-6-1-extract.py`、`HY41F-6-1-summary.py`。

## HY41F-6-2【P0】「跳 686 后残留右上细束」定位（实验 0112）

- **做了什么**：按 `doc\调试指南.md` §5「skipfs/attctl 调试纪律」（`skipfs` 热生效、**全程不退出 app**、等 5s 稳定即生效）在同一 MLN HUD 会话内即时切换二分（不再每轮 stop/run）。先以 `skipfs 1ad85f81` 消除大面积 fan 得到细束基线，再对 p22 小 draw 组 40 个 fs 分 A/B 两组二分 → A1/A2 → A1+L5 五组 → L5 逐个单停。
- **看到什么**（截图对比见 `HY41F-6-2-beam-final.png`、`HY41F-6-2-beam-a2.png`、`HY41F-6-2-beam-l5.png`）：
  | 停绘集合（均含 `1ad85f81`） | 细束现象 |
  |---|---|
  | 仅 `1ad85f81`（`rebase`） | 完整黄棕细束，从洞窟中心斜向右上 |
  | +B 组 20 个 key（`live-halfB`） | 细束仍在 |
  | +A 组 20 个 key（`live-halfA`） | **细束完全消失**（远景天空同时变暗，故需继续缩圈） |
  | +A 组单 key ×20（逐个） | 均不单独消失 → 多笔叠加 |
  | +A1（A 组前 10）（`live-A1`） | 黄棕主体大部消失，仅剩细黑线 |
  | +A1 + `f8c41dd8` + `fb806e57`（同 VS `0beaa31d` 两笔） | 细束变窄/变浅，与 A1 效果同源 |
  | +A1 + `a9d55e44`（`A1-a9d55e44`） | **细束彻底消失，且天空/远山保持正常**（与 `A1-L5` 一致） |
  | +A1 + L5 其余 4 个 key | 细束仍在 |
- **结论**：
  - 细束**不是单笔造成，而是 p22 紧邻 686 的一批小 draw 叠加**；其中黄棕主体主要来自 A1 组（含与 686 同 VS `0beaa31d` 的 **#691 `fs f8c41dd8` ic=1812**、**#710 `fs fb806e57` ic=768**），最后必要的一笔为：
    - **draw `#689`**（p22 local#358）：`vs f65d0f66`, `fs a9d55e44`, `ic=3696`, `blend 0x0`，在 `1ad85f81 + A1(10)` 停绘背景下单停即令细束完全消失，而留它则细束保留（反向对照）。
  - **最小闭合停绘集合（16 个 key）** = `1ad85f81` + A1 十键（`2bcf76cb,24f79f0f,fb806e57,ff9aa22e,f47d5bb5,4f7f070e,f8c41dd8,72d279c0,9d7eb31a,ae053097`）+ `a9d55e44`。
  - draw 序号采用 index 全局序号（p22 local# + 331）；0106 已由 `DRAWMIN=686/687` 排他法验证该序号空间与 p22 的 2016/8850 两笔 1:1 对齐。`DLOGALL` 因 160KB 缓冲仅打印前 ~446 笔，未直接覆盖 #689，fs/vs/ic 取自 `f2313_index.txt`。
- **证据路径**：`log\HY41F-evidence-20261225-0112-mln-6-2-beam\`（`HY41F-6-2-rebase.jpeg`、`HY41F-6-2-live-{base,beambase,halfA,halfB,A1,A2}.jpeg`、`HY41F-6-2-A1-<k>.jpeg`×5、`HY41F-6-2-two-vs0bea.jpeg`、`HY41F-6-2-beam-{final,a2,l5}.png` 等）。

## HY41F-6-3【P1】NVN cb6 两帧对比 + dispatch（实验 0113）

- **做了什么**：NVN 两轮分别以 `LARECOMP_DEBUG_FRAME=1800` 与 `=1805`（配 `DUMP_CBUF_FS=1ad85f817de34f81`、`DEBUG_TEXSTATE=1`、`DEBUG_DATA=2`、`PROBE=1`）进 HUD，拉 `cbdump` 与探针统计。
- **看到什么**：
  - 两帧均抓到 `fs 1ad85f817de34f81` 的 8 条 `[cbdump]`：ic=2016（draw 686）`cb6 size 2a0` = 672B（14 骨），ic=8850（draw 687）`cb6 size 14d0` = 5328B（112 骨），另 cb3/cb5/cb7；单行 `%g` 打印被日志截断，672B 应 168 floats 实得 162/163（前 13 个 48B 块完整）。
  - **帧内**：13 个完整 48B 块两两最大元素差 min=1063（1800）/ 249（1805），**0/78 对相同**，平移分量（-1063、249.2、1832.3 等）分布各异 → 与 0110「NVN 14 骨互异」一致。
  - **帧间 1800 → 1805**：672B cb6 **162/162 元素全变**，max_diff=1833.27，mean_diff=519.65，每个 48B 块 max_diff≈1833 → 骨骼每帧都在剧烈变化（动画/相机姿态）。
  - `PROBE=1` 下 NVN `[probe] stats who=nvn`：两轮各 `dispatch=210–328 / ~2s`，折合约 **14–16 次/帧**（rc 75–101 / 2s），与 MLN 的 `dispatch=12–14/帧` 同量级。
- **结论**：**排除「时刻差」解释** —— NVN 同笔 draw 的 cb6 每帧都在变且 14 骨互异，而 MLN b125 dump 的 672B cb6 14 根几乎同一矩阵（yaw≈141.2°、T≈(-1063.1,249.2,1832.4)），可确认为 MLN 侧实质数据差异（与 `vk_dispatch` 空操作 / GPU 计算骨骼未执行的关联待主 agent 验证）。dispatch 数量两侧无数量级差异。
- **证据路径**：`log\HY41F-evidence-20261225-0113-nvn-6-3-cb6\`（`HY41F-6-3-nvn-probe.log`、`HY41F-6-3-nvn-1805.log`、`HY41F-6-3-cb6-compare.txt`、`HY41F-6-3-nvn-hud.jpeg`）；脚本 `log\HY41F-6-3-analyze.py`。

## HY41F-6-4【P2】NVN cb5 尺寸差异核对（只记录）

- **做了什么**：取 6-3 的 NVN frame 1800 `cb5 size 100`（256B / 64 floats），与 6-1 的 MLN b127 `uni0_2(cb5)`（624B）前 256B 逐 float 对照。
- **看到什么**：两帧 NVN cb5 完全相同（max_diff=0）；NVN 256B 与 MLN `uni0_2(cb5)` 前 256B **56/64 float 精确相等**，其余 8 个差异全在 `%g` 6 位有效数字舍入范围内（0.1 差 1.49e-9，109.27/130.223/95.4765/-203.746 差 ≤3.23e-4），即**数值完全一致**。`uni0_2(cb5)` 后续 368B 为 bank 扩展；MLN FS 侧另有 `uni1_2(cb5)` 4512B（以 `0,0,0,1,0.5,0.275,0.2325,0.7` 起），属不同 stage 的常量块。
- **结论**：**同一份常量 bank，不是 bank 编号映射不同**；5-3 所见「NVN 256B vs MLN 624B」是绑定长度差异（NVN 绑 256B、MLN VS 绑 624B），前 256B 内容逐项一致。
- **证据路径**：同 6-1 / 6-3 证据目录；对照结果在 `HY41F-6-3-cb6-compare.txt` 末尾「MLN b127 cb5 hex」节。

---

## 需主 agent 接续 / 待复测

1. 用 `HY41F-6-1-dfsk-full.txt` 的全量 IB（4048B）、vb0/1/2（3680/5520/3680B）、cb6 672B、cb7 624B 在 CPU 上按 `0beaa31d` VS 语义重算 2016 顶点，判定「数据⇒小模型」还是「数据⇒扇形」。
2. 核实 MLN cb6 672B 14 骨同一化与 `vk_dispatch` 空操作的关系（6-3 已排除时刻差）。
3. 细束为 p22 draw #689 + A1 组多笔叠加（#691/#710 等），非单一 fs；若需彻底消除细束需按 16 个 key 集合或逐笔核对这几笔的顶点/骨骼状态。
