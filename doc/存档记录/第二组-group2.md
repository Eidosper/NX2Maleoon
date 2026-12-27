# 第二组存档：group2（用户手打 6 槽，2026-12-27）

- 快照名：`group2`（设备 `files/save-points/group2`；`nx2m run -SavePoint group2`）
- PC 镜像：`work\saves\group2\save_0`（20 文件：`save_0/0..5` 各 3 文件 + `option.sav` + `tracker/trackblock00.sav`）；
  原件 `temp\save\save_0`（未改动，与镜像同源）。
- 来源：用户 2026-12-27 23:02 手打存档，点位与第一组略有不同；`hdc file send -b` 直传设备成 save-point `group2`（实验 0239 前一轮验证）。
- 槽位（`save_history.py list` 实读；时间为 UTC）：

| 列表行 `slotN`（按时间推算） | 目录 `dir` | 类型（`IsSaveByAuto`） | LastSaveTime (UTC) | CaptionPictSize | 进档点位/地名 |
|---|---|---|---|---|---|
| 第 1 行 | `3` | auto | 2026-12-25 00:20:32 | 6891 | 待 hy4f 第十五期回单记录 |
| 第 2 行 | `2` | auto | 2026-12-25 00:16:27 | 10076 | 待回单 |
| 第 3 行 | `0` | auto | 2026-12-25 00:13:46 | 9737 | 待回单 |
| 第 4 行 | `5` | auto | 2026-12-25 00:12:23 | 9268 | 待回单 |
| 第 5 行 | `4` | auto | 2026-12-23 16:32:18 | 9605 | 待回单 |
| 第 6 行 | `1` | manual | 2026-12-23 05:06:49 | 9937 | 待回单（手动档最旧→排最后；与第一组相反） |

- 说明：这是第一套见到的“6 槽全满”原生存档（5 自动 + 1 手动），也是“手动档不在列表固定位置、只按时间排序”的直接证据：
  `dir1` 手动档 `IsSaveByAuto=0`、时间最早（12/23 05:06），排在最后；`dir3` 自动档时间最新排第一。实际行序/地名以 hy4f
  第十五期进档截图为准，回单到了在此表补全。
- 待测项（hy4f 第十五期派单 `doc\HY41F任务派单\hy4flash任务派单-第十五期.md`）：6 槽 × 四角度（0/90/180/270）NVN/MLN
  对照，关注山雾、远坡阴影、苔蔓、水面、UI 横幅、6 点 loading，并记录残影。
- 本地验证工具：`py -3.13 -B work\cli\save_research\dump_caption.py work\saves\group2\save_0`；`save_history.py list work\saves\group2`。