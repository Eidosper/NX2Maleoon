> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%AC%AC%E4%BA%8C%E6%9C%9F%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 第二期结果回单（NVN 基准侧，2026-12-25）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单-第二期.md`（S1–S7 全部完成）。
> 分工：只测 / 拉日志 / 统计 / 出参考结论，不改 C 代码、不重编、不装包；全程 `-Backend nvn`；实验号 0094–0097。
> 归档约定：派单放 `doc\HY41F任务派单\`，结果单/回单放 `doc\HY41任务回单\`，共享台账与证据目录保持原位。

## 1. 进度总览

| # | 任务 | 状态 | 结论落点 | 实验号 |
|---|---|---|---|---|
| S1 | 游戏内 3D 段 pass 总览表 | ■ | `HY41F-3D场景pass统计-nvn.md` §1 + `pass与shader功能记录.md` §15 | 0094 |
| S2 | 3D 段 fs key 排行榜 + 归类 | ■ | `HY41F-3D场景pass统计-nvn.md` §2 | 0094 |
| S3 | 3D 段 Top fs skipfs 实测 | ■ | `pass与shader功能记录.md` §15 附 + 证据 | 0094 |
| S4 | 3D 段渲染目标 / 分辨率清单 | ■ | `HY41F-3D场景pass统计-nvn.md` §4 | 0094 |
| S5 | 地图页（`MINUS`）NVN 基线 | ■ | `pass与shader功能记录.md` §16 + 证据 | 0095 |
| S6 | NVN 帧率 / 动画节奏统计 | ■ | `HY41F-3D场景pass统计-nvn.md` §5 + 证据 | 0096 |
| S7 | 加载 tips 页 2D fs 路径复测 | ■ | `pass与shader功能记录.md` §11 末尾 | 0097 |

## 2. 给主 agent 的关键基准结论（修 3D 花屏 / 条纹用）

1. **3D 段结构**（`f13307`）：p00–p81 = **82 passes / 4744 draws / 190 fs key**；2D 尾段 p82–p96 = 15 passes / 77 draws / 14 fs；**两段 fs 零交集，190 个全是 3D 专属**。19 MRT pass、31 depth pass。分 7 阶段：G1 预处理 p00–07、G2 主几何 p08–11（3282d）、G3 阴影 p12–16（859d，p15 896x896 852d）、G4 小 RT 光照 p17–36、G5 半分辨率合成 p37–59、G6 模糊链 p60–73、G7 环境探针 mip + 输出 p74–81。
2. **3D Top fs skipfs（噪声基线 mad=2.76）**：13 个 draws≥100 的 key 里仅 4 个显著超噪声，全部集中在主几何 p08 与阴影 p15 —— `65060efc` 26.75/9.68×（洞窟内壁大块消失变露天）、`9f7e15ce` 13.24/4.79×（洞窟阴影消失、右下黑三角）、`3c36bf2a` 12.24/4.43×（洞壁出现矩形窗口透出户外）、`1f8a373b` 6.77/2.45×（左侧亮绿草丛、遮挡错乱）。**主 agent 修 3D 时优先对照这 4 个 fs 的几何/深度/着色路径**；其余 9 个（含 `9fa04516 / 0b135b39 / 769c4581 / 0f2db3c5 / 0f502061 / 477912f7 / 50fc37ed / e06c1d47 / 58287608`）停绘后 mad 与噪声相当，可能被后续 pass 覆盖或仅影响小物件。
3. **RT / 格式**：内部主渲染 **1600x900**（0.833x，p08/p10/p44 6–7 MRT + depth vk126）、半分辨率 **800x450**；阴影主体 **896x896 vk125**（**无 2048x2048 阴影**）。格式对照 `textures.c fmt_of` + `vulkan_core.h`：`0x29/vk97`=RGBA16F HDR、`0x5/vk76`=R16F、`0x2a/vk91`=RGBA16 UNORM、`0x3f/vk122`=B10G11R11_UFLOAT HDR、`vk125`=X8_D24_UNORM_PACK32、`vk126`=D32_SFLOAT。
4. **地图页（`MINUS`）**：`f7809` = **165 passes / 339 draws / 21 fs**；相对 HUD 新增 10 个 fs（86 draws），其中 6 个地图专属（`070708be / 30ecfb2a / 3911f651 / 3ba8b9d7 / 788c13ca / e91b1fb6`），p93 是地图主合成。`28d0b545` 停后「当前位置」「图鉴/地钉」与底部按键提示文字消失。
5. **帧率 / 锁 30fps 假设成立**：NVN 标题页与地图页稳态精确 **30.0 fps / 33.33 ms/frame**（每 2 s 恰好 60 帧，极均匀，无 60fps 上限）；游戏内 3D 因负载掉至 **26.0 fps / 38.40 ms/frame**（37.74–39.35 ms，均匀掉帧而非 pacing 抖动）。**建议 MLN 侧优先核对 `vk_pace_frame` / present 是否严格对齐 33.33 ms/frame**，这能解释按 30fps 设计的动画在 MLN 出现横纹/闪烁。
6. **S7 tips 页纠正**：改「提前写 `skipfs` 再 run」后证实 `28d0b545`（p86 1 draw）画「准星的操作」标题；0088 的「进入 tips 后才写控制文件」存在生效时机偏差。写 skipfs 复测务必提前写入。

## 3. 待复测（如实保留，未猜）

- 3D 段 draws<100 的 165 个 fs（合计 852 draws）及 9 个抽测无变化的 Top fs 的精确作用。
- 地图页新增的 `070708be / 30ecfb2a / 9b989759 / 95c8f6c3 / 3911f651 / 3ba8b9d7 / 788c13ca / e91b1fb6` 具体图形（mad 落在背景动画噪声内）。
- tips 页两行说明文字、`Next tips A`、zelda logo 具体由哪个 fs 绘制（仅确认标题为 `28d0b545`）。
- 地图页完整动画周期（12 张连拍约 20 s 内未见大幅切换）。

## 4. 证据索引（`log\`，全部 `HY41F-` 前缀）

| 目录 | 内容 |
|---|---|
| `HY41F-evidence-20261225-0094-nvn-3d-skipfs\` | 3D 基准图 + 噪声基线 + 13 组 `HY41F-3d-<key>-before/after.jpeg` + 拼图 |
| `HY41F-evidence-20261225-0095-nvn-map\` | 地图页基线 `f7809` + 5 组 `HY41F-map-<key>-before/after.jpeg` + 差分热区 |
| `HY41F-evidence-20261225-0096-nvn-fps\` | 标题/地图各 12 连拍 + frames 记录 + 全量日志 |
| `HY41F-evidence-20261225-0097-nvn-tips-fs\` | 3 个候选 key 提前写 skipfs 的 tips 页复测 + 拼图 |

一次性脚本：`log\HY41F-3d-stats.py`、`log\HY41F-3d-report.py`、`log\HY41F-fps-analyze.py`（结果 `log\HY41F-3d-stats-dump.txt`、`HY41F-fps-analyze.txt`）。
收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`）。
