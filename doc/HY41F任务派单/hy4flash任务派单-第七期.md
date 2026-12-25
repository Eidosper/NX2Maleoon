# hy4flash 任务派单 · 第七期

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第七期结果回单.md`；证据放 `log\HY41F-evidence-20261226-<编号>-<代号>\`；文件名一律 `HY41F-` 前缀。
> 前置：先读 `doc\实验记录.md` 的 **0106–0113** 和 **0120**、`doc\pass与shader功能记录.md` §19、`doc\调试指南.md` §5（passdbg_cli）。
> 基线：设备已推 **b133（patch 3000058）**。MLN 用 `nx2m.ps1 run -Backend mln`，NVN 用 `-Backend nvn`。进 HUD 流程同前：run → `input "A:24"` → 3s → `input "A:10"` → 2s → `input "A:10"` → 等 ~30–45s 到 HUD 洞内（画面稳定再截图，别按固定秒数盲等）。

## 背景（用户定的排查法，本轮照这个做）

- 用户判定：fan 不是几何错位，**像是打在林克身上的光照**（从无限远平行打过来的光，"垂直打在林克身上"）—— 一个待验证的假设。
- 用户提的三步法：
  1. 先把**光照、模糊等特效 shader 停掉**，筛出「只画图」的 shader；
  2. 物体 shader 按 **(vs,fs) pair 逐个 A/B**（NVN 金样 vs MLN 复现），保证行为一致；
  3. 再把处理链 shader **逐个加回**，每加一个 A/B 一致。
- 原则：**先在 NVN 上做出「最小正确绘制」金样**，再到 MLN 上同参数复现比对；坑（depth 依赖、动态等）以 NVN 上一看为准。
- 工具（b133）：`passdbg_cli.py skipfs <csv>`（黑名单：停绘命中的 fs）；**新增 `onlyfs <csv>`（白名单：只画命中的 fs，其余全停）**。都热生效（~150 ms 轮询），`""` 清空，全程**不要 stop/run 重启**。
- 0120 主 agent 首测（MLN HUD 洞内）：
  - `skipfs 1ad85f81` **有效**：大面积 fan → 右上细束、复苏神庙横幅消失（与 0112 一致）。
  - `onlyfs 1ad85f81` **画面完全不变**（完整场景+fan+HUD 都在，两次 shot 逐像素一致）→ **疑似 onlyfs 没生效**；NVN 侧还没测，你 7-1 验证。
- 已知世界帧 draw 表（MLN，前 2600/4031 笔）：`log\evidence-20261225-0117-mln-skin\run4-dlog-vk.log`。其中 #686 vs `0beaa31d` fs `1ad85f81` n=2016（5-1 判定的大 fan 主因）、#687 vs `7324d87d` fs `1ad85f81` n=8850、#639 vs `f65d0f66` fs `a9d55e44` n=3696（细束）…
- G-buffer 槽位语义（**旧项目紫毫 = NVN→Vulkan 的 NVN 侧资料，只当语义参考，不是 MLN 证据**；摘录见 `doc\pass与shader功能记录.md` §21）：6 色主批次 = c0 材质ID（R 通道，×255；旧资料证实水面=22）、c1 albedo、c3 世界法线（n*2−1）、c5 HDR 附加材质（B10G11R11）、depth D32F；槽 2/4 是 1/3 的别名槽。fs `1ad85f81` 写 c0/c1/c3 → 标准 6 色 G-buffer 材质 shader；其 c0=常数 0.05098 → **material ID 13**。光照 pass 是采样纹理读 G-buffer（不是 subpassLoad）。旧资料 6 色主批次 2049 draws/25 pass ↔ 我们 MLN dlog `nc=6 dw=1` 2026 笔，结构对得上。

## 冻结游戏时间（用户建议，防止光照/天气变化）

- **首选**：进洞后站定不动。0120 实测 MLN HUD 洞内除 fan 区域外帧间像素 diff≈0.0，画面是稳态的。
- **硬冻结**（需要时）：`hdc shell kill -STOP <pid>`（pid 用 `nx2m.ps1 status` 的 `pid=`；hdc 要 `$env:HDC_SERVER_PORT='8710'` + `-t 7QB0226728001177`）把 app 进程停住，屏幕停最后一帧 → `shot` → `kill -CONT <pid>` 恢复。⚠ 停住时 `status` 的 frames 不涨是正常的；**别在 STOP 状态下去 stop app，别锁屏**。
- 对比时两边尽量取同一阶段（复苏神庙横幅淡出后的稳定态）；每步等待时间固定。

## 任务

### HY41F-7-1【P0】onlyfs 生效性验证（NVN 必做；MLN 复核一次）

- NVN：`run -Backend nvn` → 进 HUD 洞内 → `shot` 基线 → `py -3.13 tools\passdbg_cli.py onlyfs 1ad85f81` → 等 3–5s → `shot` → `onlyfs ""` → 等 3s → `shot` 恢复确认。
- MLN：b133 下同样再走一遍（主 agent 这边测到的是「不变」，请你复核）。
- 回单：NVN / MLN 各自 onlyfs 前 / 后 / 恢复 的截图路径 + 一句结论（生效 / 没生效）。
- **若 NVN 上 onlyfs 也不生效 → 立刻回单告知主 agent**（主 agent 在 b134 里给 passdbg 加统计日志），后续依赖 onlyfs 的 7-3/7-4 改用 skipfs 反选或等 b134。

### HY41F-7-2【P0】NVN HUD 帧的 (vs,fs) pair 全量清单 + 功能分类（可离线，先做）

数据源：NVN HUD 帧 passdump index `log\HY41F-evidence-20261225-0083-nvn-2d-states\f13307_index.txt`（97 passes / 4821 draws / 212 fs；不够可 `passdbg_cli.py req_next` + `pull` 重抓一帧），加 `doc\pass与shader功能记录.md`、前几期回单。

- 交付一张表（回单里写）：每个 fs key 一行 —— `fs key | 配哪些 vs | draw 数 | pass 号范围 | 归类 | 依据`。
  归类建议四类：**S_geom**（物体几何/G-buffer 写入，"只画图"的）、**S_fx**（光照/阴影/模糊/后处理/色调映射/合成）、**S_2d**（HUD 2D：文字/图标/小地图…）、**未知**。
- 再给三个集合的**建议 skipfs / onlyfs 列表**（逗号分隔，8 位前缀，注意 skipfs 上限 64 个）。
- 要明确回答一个问题：**`1ad85f81` 到底是写 G-buffer 的物体着色（林克皮肤/身体），还是往屏幕上出图的「光照」pass？** 依据：0109（p022 的 c0 里已有 fan）+ 0120 + 你自己的 index 归类。

### HY41F-7-3【P0】NVN 金样①：只画 `1ad85f81` 的 NVN 画面（依赖 7-1 NVN onlyfs 生效）

- NVN HUD 洞内：`onlyfs 1ad85f81` → 稳定 → `shot` 存 `HY41F-7-3-nvn-only-1ad85f81.jpeg`；写清看到什么（黑屏？林克色块？G-buffer 像？有没有 fan？）。
- `onlyfs ""` 还原。
- 若 NVN onlyfs 无效：跳过并说明；不要硬凑。

### HY41F-7-4【P0】NVN 金样②：停掉「特效类 shader」后的最小可读画面

- 用 7-2 的 S_fx，在 NVN HUD 洞内**逐组** `skipfs`：
  a) 先停光照/阴影类 —— NVN 剩余画面长什么样（expected：几何/未光照的样子）；
  b) 再停模糊/后处理/色调/合成类；
  c) 记下每组停绘的 fs 列表 + NVN 截图（`HY41F-7-4-*.jpeg`）。
- 目的：得到「只靠物体（几何）shader 的最小正确绘制」作为后面的 A/B 基准。若某组一停就全黑，记下是哪个组（说明它承担了最终合成）。
- 每步 `skipfs ""` 清空再下一组。

### HY41F-7-5【P0】MLN 同参数复现 + 逐 pair A/B

- 把 7-4 得到的最小集合，在 **MLN** 上用同一 skipfs/onlyfs 集合跑 → `shot` → 与 NVN 金样逐像素 diff（PIL/numpy，写进回单：mean、>20 像素占比）+ 肉眼描述。
  - 一致 → 记「已验证正确集」；不一致 → 记录差在哪（差区位置、像什么、fan 有没有）。
- 然后在最小帧上，**一次只放开/关闭一个 pair（或一个 fs 组）**做 A/B（NVN 一张、MLN 一张、diff），逐个推进，找出第一个不一致的 pair/组。

### HY41F-7-6【P1】处理链 shader 逐个加回（7-5 之后再做）

- 在最小帧基础上按 pass 顺序把 S_fx 一组一组加回；每加一组 NVN/MLN 各一张 + diff；找第一个引入不一致的组。若时间不够，把「每组清单 + 各自 NVN/MLN 截图」留下即可。

## 交付
- 回单 `doc\HY41任务回单\HY41F-第七期结果回单.md`：每条写「做了什么 / 看到什么 / 结论 / 证据路径」。
- 证据目录 `log\HY41F-evidence-20261226-<编号>-<代号>\`，文件名 `HY41F-` 前缀。
- 全部结束：`nx2m.ps1 stop` 停 app（**不要锁屏**）；把设备控制文件清干净：`passdbg_cli.py onlyfs ""`、`skipfs ""`。