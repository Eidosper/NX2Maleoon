# hy4flash 杂活派单 · 第四期（MLN 侧）— 花屏「fan」skipfs 二分定位 + b124 HUD passdump 复测

> 给 hy4flash：本期后端换成 **MLN**（`-Backend mln`），其余同前几期：只做测试 / 截图 / 统计 / 出参考结论，不改 C 代码、不重编、不装包。
> 开工前先读：`doc\调试指南.md`（nx2m CLI / passdbg）、`doc\实验记录.md` 的 0098 / 0102、`doc\HY41任务回单\HY41F-第三期结果回单.md`。
> 设备已装 **b124（patch 3000050）**，不用重装。
>
> **背景（2026-12-25 晚，b124 之后）**：
> - 主 agent b124 把 MLN present 节拍对齐了 NVN（`[pace] period` 中位 33.33 ms / 30.0 fps 网格；实验 0102）。MLN 游戏内 ~93 ms/帧（busy 73–76 ms，~10.7 fps；NVN 是 26 fps / 38.4 ms）——是性能差，不是 pacing。
> - 第三期回单（0099–0101）结论：NVN 默认 HUD 有 14–16 dispatch/帧（MLN `vk_dispatch` 是空操作，但 NVN `SKIP_CS=store` 同量跳过仍正常 → 非花屏直接主因）；MLN 缺的 404 draws / 10 fs 单停不可见；NVN 的 64×64 带 depth 加载 pass 进 HUD 就消失，MLN 游戏内每帧还在跑。
> - **现在的核心问题**：MLN 游戏内 3D 花屏——右半屏从洞口中部向右辐射的棕黑条纹「扇面」（下称 **fan**）；HUD 2D 元素正常。同一场景两次 HUD 截图画面还不一样（一次暗洞 `log\_b124_hud_probe.jpeg`、一次整屏黄噪点 `log\_b124_skip_base.jpeg`，两张都带 fan）→ 画面状态不稳。
> - 主 agent 的假设：fan 来自主几何 pass（`f2413` 的 p22，2804 draws / 81 个 fs key）里的某些 fs 管线 → 用 `passdbg_cli.py skipfs`（**热生效**，不用重启）在 MLN HUD 上二分，看停掉哪个 fs key 后 fan 消失。

## 0. 进度

| # | 任务 | 状态 | 结论落点 | 结果一行 |
|---|---|---|---|---|
| S1 | MLN HUD：花屏「fan」的 skipfs 二分定位 | ■ | `doc\HY41任务回单\HY41F-第四期结果回单.md` + 证据 `log\HY41F-evidence-20261225-0103-mln-fan-skipfs\` | 2026-12-25 定位主因 `fs 1ad85f817de34f81`（2 draws，单停主体恢复、独留即复现），落 `HY41F-第四期结果回单.md` §1 + §17 + 0103 |
| S2 | MLN b124 HUD passdump 复测（加载 pass / 主几何 vs 0089 `f2413`） | ■ | 回单 + 证据 `log\HY41F-evidence-20261225-0104-mln-hud-passdump\` | 2026-12-25 f2313 133p/4716d，主几何 p22 2804d/81fs 与加载 pass p7 302d 均未变；落回单 §2 + 0104 |
| S3（可选，时间够再做） | 若 S1 定不到单个 key：MLN 按 draw 序号区间（`LARECOMP_MLN_DRAWMIN/DRAWMAX`）复测 | —（跳过） | 回单 | 2026-12-25 S1 已定位单个 key，按派单约定跳过 |

## 1. 红线 / 速查

- 鸿蒙 PC **不锁屏**（不 `power-shell suspend`、不按电源键）；每轮收尾 `passdbg_cli.py skipfs ""`、`attctl ""`、`nx2m.ps1 stop`。
- 只用 `-Backend mln`；不改源码、不 build、不 install（设备已是 b124 / patch 3000050）。
- 文件名一律 `HY41F-` 前缀；证据目录 `log\HY41F-evidence-20261225-<编号>-<代号>\`；实验编号从 **0103** 往后接（0102 是主 agent 的 b124）；`doc\实验记录.md` 末尾追加 `## 0103 ….`；文档只追加、不删改旧内容。
- 快捷命令：
  ```powershell
  $env:HDC_SERVER_PORT = '8710'
  $cli  = 'D:\NX2Maleoon\backends\BOTW2MaleoonNative\scripts\nx2m.ps1'
  $py   = 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe'
  $pdbg = 'D:\NX2Maleoon\tools\passdbg_cli.py'
  pwsh -File $cli run -Backend mln -MinFrames 500 -TimeoutSec 240
  pwsh -File $cli input "A:24"; Start-Sleep 3; pwsh -File $cli input "A:10"; Start-Sleep 2; pwsh -File $cli input "A:10"
  # MLN 慢：input 完还要等 ~35–40 s 才到 HUD（左下「复苏神庙」大字 + 右下小地图 + 左上血心）；用 status / shot 确认
  pwsh -File $cli shot "D:\NX2Maleoon\log\HY41F-evidence-…\HY41F-xxx.jpeg"
  & $py $pdbg skipfs "key1,key2"   # 逗号分隔的 fs key 前缀，热生效；"" 清除
  & $py $pdbg req_next             # S2 用：下一帧 dump
  ```
