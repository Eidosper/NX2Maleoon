# 第二组存档：group2（用户手打 6 槽，2026-12-27）

- 快照名：`group2`（设备 `files/save-points/group2`；`nx2m run -SavePoint group2`）
- PC 镜像：`work\saves\group2\save_0`（20 文件：`save_0/0..5` 各 3 文件 + `option.sav` + `tracker/trackblock00.sav`）；
  原件 `temp\save\save_0`（未改动，与镜像同源）。
- 来源：用户 2026-12-27 23:02 手打存档，点位与第一组略有不同；`hdc file send -b` 直传设备成 save-point `group2`（实验 0239 前一轮验证）。
- 槽位（`save_history.py list` 实读；时间为 UTC）：

| 列表行 `slotN` | 目录 `dir` | 类型（`IsSaveByAuto`） | LastSaveTime (UTC) | CaptionPictSize | 进档点位/地名（HY41F 第十五期回单 0241–0246 + 列表实截） |
|---|---|---|---|---|---|
| 第 1 行 | `3` | auto | 2026-12-25 00:20:32 | 6891 | 初始之塔（列表行）；高台石拱围栏 + 远山火山 |
| 第 2 行 | `2` | auto | 2026-12-25 00:16:27 | 10076 | 初始台地；灰石平地 + 绿丘 + 远山 |
| 第 3 行 | `0` | auto | 2026-12-25 00:13:46 | 9737 | 时光之神殿遗迹；高草坡 + 废墟石墙 |
| 第 4 行 | `5` | auto | 2026-12-25 00:12:23 | 9268 | 初始台地；松树林 + 岩壁 + 高草 |
| 第 5 行 | `4` | auto | 2026-12-23 16:32:18 | 9605 | 时光之神殿遗迹；岩石斜坡 + 草坡 + 远山 |
| 第 6 行 | `1` | manual | 2026-12-23 05:06:49 | 9937 | 时光之神殿遗迹；**水潭/溪流** + 岩壁 + 草坡（手动档最旧→排最后；第十五期回单文字误写“自动存档”，以 `caption.sav` `IsSaveByAuto=0` 与列表无“自动保存”标签为准） |

- 说明：这是第一套见到的“6 槽全满”原生存档（5 自动 + 1 手动），也是“手动档不在列表固定位置、只按时间排序”的直接证据：
  `dir1` 手动档 `IsSaveByAuto=0`、时间最早（12/23 05:06），排在最后；`dir3` 自动档时间最新排第一。（已按第十五期回单 0241–0246 与本轮 b277 列表/四角度截图标定，见上表。）
- 待测项（hy4f 第十五期派单 `doc\HY41F任务派单\hy4flash任务派单-第十五期.md`）：6 槽 × 四角度（0/90/180/270）NVN/MLN
  对照，关注山雾、远坡阴影、苔蔓、水面、UI 横幅、6 点 loading，并记录残影。
- 本地验证工具：`py -3.13 -B work\cli\save_research\dump_caption.py work\saves\group2\save_0`；`save_history.py list work\saves\group2`；点位行为核对工具链见 `work\cli\b277\{slotmap,capture_parity,saveparity}.py`。
- 点位行为核对（b277，2026-12-29，`doc\存档点位一致性-20261229.md`）：6 槽逐槽 `run -SavePoint group2` → 列表高亮第 1..6 行全部正确（`list_sN.jpg`，slot6 无“自动保存”标签）；四角度场景/朝向与 NVN 参考一致；设备快照与 `work\saves\group2` MD5 全同（20/20）。