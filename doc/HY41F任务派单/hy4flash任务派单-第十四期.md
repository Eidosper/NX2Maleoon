# hy4flash 任务派单 · 第十四期：苔蔓 alpha 归因（组跳过定位 key）+ 存档 2 a180 岩壁/树冠分离 + 存档 4 蓝带/横幅时序 + 帧率基线

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第十四期结果回单.md`；证据放 `log\HY41F-evidence-20261228-<编号>-<代号>\`（跨日写实际日期）；文件名一律 `HY41F-` 前缀；实验号从 **0229** 起顺排（0228 及以前已被主线占用；回单里写清条 ↔ 实验号）。
> 前置：读 `doc\HY41任务回单\HY41F-第十三期结果回单.md`、`doc\实验记录.md` 0226/0227/0228（0228 有 b221 稳态 passdump 结论）、`doc\成功经验.md` S-045。
> 基线：设备当前 **b221（patch 3000024）**，app 已 stop（未锁屏）。若 `nx2m.ps1 status` 发现已装 patch 不是 3000024，先告知主 agent，**不要自行推包**。
> 纪律照旧：只用 `skipfs`（≤64 键，150 ms 热加载，改完等 **5 s** 再 shot）；`skipfs ""` 收尾；**不要改 C 代码**；调试中不退出 app（切后端除外）；收尾 `nx2m.ps1 stop`，**绝不锁屏**。
> **稳态口径（本轮新增）**：b221 下 MLN 的 UI 时间轴比 NVN 慢（进档 ~2.5 min 横幅才出现，0227）——**每张游戏图必须等到 HUD 全出（心 + 小地图）再拍**，不要按固定 65–70 s 拍；HUD 未出就再等 30 s 重拍。
> **设备共用**：主 agent 本轮不动设备（做离线修复/分析），等你回单。
> 工具：`skipfs` 用 `tools\passdbg_cli.py`（`Hdc(load_cfg())`, `send_bytes(csv,'skipfs')`）；分批跳过统一用 `skipfs "k1,k2,..."`，清空用 `skipfs ""`。

## 0. 已知输入

- 存档槽：slot1=初始台地崖边；slot2=初始台地（树+火山）；slot3=12/24 05:19（洞内看洞口，垂挂苔蔓）；slot4=12/23 19:18 时光之神殿遗迹；slot5=复苏神庙。
- **NVN 全量 fs key 清单（212 个）**：`work\cli\b221\nvn_fs_keys.txt`（空格分隔，来自 NVN HUD 帧 `f3522_index.txt`）。
- **「组跳过 + 二分」定位 shader 的标准做法**（比逐 key 快 10 倍）：
  1. 基线拍 1 张，紧裁目标框，记 mean/P50/P95，算每张相对基线的框内平均绝对差 mad；
  2. 把 212 个 key 分 4 组（每组 ≤54 键）逐组 `skipfs "<组>"` → 等 5 s → shot → 算 mad；哪组 mad 显著抬升 → 目标 shader 在该组；
  3. 对该组二分（27→14→7→3→1），每轮同样 5 s + shot，约 6–8 轮锁定单个 key；
  4. 锁定后单独 `skipfs <key>` 拍一张确认，再 `skipfs ""`；记录该 key 在索引里的 pass 号 / draw 行（能拿到索引时附上）。
  5. 若 4 组 mad 都没明显变化 → 回单写「全量分组跳过无显著变化」并附最大那组的 mad 数值。
- 旋转步长同 S-045：NVN `RSTICK_RIGHT:30`、MLN `RSTICK_RIGHT:20` 每 90°；若角度没对齐，照实记录看到的角度，不要反复校准。

---

## HY41F-14-1【P0】存档 3（slot3）洞口苔蔓：NVN 侧定位苔蔓 fs key + MLN 侧同 key 对照（实验 0229）

背景（0225）：slot3 a0 框 `(750,380,1400,950)`：NVN 亮黄绿、细密半透明、背景树/天空透出；MLN 暗绿偏不透明整片、叶簇粗大、透出少（mean −12.69、P50 −18.56）。hy4f 第十三期建议查挂片 alpha/混合/c1 sRGB。现在没人知道 NVN 里苔蔓是哪个 fs key 画的。

做法（会话 1：NVN slot3）：
1. `run -Backend nvn` → 模板进档 slot3 → 等 HUD 全 → 拍 a0 作为基线（MOSS 框沿用 `(750,380,1400,950)`，如构图变了按图微调并写明新框）。
2. 按上面「组跳过 + 二分」在 NVN a0 的 MOSS 框上找出「跳过它 → 苔蔓明显变没/变淡」的 key（可能不止 1 个，找 2–3 个最主要的）。
3. 每找到一个，单独 `skipfs <key>` 拍一张全屏 + 紧裁并排 `HY41F-14-1-moss-nvn-skip-<key>.png`（基线 / skip 后）。

做法（会话 2：MLN slot3）：
4. `run -Backend mln` → 进档 slot3 → 等 HUD 全 → 拍 a0 → 对第 2 步找到的 key 逐个 `skipfs <key>` 拍紧裁，看 MLN 上是否有同等变化（变没/变淡/没变化）。
5. 若 MLN 上 `skipfs <key>` **毫无变化** → 说明 MLN 里该 key 画的 pass 没覆盖到苔蔓区域或输入不同 → 回单明确写「MLN skipfs 后 MOSS 框 mad=…，目视无变化」。

产出：
- 表：`key | NVN skip 后 MOSS mad/mean/目视 | MLN skip 后 MOSS mad/mean/目视`；
- 图：NVN 基线 vs MLN 基线（已有可复用）、NVN skip 后 vs MLN skip 后并排；
- 若拿到索引：写清该 key 所在 pass 的附件/格式/blend/count 行原文（NVN vs MLN b221 稳态，MLN 侧 0228 的 `work\cli\b221\fogidx\f2561_index.txt` 可先查有没有同名 key）。

## HY41F-14-2【P1】存档 2 a180 岩壁/松树/高草：NVN 侧分离树冠 vs 岩壁光照（实验 0230）

背景（0224）：slot2 a180 框 `(1500,300,2700,1200)`：MLN 岩壁暗蓝灰但树冠更稀疏透亮、前草更亮（mean 反高 +11.40，mad 15.29/36.11%）。需要知道「树冠透亮稀疏」是 NVN 本来就有的还是 MLN 的差异（树冠 shader/alpha）——以及岩壁暗蓝灰差在哪。

做法（NVN 与 MLN 各 1 会话，slot2 → 旋转到 a180）：
1. 等 HUD 全后拍 a180。框分两个：`ROCK`（岩壁主体，按图自定，写明坐标）和 `CANOPY`（松树树冠，按图自定）。
2. 先在 **NVN** 上用「组跳过 + 二分」在 `CANOPY` 框上找控制树冠覆盖的 key（跳过后树冠变稀/消失）和 `ROCK` 框上找控制岩壁光照的 key（跳过后岩壁变亮/失去阴影）；记录 key 与 mad。
3. 再在 **MLN** 上对同 key `skipfs`，看是否同效（若 MLN 同 key 跳过后变化幅度/方向不同 → 输入或参数差）。
4. 若某框 4 组都没显著变化，照实写「无显著变化」+ 最大 mad。

产出：`HY41F-14-2-s2-a180-rock-canopy.png`（NVN/MLN 并排 + 框标记）、表 `框 | key | NVN skip mad/目视 | MLN skip mad/目视`。

## HY41F-14-3【P1】存档 4 蓝带 edf53542 逐槽 attctl + 横幅淡出时序（实验 0231）

**A. 蓝带（先复测 b221 是否还有）**：MLN slot4 → 旋转到 a270（`RSTICK_RIGHT:20`×3）→ 等 5 s → shot。若蓝带仍在：
- 用 `passdbg_cli` 对 edf53542 所在 pass 做 `attctl` 逐槽（`01,02,04,08,10,20` 逐个，每次等 3 s shot；或用 `LARECOMP_MLN_NOPASSPNG=1` 会话里 req_next 拉索引找该 pass 号）→ 记录哪一槽（C0/C1/…/depth）切换后蓝色消失/变化；
- 产出：`HY41F-14-3-s4-a270-blue.png`（现状）+ 6 槽对照小图 + 表 `槽位 | 切换后蓝色仍在/消失 | 备注`。
- 若 b221 已无蓝带：拍 1 张 a270 记「b221 未复现」即可。

**B. 横幅淡出时序（验证时间膨胀假说）**：slot1（或 slot4）NVN 与 MLN 各 1 次进档，从 HUD 出现那一刻起每 10 s 拍 1 张共 12 张（到 120 s），记录「区域名横幅」最后一次可见的时刻与完全消失的时刻（墙钟秒）。产出表 `后端 | 横幅首次可见(进档后 s) | 最后可见(s) | 消失(s)` + 结论：MLN 横幅持续时间是否 ≥ NVN 的 2 倍。

## HY41F-14-4【P2】帧率基线 measure_rate（实验 0232，有配额再做）

review2 的 `doc\NX2Maleoon-Review2-d8df0be\复核工具\measure_rate.ps1` 还没跑过。
1. `pwsh -File "...\measure_rate.ps1" -SelfTest` → 确认脚本自检通过（输出贴回单）。
2. 无诊断会话、干净状态：`... -Backend mln` 跑一次 → 记 `log\review-d8df0be\rate-*.json` 路径和关键数值（进游戏后稳态 fps）；再 `-Backend nvn` 跑一次。
3. 回单：两个后端稳态 fps + json 路径 + 脚本说明里默认的存档/等待口径（照抄）。**不要改脚本**。
注：b221 下主 agent 在 slot1 观测到 MLN 进游戏 ~3.0 fps（0227），需要这个脚本口径确认是回归还是场景/温控。

---

## 交付

- 回单 `doc\HY41任务回单\HY41F-第十四期结果回单.md`：14-1 ~ 14-4 逐条结论 + 表 + 图路径 + 实验号（0229 起）。
- 证据目录 `log\HY41F-evidence-<日期>-<编号>-<代号>\`（`HY41F-` 前缀）。
- 收尾：`skipfs ""`（如用过）→ `nx2m.ps1 stop`（**不锁屏**）。
- 14-1、14-2、14-3 有结论就先回中间结论（不用等全部做完）。