- 设备安静时 MLN 游戏内约 93 ms/帧 → **改 skipfs 后等 3 s 再 shot**（≈ 30 帧）。
- 参照索引：`log\evidence-20261225-0089-mln-hud-passdump\f2413_index.txt`（MLN HUD dump：132 passes / 4714 draws）：
  - **p07** = 64×64 带 depth 加载 pass，302 draws，draw 序号范围 **[19, 321)**（整帧累计 draw 序号）；
  - **p22** = 主几何 2804 draws，范围 **[331, 3135)**（81 个 fs key）；
  - 整帧 4714 draws。
- 拿不准就写「待复测」，别猜；所有结论要能对应一个证据文件。

## 2. 任务详情

### S1（主任务）MLN HUD 花屏「fan」的 skipfs 二分

**目标**：找出「停掉哪个 fs key（或哪几个）之后，右侧辐射条纹 fan 消失」。

1. MLN 按上面流程进 HUD，`shot` 确认 fan 在场（对照 `log\_b124_skip_base.jpeg`：右半屏、从洞口中部向右辐射的棕黑条纹）。先拍 2 张当基线（`HY41F-fan-base-0/1.jpeg`）。
2. 候选 = `f2413` p22 的 81 个 fs key（按 draws 降序，括号内是 draws）：
   `65060efc:358 1f8a373b:247 9fa04516:247 0b135b39:237 0f502061:218 e06c1d47:132 3c36bf2a:120 58287608:100 63a206f1:94 70b4b629:85 5ed52f95:77 d76d67d0:68 40a886c4:65 ea9dd61d:64 6a087382:58 c275cf2a:56 56094424:54 eb4c26eb:52 8d31e303:38 a92aca77:31 cd4b5975:30 ecdd46b6:30 3604f1a6:27 7c615c12:25 edf53542:22 20ae8fcb:19 76d62e68:19 2bc18a84:18 f5b9cb4d:17 f984e489:16 6e214a01:14 d62e0f28:13 28b4661d:13 9c07ea3c:11 d6a71504:9 dc29d116:9 479fe685:9 cb313035:9 93c43cfe:7 1fec62aa:6 2bcf76cb:6 24f79f0f:5 fb806e57:4 ff9aa22e:4 f47d5bb5:4 4f7f070e:4 f8c41dd8:3 72d279c0:3 9d7eb31a:3 ae053097:3 fe01a131:3 390389ef:3 1ad85f81:2 cdcdd945:2 af04e183:2 e7e2a621:2 84b01e19:2 59bd3cfd:2 02d58e39:1 03a88d65:1 a9d55e44:1 87956ce5:1 b00ed895:1 2bae8504:1 defbf88b:1 ca4b5989:1 ecb84ca0:1 0ba56df8:1 d14b1a2b:1 1af009ca:1 a5574c52:1 388ac749:1 55f1ba40:1 7ee196c3:1 61e6a9bf:1 97439d9d:1 97f9bd63:1 3543fb38:1 edc633f6:1 1bf66d02:1 5445e444:1`
   （也可自己从 `f2413_index.txt` 的 pass 22 抽 `fs <hex>` 去重计数。）
