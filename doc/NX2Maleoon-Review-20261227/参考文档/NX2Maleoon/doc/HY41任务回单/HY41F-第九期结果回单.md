> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%AC%AC%E4%B9%9D%E6%9C%9F%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 第九期（v2）结果回单（2026-12-26）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单-第九期.md`（HY41F-9-1 ~ 9-5）
> 基线：b147（patch 3000072），新存档位置（洞外阳光/草地/树/石山，林克背树杈）；只用 `skipfs`（禁用 `onlyfs`），调试中不退出 app（除切后端），未改 C 代码。
> 实验号：0136（9-1 NVN）、0137（9-1 MLN dlog/GLSL）、0138（9-2/9-3/9-4/9-5）。证据目录 `log\HY41F-evidence-20261226-<编号>-<代号>\`，文件名 `HY41F-` 前缀。
> 收尾 `skipfs ""` → `stop`（`app=dead`），未锁屏。

## 进度

| 条目 | 状态 | 一句话结论 |
|---|---|---|
| 9-1【P0】树杈 `fb806e57` 断在哪一步 | ■ | **① 少发 3 笔 + ③ 已发 2 笔编过但无可见输出**；非 ② 编译失败，非 blend/cm 差异 |
| 9-2【P0】正面脸 `a9d55e44` 层定位 | ◐ | dlog/GLSL 确认 1 笔发出且 structured 编过；**正面视角与 pass PNG 受限，层定位待补测**（详见下） |
| 9-3【P2】新增 fs 清单 | ■ | 19 个新增 fs 全在 p7 天空预计算 / p26 夜空，与林克无关（引用 §24 用户 pass 表） |
| 9-4【P1】实体逐层对比 | ◐ | draw 层林克 (vs,fs,n) 两侧一一对应、但 MLN 实际少提交 3 笔 `fb806e57`；pass PNG 不可用 |
| 9-5【P2】`af04e183` | ■ | 两侧 index 各 2 笔（144+576），当前场景不可见（与用户手测一致） |

---

## HY41F-9-1【P0】树杈 `fb806e57`：MLN b147 断在哪一步（实验 0136–0137）

### 1. NVN 对照 + 紧裁树杈框
- **树杈紧裁框 `T=(1280,950,1850,1700)`**（570×750，含整根斜挎树杈与林克）；全窗观察框 `(290,265,2838,1735)`。
- NVN HUD 洞外新位置：`skipfs fb806e57` → 等 5 s → **背后斜挎的整根树杈（从左下到右上）完全消失**，其余林克部件不变（树杈紧裁 mad=8.90 / 18.43% >20，含手臂 idle 动画差）。
- 证据：`log\HY41F-evidence-20261226-0136-nvn-tree\`（`HY41F-9-1-nvn-base.jpeg`、`HY41F-9-1-nvn-skip-fb806e57.jpeg`、`HY41F-9-1-nvn-compare.png`、`HY41F-9-1-tree-tight.png`）。

### 2. MLN b147 dlog（`LARECOMP_MLN_DLOGALL=1800-3200:8:4000`）
- 首次 `:2` 配额落在加载帧（2066/3043 draws，无林克 fs）；放宽 `:8` 后 HUD 主几何提交（draws≈3174–3188）命中全部 13 个林克 fs。
- **`fk=fb806e57` 每帧 2 笔**（不是 0，也不是 4–5 笔）：
  ```
  06:06:14.442 [mln] dll [323] i=323 idx it=1 n=1584 ... be=0 wm=f ... vk=ba59e0d6 fk=fb806e57 cb6=3eb5dc000/384 vb0=3686a3f78/5168/0 vp=0,0,1600,900 sc=0,0,1600,900 P=1600x900 cm=3f bl=3:5/6/5/6/4/4
  06:06:14.442 [mln] dll [324] i=324 idx it=1 n=768  ... be=0 wm=f ... vk=0beaa31d  fk=fb806e57 cb6=3e921f000/5328 vb0=38444be00/2720/0 vp=0,0,1600,900 sc=0,0,1600,900 P=1600x900 cm=3f bl=3:5/6/5/6/4/4
  ```
  后续 5 次提交同样每帧 2 笔（n=1584 + 768）。
- **对比 NVN `f2200` p22 的 4 笔**：`ba59e0d6` n=1584 ×3、`0beaa31d` n=768 ×1，`blend=0x0`、`cm=0xf0ff`（§24 另一帧 f10736 p32 为 5 笔，多一笔 `ba59e0d6` n=396）→ **MLN 少提交 2–3 笔 `ba59e0d6`**。
- **状态对比**：MLN 的 `be=0 wm=f cm=3f bl=3:5/6/5/6/4/4` 与正常显示的 `1ad85f81 / a9d55e44 / 9d7eb31a` 等林克 draw **完全一致** → blend / colour mask 记法差异不是树杈独有问题。
- 证据：`log\HY41F-evidence-20261226-0137-mln-tree\HY41F-9-1-mln-dlog2.log` 与 `HY41F-9-1-mln-dlog.log`。

### 3. MLN b147 GLSL 与 NVN 金样比对
- ⚠ **澄清**：派单提到的 `log\HY41F-evidence-20261226-0131-nvn-glsl\nvn-glsl\<8位key>_*.glsl` 是第八期 8-2 备份时残留的**旧 MLN dump**（487 个 8 hex key 名文件），**不是 NVN 金样**（NVN 金样文件名为 ≥9 hex `code_addr`）。此处用「b147 新 dump vs 旧 b146 dump」对比：

| 文件 | b147 新 dump | 旧 dump（b146） | switch | `#define fmin` | cbw |
|---|---:|---:|---:|---:|---:|
| `fb806e57_fs.glsl` | 8378 B | 8028 B | 0 | 1 | 0 |
| `ba59e0d6_vs.glsl` | 16683 B | 16462 B | 0 | 1 | 0 |
| `0beaa31d_vs.glsl` | 20871 B | 20650 B | 0 | 1 | 0 |
| `a9d55e44_fs.glsl` | 11788 B | 11438 B | 0 | 1 | 0 |
| `f65d0f66_vs.glsl` | 58869 B | 60119 B | 0 | 1 | 0 |

