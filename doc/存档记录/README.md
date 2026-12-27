# 存档记录（按分组）

用途：把不同来源/不同批次的 BOTW 存档分组记录在这里（点位、槽位表、验证状态、已关联的问题）。**原始镜像不入库**：
PC 镜像在 `work\saves\<组名>\save_0`，设备端快照在 `files/save-points/<组名>`；本目录只放文字记录。

| 分组 | 快照名 / PC 镜像 | 来源 | 记录 |
|---|---|---|---|
| 第一组 | `plateau-1226` → `work\saves\plateau-1226\save_0` | 2026-12-26 设备备份（`_preinstall-20261226` 同源，仅 `option.sav` 不同） | [第一组-plateau-1226.md](第一组-plateau-1226.md) |
| 第二组 | `group2` → `work\saves\group2\save_0` | 用户 2026-12-27 23:02 手打，`temp\save\save_0` 原件 | [第二组-group2.md](第二组-group2.md) |

## 术语约定

- **目录槽号 `dir N`**：磁盘上 `save_0/N` 的 N（`0..7`；`6/7` 为大师模式，见 `upstream/runtime/coop_save.h` 注释）。
- **`slotN`（派单/任务里的“存档 N”）**：游戏内读档列表**从上往下第 N 行（1-based，按时间倒序）**，不是目录号。
  例：第一组 `slot2` = 列表第 2 行 = `dir 4`；`slot3` = 第 3 行 = `dir 3`（洞内看洞口）；`slot4` = 第 4 行 = `dir 2`（时光之神殿遗迹）。
  早期对话里用户口语曾把时光之神殿叫过 slot3，后按第十四期派单统一为 `slotN=列表第 N 行`；报告问题时最好同时写 `slotN + dir N + LastSaveTime`。

## 槽位规则（三套实存档 + 文献核对，2026-12-28）

- 普通模式：固定 **6 个可见存档 = 1 手动 + 5 自动**（zeldamods wiki：normal 6 = 1 manual + 5 autosaves；master 2 = 1+1）。
  游戏启动时会固定打开 `save_0/0..7` 的 `caption.sav`（日志 `IFileSystem cmd 8 save/save_0/{4..7}/caption.sav` 可证）。
- **手动/自动不由目录号决定，由 `caption.sav` 的 `IsSaveByAuto` 字段决定**（crc32 键：`1`=自动，`0`=手动）。
  实测三套原生存档（`plateau-1226`、`group2`、旧前端手机档 `cap-now`）里手动档都落在 **dir 1**；自动档落在
  **dir 0,2,3,4,5**，按 `0→2→3→4→5→0…` 轮转覆盖最早的一个（按 `LastSaveTime` 核对：group2 4→5→0→2→3；
  手机档 5→0→2→3→4；plateau-1226 0→2→3→4，dir5 尚未写到、为空）。
- 读档列表顺序：所有有效存档按 `LastSaveTime` **时间倒序**排列（手动档也按时间排，不是固定第 6 行；第一组手动最新→第 1 行，
  第二组手动最旧→最后一行）。新档未满 6 个时，列表尾部留空行。
- 时间字段 `LastSaveTime_Upper/Lower` 为 UTC（游戏内列表显示同一挂钟值）。工具：
  - `py -3.13 -B work\cli\save_research\dump_caption.py <save_0 dir>...`：原始字段。
  - `py -3.13 -B work\cli\save_research\save_history.py list <files/save 的本地副本>`：8 个目录槽 + `save_history` 归档一览；
    `export <files/save> <auto-NNNNN> <slot 0..7> <dst save_0>`：把归档快照导出回某个槽目录。
- 自动存档修改（开关 / 间隔 / 扩展历史槽）见 [../原版游戏逻辑修改记录.md](../原版游戏逻辑修改记录.md)；配置在
  `files/autosave.conf`（在 `files/save/` 外，`save_restore` 不会覆盖它），不改游戏本体。

## 新增一组存档时

1. 在 `work\saves\<组名>` 放镜像（或 `nx2m snap <组名>` 生成 PC 镜像 + 设备 `files/save-points/<组名>`）。
2. 复制 `第一组-plateau-1226.md` 的表格结构新建 `doc\存档记录\<组名>.md`，填 `save_history.py list` 的槽位/时间。
3. 在上面表格登记一行；进档读档列表/地名以四角度截图（hy4f 回单）为准补全。