3. **二分**（`skipfs` 逗号列表 = 这些 key 的 draw 都不画，热生效）：
   - 第一轮先停一半（如降序前 20 个）→ 等 3 s → `shot` → 看 fan 还在不在 → 在 ⇒ 元凶在**没停**的那半；不在 ⇒ 在**停掉**的那半。
   - 每轮候选减半直到剩 1–3 个；对最后的 key **单独停一次** `shot` 复核。
   - 每轮记：停的 key（挑几个代表+个数）、shot 文件名、fan 在/不在、画面其它变化（洞壁/天空/血心/文字有没有缺）。
   - 提示：若一次停太多画面全黑/全花分不清，先试 0094 在 NVN 上有效的 4 个：`65060efc,1f8a373b,9f7e15ce,3c36bf2a`（注意 `9f7e15ce` 不在 p22 列表里）。若停在某个 key 后 fan 只是变淡/部分消失，如实写。
   - 若二分到最后一组（1–3 个 key）全停后 fan 仍在 → 如实写「p22 fs 里没找到」，转 S3。
4. 产出：
   - 回单 `doc\HY41任务回单\HY41F-第四期结果回单.md`：表 `key | draws | 停后 fan 消失? | 其它肉眼变化 | 备注`；写清最终 key 与归类（对照 `doc\pass与shader功能记录.md` §15）。
   - 证据：`log\HY41F-evidence-20261225-0103-mln-fan-skipfs\`（基线 2 张 + 每轮 `HY41F-fan-r<NN>-<说明>.jpeg` + `HY41F-fan-log.txt`）。
   - `doc\实验记录.md` 追加 `## 0103 mln-fan-skipfs（2026-12-25）`；`doc\pass与shader功能记录.md` 末尾追加 `## 17. MLN 游戏内 3D 花屏（fan）skipfs 定位（实验 0103）`。
5. 收尾 `skipfs ""`。

### S2（顺手，同一次 MLN HUD 会话里做）MLN b124 HUD passdump 复测

- S1 的 MLN HUD 会话里：`& $py $pdbg req_next` → 等 3 s → `& $py $pdbg pull "D:\NX2Maleoon\log\HY41F-evidence-20261225-0104-mln-hud-passdump"`（会存最新 `f<N>_index.txt` 并打摘要）。
- 记录：帧号 / pass 数 / draws 总数；**主几何 pass 的 draws 与 fs key 个数**；**64×64 带 depth 加载 pass 是否还在、draws 多少**；与 0089 `f2413`（132p / 4714d / p22 2804d / p7 302d）对比有没有变。
- 产出：回单里一张小表 + `doc\实验记录.md` `## 0104 mln-hud-passdump-b124（2026-12-25）`；证据目录同上。
- 注意：passdump 抓的那一帧可能因画面状态不稳（暗洞/黄噪点）主几何 draws 略不同，如实记即可。

### S3（可选，S1 没定位到才做）draw 序号区间二分

- 用 env（**重启生效**）`LARECOMP_MLN_DRAWMIN / LARECOMP_MLN_DRAWMAX`（只画每帧 draw 序号 ∈ [min,max) 的 draw；每帧从 0 数，序号≈ `f2413_index.txt` 里整帧累计的 draw 序号）：
  `pwsh -File $cli run -Backend mln -EnvExtra "LARECOMP_MLN_DRAWMIN=331 LARECOMP_MLN_DRAWMAX=3135" -MinFrames 500 -TimeoutSec 240` …（p22 范围 [331, 3135)，整帧 4714；先用只画 p22 试一下 fan 还在不在）。
- 每轮 ~2.5 min（要重开），只在 S1 没定位时才做，能做几轮算几轮。

## 3. 交作业

- 回单：`doc\HY41任务回单\HY41F-第四期结果回单.md`（进度表 + S1/S2/S3 + 待复测 + 证据索引），**文件名前缀 `HY41F-`**。
- 实验：`doc\实验记录.md` 追加 0103 / 0104；`doc\pass与shader功能记录.md` 追加 §17。
- 收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`），**不锁屏**。