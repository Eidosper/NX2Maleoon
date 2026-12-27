> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 结果回单（NVN 基准侧，2026-12-25）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单.md`（T1–T8 全部完成）。
> 分工：hy4flash 只跑 log、做测试、出参考结论；不改 C 代码、不重编、不装包；全程 `-Backend nvn`。
> 归档约定（用户 2026-12-25 定，以后照此执行）：派单放 `doc\HY41F任务派单\`，结果单/回单放 `doc\HY41任务回单\`；共享台账与证据目录保持原位。

## 1. 进度总览

| # | 任务 | 状态 | 结论落点 | 实验号 |
|---|---|---|---|---|
| T1 | 回填实验记录 0070–0080 | ■ | `doc\实验记录.md` | 0070/0071/0072/0080 |
| T2 | 标题页 4 个未验证 fs 的 skipfs 实测 | ■ | `doc\pass与shader功能记录.md` §2 | 0081 |
| T3 | 读档界面 pass/fs 清点 + skipfs 实测 | ■ | `doc\pass与shader功能记录.md` §10 | 0082 |
| T4 | 加载页 / HUD / 暂停菜单 2D 清点 | ■ | `doc\pass与shader功能记录.md` §11–§13 | 0083 + 0088 补测 |
| T5 | 每层输出尺寸表 | ■ | `doc\HY41任务回单\HY41F-渲染层尺寸表-nvn.md` | 0084 |
| T6 | NVN 全流程基线截图包 | ■ | `log\HY41F-evidence-20261225-0085-nvn-baseline\` | 0085 |
| T7 | 标题页动画连拍 | ■ | `doc\实验记录.md` | 0086 |
| T8 | NVN 日志特征 + 各阶段耗时基线 | ■ | `doc\HY41任务回单\HY41F-NVN流程日志特征.md` | 0087 |

## 2. 给主 agent 的关键基准结论（修 MLN 用）

1. **标题页 4 个 fs**：`b7025e45` 雾/柔化起始级（参与淡入淡出相位）、`b7e3b40e` 主视觉雾/光晕扩散层（停后弓手主视觉消失）、`5933cc72` 细节/锐化级、`90b79e85` 小链 blit + p57 最终合成（停后画面冻结非黑屏）。
2. **读档界面** `f7160` 58 passes / 213 draws，相对标题页 `f1177` 95 draws 净增 **+118**（p56 +121、p0 −1、p26 −2）。4 个新 fs 全在 p56：`9b989759` 选中框高亮、`855eae4f` 空槽底框、`0f2cfdd5`/`c9463038` 辅助微层。b120 MLN `f4593` 已与 NVN 逐 draw 一致。
3. **暂停菜单 / HUD 共用规律**：`28d0b545` 所有菜单文字与说明、`d4fa32da` 压暗遮罩（mad=18.02）、`10e88719` 武器缩略图/图标、`058188a1` 3D 主画面输出（停后全黑仅留小地图）、`90b79e85` 最终 blit 冻结。
4. **重要反例（0088）**：加载 tips 页的「准星的操作」文字/米色顶栏/黑底/logo **不由** `28d0b545 / d4fa32da / 10e88719` 这组 draw 绘制（独立 skipfs 后全部保留，mad 0.47–0.80），不可套用暂停菜单结论；tips 2D 具体路径待复测。
5. **标题页动画节奏**：320x180/120x75 小链驱动的平滑淡入淡出 + 柔化过渡，单 slide 稳定约 100–120 帧、切换约 90–110 帧，**无左右位移横跳或瞬时闪烁**。
6. **工具/观测事实**：NVN **不落逐 pass `pNNN.png`**（`pullpng` 0/58，仅 MLN 有），尺寸表改用 index 的 c0 附件 + draw `vp/sc`；`status.stage='shader warm-up'` 全程不变，阶段判据看 `[vk] t=... frame ...` 的 draws/passes/compile（加载峰值 `compile 884`、fps 8–10、draws 73k–99k）。

## 3. 待复测（未猜，如实保留）

- 加载 tips 页 2D 文字/底色的具体 fs 路径（对 `f3522` 的 p82–p97 逐个 skipfs，或在 MLN 侧同帧对齐）。
- HUD 2D 新 key（`26825bdc / 7d1cb494 / bbada1e2 / b17711bd / c9463038 / 0f2cfdd5 / 9b989759 / 855eae4f`）与暂停菜单装饰 key（`7dec6d7d / b38c69ee / 95c8f6c3 / 690951bd / bbada1e2 / 02d13d37 / 9b989759 / c9463038`）的精细图形作用（停绘 mad 0.7–3.2，肉眼无稳定可辨变化）。
- `d11d87dfe` 在左上血心/耐力环区的精确图形（heart mad=9.5）。

## 4. 证据索引（`log\`，全部 `HY41F-` 前缀）

| 目录 | 内容 |
|---|---|
| `HY41F-evidence-20261225-0081-nvn-title-skipfs\` | 标题页 dump `f1177` + 4 个 fs 前后对照与连拍（32 文件） |
| `HY41F-evidence-20261225-0082-nvn-savelist\` | 读档界面 `f7160` + 4 个新 fs skipfs 与热区图（16 文件） |
| `HY41F-evidence-20261225-0083-nvn-2d-states\` | 加载 tips `f3522` / HUD `f13307` / 暂停 `f17672` + 各 skipfs 对照（79 文件） |
| `HY41F-evidence-20261225-0084-nvn-layer-size\` | `pullpng` 0/58 验证 + `f1136_index.txt` |
| `HY41F-evidence-20261225-0085-nvn-baseline\` | 7 张全流程基线截图 |
| `HY41F-evidence-20261225-0086-nvn-anim\` | 标题页 10 连拍 + 总览图 |
| `HY41F-evidence-20261225-0087-nvn-logflow\` | 全量 `botwrecomp.log` + 步骤耗时 |
| `HY41F-evidence-20261225-0088-nvn-loading-skipfs\` | 加载 tips 页独立 skipfs 4 张 + 对照图 |

一次性脚本：`log\HY41F-layer-size.py`。收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`）。
