# hy4flash 任务派单 · 第九期：新存档位置 → 补记没记录过的 shader 效果 + 实体 shader 逐层对比

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第九期结果回单.md`；证据放 `log\HY41F-evidence-20261226-<编号>-<代号>\`；文件名一律 `HY41F-` 前缀。
> 前置：读 `doc\HY41任务回单\HY41F-第八期结果回单.md`（8-1 林克部位↔fs 表、8-3 draw 清单）与 `doc\实验记录.md` 0130–0133、`doc\成功经验.md` S-023。
> 基线：设备当前 **b147（patch 3000072）**。**用户已把存档换了个位置** → 进游戏后是新场景，会出现以前（洞内 HUD 帧 f13307）没见过的 shader / 物体 / 效果。
> 背景：b147 把 MLN 译文换成 NVN 同款翻译开关（structured 等）后，洞内 HUD 的 fan 和黄绿噪声消失、林克躯干/手臂/头发正常。本轮用户要求：**让 hy4f 去记录以前没记录到的 shader 的效果；对实体 shader 可以逐层对比。**
> 纪律照旧：`onlyfs` 仍不可用，只用 `skipfs`；`skipfs` 上限 64 键；调试中不退出 app（除切换后端）；收尾 `skipfs ""` → `nx2m.ps1 stop`，**绝不锁屏**。**不要改 C 代码**（C 代码归主 agent）。

## 0. 两条注意（b147 后新增）

- **加载变慢了**：b147 结构化翻译后，进 HUD 需要更久（上一次 77 s 还在黑屏加载，约 105 s 才出画面）。抓图前先 `nx2m.ps1 status` 看 `frames`（> ~2200 再抓），或 `shot` 看到黑屏就等 15 s 重拍。
- **存档位置换了**：标准流程照旧（`run -Backend nvn|mln` → `input "A:24"` → 4 s → `input "A:10"` → 3 s → `input "A:10"` → 等 ~45–60 s → `shot`），进游戏后看到的是新位置。若流程对不上（读档列表/确认框变了），如实记下并和主 agent 说。

---

## HY41F-9-1【P0】新存档位置：NVN 金样 + MLN(b147) 双后端基线

- `nx2m.ps1 stop` → `run -Backend nvn` → 标准流程到 HUD → `shot`（`HY41F-9-1-nvn-newpos.jpeg`）→ `status` → `stop`；
- `run -Backend mln` → 同流程（多等一会儿）→ `shot`（`HY41F-9-1-mln-newpos.jpeg`）→ `status`（**留着 app 别 stop**，后面接着用）。
- 回单写：
  1. 新位置是什么场景（洞内/洞外、白天/黑夜、能看到的物体、林克是不是带武器/盾）；
  2. 两张图整窗 diff（mad / >20 占比）+ 差异区坐标（分块或连通域）；
  3. 肉眼差异清单（按严重度排序，带局部紧裁图）：哪个物体缺、哪个花、哪个颜色不对。
- **如果 MLN 上画面是纯黑/卡加载**：`status` 看 stage/frames，等 20 s 再 shot；仍是黑的就记下 log 尾 30 行，交主 agent。

## HY41F-9-2【P0】NVN 新场景 (vs,fs) 全量清单 + 和旧台账比「哪些 key 是新的」

- 在 NVN 新位置帧上做 `passdbg_cli.py req_next` → `pull <outdir>` 拿 `f<N>_index.txt`（同 7-2 的方法）。统计：pass 数 / draw 数 / 不同 fs key 数 / 不同 vs key 数。
- 与 **7-2 的旧表**（`log\HY41F-7-2-pairs.txt`，204 个 fs key；或第七期回单 7-2 附表）对照：
  - 列「**新增 fs key**」表：`fs key | 配的 vs | draw 数 | pass 号范围 | n 分布 | 旧表有没有`（按 draw 数降序）；
  - 列「旧表有、新场景没出现」的数量即可（不用全列）；
  - 关联 GLSL：新 fs 的 GLSL 可以用设备 `files/build/glsl/` 里 MLN 的 8-hex dump（b147 跑过 MLN，有 key 名）帮忙看它是谁（颜色/采样/常数）。
- 可以顺手把新场景的 pass 结构（各 pass 的分辨率/附件数/角色，如 p08 主几何 MRT6、G5 合成…）简述一下，和旧 f13307 的 pass 布局对照差异。

## HY41F-9-3【P0】新 key 的「效果」记录（NVN 逐 key skipfs，补台账）

- 对 9-2 的**新增 fs key**（若 >64 个，按 draws 降序分批，每批 ≤64 键）在 NVN 新位置单会话逐 key/逐批 `skipfs` → 等 4–5 s → `shot` → `skipfs ""` → 等 3 s → 下一个。
- 每个 key 回单一行：`fs key | 停后画面缺了什么 / 变成什么（哪个物体、哪片特效、有没有颜色/阴影变化）| 有没有可见变化`。
- 没可见变化的写「无可见变化」，但**别省略**（以后有用）。
- 把「有可见变化」的做成局部紧裁对比图（base | skip | diff），名字 `HY41F-9-3-<fs8>.png`；全量统计表 `HY41F-9-3-skip-stats.txt`（含每键 mad / >20 占比，可用整窗或紧裁窗）。
- 有特别清楚的功能对应（如"这是树的叶子""这是水面""这是某某光照"）就记到 `doc\pass与shader功能记录.md` 的台账（追加式）。

## HY41F-9-4【P1】实体 shader 逐层对比（NVN vs MLN，同一帧）

用户原话：「对于实体 shader 可以逐层对比」。把「层」理解为下面两条，能做到哪条做哪条，做不了写清原因：

**(a) pass 层 / 图像层**
- MLN 有 per-pass PNG：`passdbg_cli.py req_next` + `pullpng`（或 `pull` 后看 `passdump/f<N>/p<id>.png`，pass id 和 index.txt 一致）。
- NVN 侧没有现成的 per-pass PNG：可用 **skipfs 隔离法**（停掉后面的层，只看某一层的贡献）或直接拿 7-2 的 pass 定义对。
- 目标：找出「**第一个不一致的层**」——例如 p08 G-buffer（实体着色）就不同，还是 p08 一致、G5 光照合成层才不同。给出对应层的两张图（NVN 金样对应层 / MLN p<id>.png）与 diff。

**(b) 实体 draw 层（S_geom / p08 G-buffer 的 MRT）**
- 从新场景 index 里取 p08 的实体 draw（vs,fs,n,pass）和 MLN dlog（`LARECOMP_MLN_DLOGVK=1` 之类，若能用）对照：**同一实体 draw 两侧的 vs/fs key、n、属性、cb 是否一致**；
- 若 MLN 的 per-pass PNG 能拿到 p08 的 p<id>.png，可与 NVN 的 p08 层图像做对比（若 NVN 没图则说明用 skipfs 替代的结果）。
- 回单给一张「层 → NVN vs MLN 一致/不一致」的表 + 第一个不一致点的判断。

## HY41F-9-5【P1·可选】两个遗留（新位置能看到就采）

- **树杈（武器）**：NVN 上属 fs `fb806e57`（4 笔蒙皮 draw：`ba59e0d6`×3 n=1584 + `0beaa31d`×1 n=768，p08 #405–408）。新位置如果林克背着武器/盾：拍 MLN 与 NVN 同角度紧裁，看 MLN 缺不缺；并用 skipfs `fb806e57`（NVN）确认它在新场景是不是还是那个东西。
- **正面脸**：转视角对着林克正面（或新位置林克本身面向镜头），拍 NVN vs MLN 紧裁对比，记下差在哪（脸黑/纹理错/眼睛…），作为下一轮定位脸的 shader 的线索。

---

## 交付

- 回单 `doc\HY41任务回单\HY41F-第九期结果回单.md`：9-1 基线+差异清单、9-2 新增 key 表、9-3 每 key 效果表、9-4 逐层对比表、9-5（做了的话）。
- 证据目录 `log\HY41F-evidence-20261226-<编号>-<代号>\`（`HY41F-` 前缀）。
- 收尾：`skipfs ""` 清干净 → `nx2m.ps1 stop`（**不要锁屏**，设备保持解锁）。
- 9-1 和 9-2 有结论就可以先回中间结论。