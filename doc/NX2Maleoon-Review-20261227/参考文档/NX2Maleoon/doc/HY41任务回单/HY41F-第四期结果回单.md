> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%AC%AC%E5%9B%9B%E6%9C%9F%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 第四期结果回单（MLN 侧，2026-12-25）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单-第四期.md`（S1 主任务 + S2 完成；S3 因 S1 已定位单个 key 按约定跳过）。
> 分工：本期后端 **MLN**（`-Backend mln`，b124 / patch 3000050）；只测 / 截图 / 统计 / 出参考结论，不改 C 代码、不重编、不装包。实验号 0103–0104。

## 0. 进度总览

| # | 任务 | 状态 | 结论落点 | 实验号 |
|---|---|---|---|---|
| S1 | MLN HUD 花屏「fan」的 skipfs 二分定位 | ■ | 本回单 §1 + `doc\pass与shader功能记录.md` §17 | 0103 |
| S2 | MLN b124 HUD passdump 复测 | ■ | 本回单 §2 | 0104 |
| S3（可选） | `LARECOMP_MLN_DRAWMIN/MAX` draw 序号区间二分 | —（跳过） | S1 已定位单个 key，按派单「S1 没定位到才做」跳过 | — |

## 1. S1 fan 的 skipfs 二分定位（实验 0103）—— 主因 `1ad85f81`

**结论先行**：`fs 1ad85f817de34f81`（p22 仅 2 draws）是右侧辐射棕黑条纹 fan 的**必要且主因 key**。
- 单停 `1ad85f81` → 大面积扇面消失，右侧岩壁、石头、地面全部恢复，仅右上残留细束（`HY41F-fan-single-1ad85f81.jpeg`）。
- 反向验证「停其余 40 个、独留 `1ad85f81`」→ **fan 完整复现**（`HY41F-fan-r09-except-1ad85f81.jpeg`）。
- 停全部 41 个小 draw key（含 `1ad85f81`）→ **fan 完全消失，画面与 NVN 基准一致**（`HY41F-fan-r02-bottom41.jpeg`）。

| 轮 | 停的 key 集合 | fan 状态 | 画面其它变化 | 证据 |
|---|---|---|---|---|
| base | 无（2 张基线） | 完整 fan（右侧棕黑/白条纹从洞口中部向右辐射） | 暗洞 + HUD 正常 | `HY41F-fan-base-0/1.jpeg` |
| r01 | 降序前 40（大 draw 组） | **仍在** | 洞壁消失，露出天空/海面/城堡 | `HY41F-fan-r01-top40.jpeg` |
| r02 | 降序后 41（小 draw 组） | **完全消失** | 洞窟/远山/右侧岩壁/石头/地面全对 | `HY41F-fan-r02-bottom41.jpeg` |
| r03 | 后 41 中前 20 | 变窄，仍有一束 | 洞窟主体正常 | `HY41F-fan-r03-first20.jpeg` |
| r04 | 后 41 中后 21 | 仍在（较宽） | 洞窟主体正常 | `HY41F-fan-r04-last21.jpeg` |
| r05 | 前 20 中前 10 | 仍在（完整） | 洞窟主体正常 | `HY41F-fan-r05-first10.jpeg` |
| r06 | 前 20 中后 10 | 明显变窄（右上残留） | 右侧岩壁/石头部分恢复 | `HY41F-fan-r06-last10.jpeg` |
| r07 | 后 10 中前 5（含 `1ad85f81`） | 变窄，右上细束 | 右侧岩壁/石头/地面恢复 | `HY41F-fan-r07-first5.jpeg` |
| r08 | 后 10 中后 5 | 仍在（较宽） | 洞窟主体正常 | `HY41F-fan-r08-last5.jpeg` |
| 单 key | **`1ad85f81`** | **大幅收敛** | 主体恢复 | `HY41F-fan-single-1ad85f81.jpeg`、`HY41F-fan-single5.png` |
| r09 | 后 41 除 `1ad85f81` 外的 40 个 | **完整复现** | 右侧岩壁被条纹覆盖 | `HY41F-fan-r09-except-1ad85f81.jpeg` |

**主因 key 的 draw 详情**（NVN `f13307` p08 与 MLN `f2413`/`f2313` p22 完全一致）：

| vs key | fs key | blend | colour mask（NVN / MLN） | count | vp / sc / tgt |
|---|---|---|---|---:|---|
| `0beaa31d5cfd4f1b` | `1ad85f817de34f81` | `0x0` | `0xf0f0ff` / `0xf0ff` | 2016 | `0,0,1600x900` / `0,0,1600x900` / `1600x900` |
| `7324d87d7d8443c2` | `1ad85f817de34f81` | `0x0` | `0xf0f0ff` / `0xf0ff` | 8850 | `0,0,1600x900` / `0,0,1600x900` / `1600x900` |

> colour mask 的 `0xf0f0ff` / `0xf0ff` 差异是全 pass 普遍存在的 dump 记法差异（如 `65060efc` 亦然），非该 key 独有。
> **给主 agent 的排查方向**：同一 fs 在 NVN 正常、在 MLN 产生 fan，且这两条 draw 的 `count` 很大（2016 / 8850）、全屏 1600x900、不混合但只写部分通道 → 优先查 `1ad85f817de34f81` 的 shader 翻译 / 管线 colourWriteMask / 描述符绑定 / 大 count draw 的 lowering 与索引重放。

## 2. S2 MLN b124 HUD passdump 复测（实验 0104）

| 指标 | 0089 `f2413`（b12x） | 0104 `f2313`（b124） | 变化 |
|---|---:|---:|---|
| passes / draws / fs keys | 132 / 4714 / 204 | **133 / 4716 / 206** | +1 pass / +2 draws / +2 fs（动态噪声） |
| 主几何 pass（p22） | 2804 draws / 81 fs | **2804 draws / 81 fs** | 无变化 |
| 64×64 带 depth 加载 pass（p7） | 302 draws / 17 fs | **302 draws / 17 fs**（top `4bff396a` 67、`5bea8871` 57、`8b46c30f` 47） | 仍在，无变化 |
| 阴影 p32/p33/p34 | 135 / 196 / 520 draws | 135 / 196 / 520 draws | 无变化 |
| 100x56 `0f2db3c5` / 1600x900 `50fc37ed` | 127d / 160d | 127d / 160d | 无变化 |

**结论**：b124（present 节拍对齐）**没有改变 MLN HUD 的 pass 结构**；加载 pass 与主几何缺失 404 draws 仍与 0089 一致，fan 不是 pass 数量差异而是具体 fs（`1ad85f81`）绘制路径问题。

## 3. 待复测（如实保留，未猜）

- `1ad85f81` 单停后残留的**右上细束**来源（次要 key 或 p07 加载 pass / p22 之外），需进一步剔除或对照 MLN 逐 pass PNG。
- `1ad85f81` 在 MLN 侧具体错在 shader 翻译、管线状态还是大 count draw 重放（本期不改码，交主 agent 定位）。
- S3 draw 序号区间二分未做（S1 已定位单个 key）。

## 4. 证据索引（`log\`，全部 `HY41F-` 前缀）

| 目录 | 内容 |
|---|---|
| `HY41F-evidence-20261225-0103-mln-fan-skipfs\` | 基线 2 张 + r01–r09 + 5 个单 key + `HY41F-fan-single5.png` + `HY41F-fan-log.txt` |
| `HY41F-evidence-20261225-0104-mln-hud-passdump\` | `f2313_index.txt`（133p / 4716d） |

收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`）。
