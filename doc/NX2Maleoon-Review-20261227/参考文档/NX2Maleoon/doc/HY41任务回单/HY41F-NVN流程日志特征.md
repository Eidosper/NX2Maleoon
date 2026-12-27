> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-NVN%E6%B5%81%E7%A8%8B%E6%97%A5%E5%BF%97%E7%89%B9%E5%BE%81.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# NVN 流程日志特征与各阶段耗时基线（HY41F / T8）

> 全部基于原 NVN 后端（`-Backend nvn`）的实机完整一轮（2026-12-25 17:37:30–17:40:30）。
> 证据：`log\HY41F-evidence-20261225-0087-nvn-logflow\HY41F-botwrecomp.log`（2,592,471 行，完整累积日志）、
> `HY41F-T8-steps.txt`（每步 `status`）、`log\HY41F-evidence-20261225-0085-nvn-baseline\`（7 张基线截图）。

## 1. 阶段表

耗时均从本轮实测时间戳计算（设备日志时间与本地时间一致，约 +0.4 s 写盘延迟）。

| 阶段 | 触发输入 | `status` 特征 | 日志特征行 | 耗时 |
|---|---|---|---|---|
| S0 启动 / runtime 构建 | `run -Backend nvn -MinFrames 500` | `app=alive backend=nvn frames=0→510 stage='shader warm-up'`，`run` 返回 `elapsed≈18s` | `17:37:30.481 [nx2m] runtime build Dec 25 2026 16:43:46`（构建戳，对 `work\libmain.so` mtime）；同秒 `[vk] driver setting from the settings: LARECOMP_BACKEND=nvn`；`17:37:33.214 [vk] bind only the changed stage's descriptor set (LARECOMP_SET_BIND_ONE)` | run 返回 18 s；首帧→标题稳态约 21 s |
| S1 shader warm-up | 自动（进标题前） | `stage='shader warm-up'` 保持不变（该字段全程不变，不能作为阶段判据） | `[vk] t=4.8 frame 149 fps 73.9 (1126 draws, compile 23)` → `t=21.1 frame 599 fps 30.0 (5567 draws, compile 0)`；`compile` 从 23/14/10 归 0 = warm-up 结束标志 | `t=4.8→21.1` ≈ 16 s（17:37:35→17:37:51） |
| S2 标题页稳态 | 无 | `frames` 持续 +30/s；`logTail` 为 `[audren] out ... voices=13-15/96` | `[vk] t=11.1..75.3 frame 298..2223 30.0 fps (5400~5776 draws, 0 skipped, 4680~4758 passes, compile 0)`；`[audren] out` 每秒 1 行（自启动即有，声音在=还在跑） | 约 64 s（至首次 A） |
| S3 读档列表 | `input "A:24"` | `inputUntil` 推到 `untilFrame`（如 2273），`frames` 越过该值后 `inputActive=False` | `17:38:46.469 [input] id 0 buttons 0x1 (sampling 8628)` → `17:38:47.273 buttons 0`；随后 `17:38:49 [vk] t=79.3 (12720 draws, compile 10)`，draw 从 ~5400 跳到 12720，新 shader 编译 `compile 43→10→0` | 按下 A → 读档界面约 3 s（17:38:46→17:38:49） |
| S4 确认框 | `input "A:10"` | `inputUntil` 再推约 +190 帧 | `17:38:53.369 [input] buttons 0x1` → `17:38:53.706 buttons 0`；`17:38:55 [vk] (9120 draws, compile 0)`，draw 回落到 ~9000 | 约 2 s（17:38:53→17:38:55） |
| S5 加载 tips 页 | `input "A:10"` | `inputUntil` 再推约 +140 帧；thread/编译密集 | `17:38:57.903 [input] buttons 0x1`；`17:39:01 [vk] 44.5 fps (8764 draws, compile 110)` → `17:39:03 67.2 fps (10739 draws, compile 66)`；`[kernel] CreateThread` 密集（本轮共 46 条，范围 17:37:30–17:39:03） | 约 3–5 s（17:38:58→17:39:03 截图仍是 tips；约 17:39:05 后切走） |
| S6 3D 加载 / 场景进入 | 自动（`tips` 后） | `frames` 增速降到 ~8–10/s（30 fps 统计窗口内仅 8–9 帧）；`logTail` 频繁是 `[kernel] CreateThread` | `17:39:09 [vk] 66.4 fps (17839 draws, 9366 skipped, compile 884)` = **本轮 shader 编译峰值 / 加载开始标志**；`17:39:11–17:39:42 fps 8.1–13.3, draws 73k–99k, compile 124→3`；`17:39:46 [vk] 26.3 fps (262960 draws, 8425 passes, compile 9)` = **3D 场景开始出图**；`17:39:52 compile 0` = 加载结束 | tips 结束 → 3D 稳态约 50–55 s（17:39:05→17:39:52） |
| S7 游戏内 HUD | 自动 | `frames` 约 +26/s；`[audren] voices=10-13/96` | `[vk] t=142.5..166.8 frame 3949..4579 25.0–26.4 fps (254221–264624 draws, 0 skipped, 8200–8643 passes, compile 0)` | 稳定态 ≥26 s（17:39:52→17:40:18） |
| S8 暂停菜单 | `input "PLUS:10"`（`MINUS` 为 `-`） | `inputUntil` 推约 +140 帧，`frames` 越过 | `17:40:18.280 [input] id 0 buttons 0x400 (sampling 10990)`（0x400 = PLUS）→ `17:40:18.610 buttons 0`；`17:40:19 [vk] (170781 draws, 84 skipped, 7507 passes, compile 80)` = 暂停切换帧；`17:40:21 起 30.0 fps (47168 draws, 0 skipped, 5531 passes, compile 0)` = 暂停稳态 | 按下 PLUS → 菜单稳态约 3 s（17:40:18→17:40:21） |