- b147 全部为 **structured 形态（switch=0、有 `#define fmin min`）**，无编译失败；`fb806e57_fs.glsl` 写 c0/c1/c3（同 1ad85f81 族），L77–81 有条件 `discard`（`uintBitsToFloat(r7) < uintBitsToFloat(cb7[38][1])`）。

### 4. MLN 直接 `skipfs fb806e57` 验证
- 在 b147 HUD 上 `skipfs fb806e57` → 等 5 s → 树杈紧裁 mad=5.54 / 11.88% >20，diff 热区**无树杈形状的白块**（仅间歇黄噪点与林克微动）→ **已发出的 2 笔没有可见贡献**。
- 证据：`log\HY41F-evidence-20261226-0137-mln-tree\HY41F-9-1-mln-tree-tight.png`、`HY41F-9-1-mln-base3.jpeg`、`HY41F-9-1-mln-skip-fb806e57.jpeg`。

### 5. 断点结论
**不是「① draw 完全没发」，也不是「② shader 没编过」**，而是：
- **① 部分少发**：每帧 2 笔 vs NVN 4–5 笔，少 2–3 笔 `ba59e0d6`（n=1584×2 + 396）；
- **③ 已编过但输出空/被剔（或 ④ cb6/深度致不可见）**：已发 2 笔（n=1584 `ba59e0d6` + n=768 `0beaa31d`）的 shader 编译正常、blend/cm 与躯干一致，但停绘前后画面无树杈变化。建议主 agent 核对这两笔的 cb6 骨骼（384B=8 骨 / 5328B=112 骨）、顶点流与 `fb806e57_fs.glsl` 的 `discard` 阈值 `cb7[38][1]`。

---

## HY41F-9-2【P0】正面脸 `a9d55e44`：现状与受限项（实验 0138）

- **做了什么**：MLN b147 尝试 `ZL:15` / `L:15` / `R:15` 输入转镜头；抓 MLN f10736 passdump index 与 GLSL/dlog；核对 `a9d55e44` 的 draw 与 shader 形态。
- **看到什么**：
  - `a9d55e44`（vs `f65d0f66`, n=3696）在 NVN f2200 p22 与 MLN f10736 p32 **均 1 笔、参数一致**；MLN dlog2 中 `fk=a9d55e44` 命中 1 笔（i=305, n=3696, be=0, wm=f, cm=3f, bl 同其它林克 draw）→ **draw 正常发出**。
  - MLN b147 `a9d55e44_fs.glsl` 11788B、`f65d0f66_vs.glsl` 58869B，均 structured（switch=0、`#define fmin min`），无编译失败。
  - 脚本输入 `LARECOMP_INPUT` **只支持按钮名（A/B/ZL/L/R/方向键…），不支持右摇杆轴**，无法把镜头转 180° 到林克正面；试探 ZL/L/R 后林克仍背对镜头。且本轮 MLN 处于间歇性黄绿条纹态（与 0124/9-1 base3 同族），无法做干净的正面视觉对拍。
  - `pullpng f10736` 返回 **119 个 `pNNN: missing`** —— 该帧未写出 per-pass PNG（`mln_pass_img_dump` 仅导 8-bit/10-bit 特定格式且需 armed-frame），故未能用 G-buffer PNG 直接定位「G-buffer 层 vs p58 光照层」。
- **结论**：目前只能确认 **draw 与 structured shader 在 MLN 侧都正常发出/编译**；「正面脸差在哪、坏在哪一层」**待补测**（需用户手动转正面拍 NVN/MLN 同角度紧裁头部图，或提供开启 pass PNG 的帧）。按派单「不硬凑」如实标注。
- **证据路径**：`log\HY41F-evidence-20261226-0138-mln-face\`（`HY41F-9-2-try-{zl,l,r}.jpeg`、`HY41F-9-2-try.png`、`f10736_index.txt`）。

---

## HY41F-9-3【P2】新位置新增 fs key（补缺）

- 数据源：NVN 新位置 `work\cli\p-index-now\f2200_index.txt`（134 passes / 4702 draws / 211 fs）vs 7-2 旧表 `f13307_index.txt`（204 fs）。
- **新增 19 个 fs、移除 12 个**，其中 **17 个新增全在 p7**（用户手测 §24.1：p7 = 整个天空/LUT 大气预计算，287d / 64x64 / 21 fs），另 `5291d747` 在 p26（夜晚天空）；**无一属于 p22 林克主几何**。按优先级 P2 且 §24.1 已有 p7 用户手测表，未逐个 skipfs 补图。
- 新增清单：`4bff396a`(59d)、`5bea8871`(52d)、`8b46c30f`(41d)、`17e51184`(39d)、`8080aee8`(23d)、`6eec5ef2`(16d)、`0e4d72be`(11d)、`9169e771`(9d)、`00a11cfe`(9d)、`3e83566a`(7d)、`b6f2ac40`(7d)、`94fa4af1`(5d)、`809a1c3c`(1d)、`55ea395b`(1d)、`4548a9f2`(1d)、`5291d747`(1d, p26)、`8fcbec89`(1d)、`7fc117ce`(1d)、`27013191`(1d)。

## HY41F-9-4【P1】实体逐层对比（draw 层 / pass 层）

- **draw 层**：NVN `f2200` p22（2805d）vs MLN `f10736` p32（2081d），13 个林克 fs 的 `(vs, fs, n)` **逐项一一对应**（含 `1ad85f81` 2016/8850、`a9d55e44` 3696、`fb806e57` 1584×3+396+768、`af04e183` 144+576）；唯一区别是 `fb806e57` `ba59e0d6` n=396 在 f10736 多 1 笔（§24 已注明帧间差异）。
- **第一个不一致点（draw 提交层）**：MLN dlog 实际每帧只提交 **2 笔 `fb806e57`**（1584+768），比 index 预期少 2–3 笔（与 9-1 一致）；其余林克 draw 提交数一致。
- **pass 层**：MLN per-pass PNG 本轮未写出（`pullpng f10736` 全 missing），无法做实体逐层 PNG 对拍；pass 效果表以 §24.1 用户手测为准（p7 天空、p22 主几何、p58 物体光照、p64 除天空全黑遮罩、p117 全屏黑只剩 HUD 等）。

## HY41F-9-5【P2】`af04e183`（vs `68a3fa64`×2, 144+576）

- NVN f2200 p22 与 MLN f10736 p32 各 2 笔，MLN dlog 也有 2 笔；当前新位置画面上看不出效果，**当前场景不可见**（与用户手测一致，可能当前未装备）。

---

## 交主 agent / 待补测

1. **树杈 `fb806e57`**：优先查 MLN 为何每帧少提交 2–3 笔 `ba59e0d6`，以及已发 2 笔的 cb6 骨骼 / 顶点流 / FS `discard`（`cb7[38][1]`）是否致输出空。
2. **正面脸 `a9d55e44`**：需用户手动转正面拍 NVN/MLN 同角度紧裁头部图，或提供开启 pass PNG 的帧，才能定「G-buffer 层 vs p58 光照层」。
3. 澄清：`0131-nvn-glsl\nvn-glsl\` 里的 8 位 key 名 GLSL 是旧 MLN dump（487 个），NVN 金样是 ≥9 hex code_addr 文件名；请勿混用。