**汇总耗时（按下键到画面就绪）**：A1→读档 3 s；A2→确认 2 s；A3→tips 3–5 s；tips→游戏内 50–55 s；PLUS→暂停菜单 3 s；`run` 启动到标题稳态约 21 s（命令返回 18 s）。

## 2. 怎么用这份表判断卡在哪

1. **先看 `status` 三件套**：`backend` 必须是 `nvn`；`frames` 是否还在涨（30 fps 标题/暂停、26 fps 游戏内、8–10 fps 加载）；`inputUntil` 是否已推到位并越过（`inputActive=False` 且 `frames > inputUntil` = 注入已消费）。
2. **`stage='shader warm-up'` 全程不变，不能用它判阶段**；真正判据是 `status.logTail` 与 `log` 里的 `[vk] t=... frame ...` 周期行。
3. **按 `draws / passes / compile` 判定阶段**：
   - `~5520 draws / 4680 passes / 30 fps / compile 0` → 标题页稳态（或暂停菜单稳态，两者 draws/passes 接近，靠 `buttons 0x400` 与截图区分）。
   - `~12720 draws / compile 43→10→0` → 读档界面。
   - `~9000 draws / compile 0` → 确认框。
   - `compile 66–110 / fps 44–67 / draws 9k–11k` → 加载 tips 页。
   - `compile ≥ 800（本轮 884）/ fps 8–10 / draws 73k–99k` → 3D 加载/场景编译中，**这是慢的原因**，不是卡死；等 `compile→0` 且 `fps≈26 / draws≈264k` 即进游戏。
   - `fps 8–10` 持续超过 60 s 且 `compile` 不降 → 真卡住，拉 `hilog` / `native-faults.json` 查。
4. **输入未生效排查**：日志里应有 `[input] id 0 buttons 0x1`（A）或 `0x400`（PLUS）与抬起 `buttons 0` 成对出现。若 `status` 的 `inputUntil` 没推、日志无 `[input]` 行 → CLI 注入没送达；若 `inputUntil` 已过但画面不变 → 游戏逻辑没消费（不是 CLI 问题）。
5. **`[audren] out` 每秒一行**是「进程还在跑」的旁路证据；音频停了再看 `pidof` 与 `[vk]` 周期行。
6. **构建戳**：`[nx2m] runtime build <日期> <时间>` 用来确认跑的是哪一份 `libmain.so`，与本地 `work\botwrecomp-ohos\libmain.so` mtime 对照。
