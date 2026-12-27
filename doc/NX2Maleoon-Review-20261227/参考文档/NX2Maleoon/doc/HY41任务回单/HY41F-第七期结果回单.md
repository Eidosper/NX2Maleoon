> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%AC%AC%E4%B8%83%E6%9C%9F%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 第七期结果回单（2026-12-26）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单-第七期.md`（HY41F-7-1 ~ 7-6）
> 基线：b133（patch 3000058）；NVN `-Backend nvn` 金样、MLN `-Backend mln` 复现；证据目录 `log\HY41F-evidence-20261226-<编号>-<代号>\`，文件名 `HY41F-` 前缀。
> 实验号：0122（7-1）、0123（7-2/7-4）、0124（7-5）、0125（7-6）。全程按 `doc\调试指南.md` §5 纪律：`skipfs` 热生效、单会话切换等 5 s 稳定，**调试过程中不退出 app**；仅在切换后端时 `stop`/`run`。收尾 `onlyfs ""`、`skipfs ""`、`attctl ""`、`stop`（`app=dead`），未锁屏。

## 进度

| 条目 | 状态 | 一句话结论 |
|---|---|---|
| 7-1【P0】onlyfs 生效性验证 | ■ | **NVN 与 MLN 均不生效**（详见下方阻断结论，需主 agent b134 修） |
| 7-2【P0】NVN (vs,fs) 全量清单 | ■ | 204 个 fs / 4821 draws；S_geom 105、S_fx 86、S_2d 14；`1ad85f81` 属 **S_geom（p08 G-buffer 物体着色）**，非光照 pass |
| 7-3【P0】NVN 金样① onlyfs | — | 因 7-1 证伪跳过（不硬凑） |
| 7-4【P0】NVN 金样② 停特效类 | ■ | 最小可读集合 = 停 63 键（g4+fx_g5b+fx_blur+S_2d），保留 g5a 光照合成；`fx_g5a` 一停 3D 全黑 |
| 7-5【P0】MLN 同参数复现 + 逐 pair A/B | ■ | **基线即不一致**（mad 84.60 / 92.98% >20）；停 `S_fx_light` 62 键后两侧收敛到 mad 5.24 |
| 7-6【P1】处理链逐个加回 | ■ | 定位到 G5 合成链 `fx_g5a`（35 键）为首个不一致组；其 `0f68c27d`、`966dae9a` 两笔全屏 draw 影响最大 |

---

## ⚠ 7-1 阻断结论（立刻告知主 agent）

**NVN 上 `onlyfs 1ad85f81` 同样不生效**，与 0120 的 MLN 现象一致：

- NVN HUD 洞内基线 `HY41F-7-1-nvn-before.jpeg` → `onlyfs 1ad85f81`（等 5 s）`HY41F-7-1-nvn-only.jpeg` → `onlyfs ""`（等 5 s）`HY41F-7-1-nvn-restored.jpeg`。
- 三张逐像素差（窗口区 crop 290,265–2838,1735）：`only vs before` mad=2.19、`frac>20`=1.59%（仅 fan 动态噪声）；`restored vs before` mad=2.83、2.07% —— 完整场景、fan 与 HUD 全在，**画面完全不变**。
- 已核对 `tools\passdbg_cli.py`（正确写 `<base>/onlyfs`）与 `overlay\runtime\nvn\vulkan\passdbg.c`（`pd_reload_lists` 读 onlyfs、`passdbg_skip_fs` keep-list 判断）逻辑，实现与调用无误；请主 agent 在 b134 插桩定位（如 NVN `exec.c` 的 `draw_` 是否调用 `passdbg_skip_fs`、MLN 侧 base 路径是否一致）。
- 因此 **7-3（依赖 onlyfs）跳过并说明**；7-4/7-5/7-6 改用 `skipfs` 反选/分组继续做。

证据：`log\HY41F-evidence-20261226-0122-nvn-onlyfs\`（`HY41F-7-1-nvn-{before,only,restored}.jpeg`、`HY41F-7-1-nvn-compare.png`）。

---

## HY41F-7-2【P0】NVN HUD (vs,fs) 全量清单 + 功能分类（实验 0123）

- **做了什么**：离线解析 `log\HY41F-evidence-20261225-0083-nvn-2d-states\f13307_index.txt`（97 passes / 4821 draws / **204 个 fs key**；派单写 212 为粗算，以实际 index 为准），结合前六期实测结论按 pass 阶段归类。脚本 `log\HY41F-7-2-pairs.py`，全表 `log\HY41F-7-2-pairs.txt`。
- **归类统计**：
  - `S_geom`（p08/p10 主几何 MRT6/7 + p12–p16 阴影 depth-only）：**105 keys / 4139 draws**（其中 p08/p10 主几何 93 keys 3432d、p12–p16 阴影 11 keys 707d，另 3 keys 跨组）。
  - `S_fx`（p00–07 预处理、p17–36 小RT光照/体积/探针、p37–59 半分辨率合成/延迟光照、p60–73 模糊链、p74–81 探针 mip/输出）：**84 keys / 602 draws**（互斥细分：`S_fx_light` p17–59 = 62 keys/535d、`S_fx_blur` p00–07+p60–81 = 22 keys/67d）。
  - `S_2d`（p82–p96 HUD 文字/图标/小地图）：**14 keys / 77 draws**。
  - 未知（跨几何/特效组，draws 极少）：3 keys / 7 draws（`2be2b4c6`、`12830618`、`c93c9179`）。
- **明确回答 `1ad85f81` 归属**：**S_geom —— 写 G-buffer 的物体着色（林克皮肤/身体），不是往屏幕上出图的「光照」pass**。依据：
  1. 在 `f13307` 中仅出现于 **p08**（1600x900 六附件 MRT6 + depth vk126），两笔 draw：vs `0beaa31d` ic=2016、vs `7324d87d` ic=8850，`blend 0x0`、`cm 0xf0f0ff`；
  2. 0109 的 MLN p022 c0 G-buffer 输出里 fan 已存在（平色扇面）；
  3. 0113 的 NVN cb6 672B 14 骨每帧剧烈变化 → 扇面形态由该 draw 的顶点/骨骼数据决定；
  4. 0120 与本轮 7-5/7-6 证实：停 `1ad85f81` 仅收敛 fan 为细束，不能消除黄绿噪点；而停整个 G5 光照合成链可使 MLN 与 NVN 大幅收敛。→ 用户「fan 像光照」的直觉在**观感**上成立，但链路根因是 **G5 光照/合成链处理 686 的 G-buffer 数据时放大/误读**，而非 686 本身是光照 pass。
- **三个集合的建议 skipfs 列表**（8 位前缀；skipfs 上限 64，S_geom 与 S_fx 均需拆两批，以下为第一批，完整两批见 `log\HY41F-7-2-pairs.txt`）：

| 集合 | keys / draws | 建议 skipfs（≤64） |
|---|---|---|
| S_geom 批1 | 64 / — | `9f7e15ce,1f8a373b,65060efc,9fa04516,0b135b39,769c4581,0f502061,477912f7,e06c1d47,3c36bf2a,58287608,2292aa78,63a206f1,70b4b629,5ed52f95,d76d67d0,40a886c4,ea9dd61d,6a087382,c275cf2a,56094424,eb4c26eb,fd051fb1,8d31e303,51dac6ea,a92aca77,ecdd46b6,cd4b5975,60f90627,3604f1a6,5f131055,7c615c12,edf53542,20ae8fcb,76d62e68,2bc18a84,b356096b,f5b9cb4d,f984e489,80c9a5f7,6e214a01,d62e0f28,28b4661d,26de54d8,9c07ea3c,30571617,cb313035,d6a71504,479fe685,dc29d116,93c43cfe,2bcf76cb,1fec62aa,24f79f0f,fb806e57,4f7f070e,f47d5bb5,ff9aa22e,390389ef,f8c41dd8,9d7eb31a,ae053097,fe01a131,72d279c0` |
| S_fx 批1（p17–59 优先） | 62 / 535 | `0f2db3c5,50fc37ed,775680b6,ca618dd1,652cca1c,3bced7d3,89bd8cdf,6de943d2,8223c936,2be2b4c6,74206931,94e57830,1d3dcff7,a00006e7,826d21a2,966dae9a,f607b5ab,a8fbe986,e86e64e9,be21f3bb,6a61a413,503c7ec6,93be9efe,8222f280,cb54ea34,89af3b41,4995c8d1,aaed7dc1,f446db07,83398146,003bf0cb,ec9c39a5,0d9a9bac,8d989710,2781f18f,ddb4fe89,a8fe71a6,613320aa,f7731492,7e0a29a9,bffcab35,464526fa,0f68c27d,3e0b11fb,b19c72f0,717498cd,c233c599,88504546,8c62ea01,740e3008,4e8c2884,6d5cdfdc,b481157a,1517a78e,e1079104,513a7bc2,5b0d2fcc,556d06cb,c3133c49,0f8f1af2,ff81794d,62d8f276` |
| S_2d | 14 / 77 | `d4fa32da,10e88719,7d1cb494,90b79e85,bbada1e2,26825bdc,c9463038,5933cc72,6ab0603d,b17711bd,b7e3b40e,b7025e45,d1d87dfe,058188a1` |
| 建议 onlyfs（白名单，待 b134 修好后用） | 物体几何最小集 | S_geom_main 93 + S_geom_shadow 11 + `S_fx_light.g5a` 35（p37–p55 必要光照合成），分两批 ≤64 |

### 7-2 附表：NVN HUD 全量 fs key → (vs,fs) 表（204 行）

| fs key | 配哪些 vs | draw 数 | pass 号范围 | 归类 | 依据 |
|---|---|---:|---|---|---|
| `9f7e15ce` | 710f375d×137,e028f9f3×66,d186fb5a×64,5fda2070×64,6cab3e50×46,ebb6f905×32,54ff535f×16,0a6cda1f×11,a14dada0×8,c20f603f×4,ae903a17×3,a1019880×2 | 453 | p15 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `1f8a373b` | 0760a736×345,b9a1f7c1×47,58f45e13×6,a0c13308×1 | 399 | p08–p15 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `65060efc` | 0f9526f0×206,4ce178e2×73,27488ca6×73,3697ec06×5,bb8076f8×1 | 358 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `9fa04516` | cccaad32×247 | 247 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `0b135b39` | f2abf223×234,8d3c0f7b×2,c4f7525e×1 | 237 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `769c4581` | cefc6ffe×161,8b8456fa×36,2b47c396×36 | 233 | p15 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `0f2db3c5` | 8a1b9cfb×222 | 222 | p20–p23 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `0f502061` | e76433f0×218 | 218 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `477912f7` | 83893369×199 | 199 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `50fc37ed` | b89407e7×128,e8ca075c×16,5c2a6f72×16 | 160 | p44 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `e06c1d47` | 7111ace8×47,a5feaeba×29,69569efd×23,c02306a9×22,c4e6126e×7,f653fe6a×3,1b4088f2×1 | 132 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `3c36bf2a` | f2abf223×59,c4f7525e×39,8d3c0f7b×21 | 119 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `58287608` | d03727cb×100 | 100 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `2292aa78` | 9dbc440c×96 | 96 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `63a206f1` | ab153a38×74,8b88fd31×20 | 94 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `70b4b629` | 910004a4×50,db2a4829×16,011e9a09×16 | 82 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `5ed52f95` | 609153f7×77 | 77 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `d76d67d0` | d03727cb×68 | 68 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `40a886c4` | d03727cb×65 | 65 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `ea9dd61d` | f2abf223×58,8d3c0f7b×6 | 64 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `6a087382` | 038e8d9e×58 | 58 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `c275cf2a` | c4f7525e×48,68d4afd3×7 | 55 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `56094424` | 0f9526f0×54 | 54 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `eb4c26eb` | b905dae9×52 | 52 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `fd051fb1` | bbb37fac×50 | 50 | p10 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `8d31e303` | f2abf223×38 | 38 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `51dac6ea` | 874a4af1×36 | 36 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `a92aca77` | d03727cb×31 | 31 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `d4fa32da` | 9e7b3357×31 | 31 | p84–p95 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `cd4b5975` | 46f56f2e×30 | 30 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `ecdd46b6` | 711fa06d×30 | 30 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `3604f1a6` | 63d532ed×27 | 27 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `60f90627` | aaa9bd87×27 | 27 | p10 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `5f131055` | 4750422b×26 | 26 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `7c615c12` | f2abf223×25 | 25 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `775680b6` | 8e0adc49×14,cdc54bd5×9 | 23 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `ca618dd1` | a1c96361×22 | 22 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `edf53542` | 4337994a×22 | 22 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `10e88719` | 196ac533×21 | 21 | p91–p95 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `20ae8fcb` | 4337994a×19 | 19 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `76d62e68` | b8a92763×19 | 19 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `2bc18a84` | c9021f68×18 | 18 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `b356096b` | 2c003e4a×9,98b1f037×9 | 18 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `652cca1c` | df46ace7×17 | 17 | p27 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `f5b9cb4d` | 12133bfb×17 | 17 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `3bced7d3` | faf12149×16 | 16 | p48 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `f984e489` | d6c02680×16 | 16 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `80c9a5f7` | 739b9081×15 | 15 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `6e214a01` | b8a92763×14 | 14 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `28b4661d` | 4337994a×13 | 13 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `d62e0f28` | d03727cb×13 | 13 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `a9128e7f` | 2399b2a9×12 | 12 | p03–p05 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `26de54d8` | 0fa73da0×5,a0c13308×4,8af5c977×1,0760a736×1 | 11 | p15 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `30571617` | 7ecf3d59×11 | 11 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `9c07ea3c` | d03727cb×11 | 11 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `479fe685` | 0f9526f0×9 | 9 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `a4484bb9` | be1f6c97×7,0e88db09×2 | 9 | p72 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `cb313035` | b8a92763×9 | 9 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `d6a71504` | 0f9526f0×8,bb8076f8×1 | 9 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `dc29d116` | 41f5c296×8,90dfe9b0×1 | 9 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `fdfa1d1c` | 6852470d×8 | 8 | p07 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `93c43cfe` | 9209c5b5×6,4337994a×1 | 7 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `1fec62aa` | d03727cb×6 | 6 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `2bcf76cb` | 12133bfb×6 | 6 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `46ad8bda` | 7e43bf31×6 | 6 | p75–p80 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `89bd8cdf` | e273a0ee×5,309ccfec×1 | 6 | p29–p34 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `24f79f0f` | 1409da1c×5 | 5 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `7d1cb494` | 0c7137df×5 | 5 | p91–p95 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `90b79e85` | 33067840×3,36187c66×1,8add2a35×1 | 5 | p86–p96 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `11eb9273` | e273a0ee×4 | 4 | p62–p68 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `17bf3bff` | 5e47cfd7×4 | 4 | p64–p70 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `22f8bdc9` | 6fd85137×4 | 4 | p01 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `4f7f070e` | 4337994a×4 | 4 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `6de943d2` | 48067892×3,e3755f89×1 | 4 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `76d0ca92` | 5e9a3262×4 | 4 | p63–p69 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `8223c936` | 01dcd7fb×4 | 4 | p48 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `bbada1e2` | 8d1c616c×4 | 4 | p91 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `f47d5bb5` | b25cb2ba×4 | 4 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `fb806e57` | ba59e0d6×3,0beaa31d×1 | 4 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `ff9aa22e` | 348796e9×4 | 4 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `2be2b4c6` | e8caa026×1,18a24f63×1,96dce16e×1 | 3 | p12–p52 | 未知(跨类) | 跨几何/特效组：S_fx 2+S_geom 1 |
| `390389ef` | f2abf223×3 | 3 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `72d279c0` | ba59e0d6×2,8f413222×1 | 3 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `74206931` | 36187c66×3 | 3 | p17 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `9d7eb31a` | c0a0418e×1,93704614×1,d1a6084b×1 | 3 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `ae053097` | b25cb2ba×3 | 3 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `c602d85d` | e273a0ee×3 | 3 | p70 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `f8c41dd8` | e894cf34×1,0beaa31d×1,8f413222×1 | 3 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `fe01a131` | 0f9526f0×2,bb8076f8×1 | 3 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `12830618` | 5a29c2e0×2 | 2 | p09–p45 | 未知(跨类) | 跨几何/特效组：unknown 1+S_fx 1 |
| `1ad85f81` | 0beaa31d×1,7324d87d×1 | 2 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `1d3dcff7` | 06494b61×2 | 2 | p22–p25 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `26825bdc` | 745ae272×2 | 2 | p83 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `275dc687` | f3a5c30f×2 | 2 | p15 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `59bd3cfd` | b8a92763×2 | 2 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `826d21a2` | 760eb9cb×2 | 2 | p59 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `84b01e19` | 38719fde×2 | 2 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `94e57830` | 6488f278×2 | 2 | p21–p24 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `a00006e7` | e273a0ee×2 | 2 | p18–p19 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `af04e183` | 68a3fa64×2 | 2 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `c93c9179` | 5a29c2e0×2 | 2 | p13–p46 | 未知(跨类) | 跨几何/特效组：S_geom 1+S_fx 1 |
| `c9463038` | 0c7137df×2 | 2 | p91 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `cdcdd945` | 033e5a61×2 | 2 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `e7e2a621` | 8c9c05f9×2 | 2 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `003bf0cb` | ae85fc6d×1 | 1 | p54 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `02d58e39` | 42b572fc×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `03a88d65` | 5630e27c×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `058188a1` | c0fd18c6×1 | 1 | p82 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `0ba56df8` | aae345d5×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `0d9a9bac` | 1ed9d8d8×1 | 1 | p43 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `0f68c27d` | 5e6d22fd×1 | 1 | p43 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `0f8f1af2` | 809ddd94×1 | 1 | p42 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `134b2ad2` | e273a0ee×1 | 1 | p60 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `140f279b` | 487d8644×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `1517a78e` | e0dbd5fa×1 | 1 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `1af009ca` | 0f9526f0×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `1bf66d02` | b8a92763×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `211d31f5` | 5e3fe835×1 | 1 | p11 | unknown | 跨几何/特效组：unknown 1 |
| `2781f18f` | c29b6b2e×1 | 1 | p36 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `2a77d31a` | 1acf1987×1 | 1 | p16 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `2bae8504` | e894cf34×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `343a0448` | 071f5c5e×1 | 1 | p00 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `3543fb38` | 0f9526f0×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `388ac749` | 12133bfb×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `389c139e` | dda62768×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `3e0b11fb` | 13d528b7×1 | 1 | p47 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `3fe42f99` | c482f21f×1 | 1 | p06 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `464526fa` | d6d5c91b×1 | 1 | p59 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `4995c8d1` | 0939f017×1 | 1 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `4e8c2884` | 91b40634×1 | 1 | p59 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `503c7ec6` | e273a0ee×1 | 1 | p26 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `513a7bc2` | acc611c3×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `5445e444` | c27654db×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `556d06cb` | e0dbd5fa×1 | 1 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `55f1ba40` | f2abf223×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `5933cc72` | 09535762×1 | 1 | p89 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `5b0d2fcc` | 346d92ed×1 | 1 | p43 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `613320aa` | dd62acac×1 | 1 | p55 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `61e6a9bf` | 8c9c05f9×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `62d8f276` | e65e7b8e×1 | 1 | p53 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `69c0a04e` | 29f6c04f×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `6a61a413` | 663e6413×1 | 1 | p51 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `6ab0603d` | 5ce7454a×1 | 1 | p85 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `6b2c95ce` | 258827b3×1 | 1 | p71 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `6cb8919f` | a8b17d76×1 | 1 | p01 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `6d5cdfdc` | 3ad6ba90×1 | 1 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `6e5c0c0e` | 1acf1987×1 | 1 | p16 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `713a8d1b` | 5a29c2e0×1 | 1 | p14 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `717498cd` | e273a0ee×1 | 1 | p35 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `71afb07d` | e3f476d5×1 | 1 | p15 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `740e3008` | e089d33a×1 | 1 | p38 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `7e0a29a9` | c29b6b2e×1 | 1 | p28 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `7ee196c3` | 38719fde×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `8222f280` | b7a4dde8×1 | 1 | p41 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `83398146` | 8ac3ea4a×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `8482d27d` | 5c1b5247×1 | 1 | p74 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `87956ce5` | 5630e27c×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `88504546` | acc611c3×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `89af3b41` | 7436cde8×1 | 1 | p50 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `8bda266a` | be1f6c97×1 | 1 | p72 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `8c42c9bc` | 52605818×1 | 1 | p16 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `8c62ea01` | eb9ae9bd×1 | 1 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `8d989710` | 70a56fed×1 | 1 | p56 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `93be9efe` | acc611c3×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `966dae9a` | acc611c3×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `97439d9d` | 0f9526f0×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `97f9bd63` | e76433f0×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `9d9a00f3` | c29b6b2e×1 | 1 | p73 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `9fa83457` | ffa923e0×1 | 1 | p72 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `a5574c52` | 475ae2c0×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `a77a444c` | e273a0ee×1 | 1 | p02 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `a8fbe986` | 8ac3ea4a×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `a8fe71a6` | f022203e×1 | 1 | p37 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `a929e75a` | e273a0ee×1 | 1 | p81 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `a9d55e44` | f65d0f66×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `aaed7dc1` | b5d3130f×1 | 1 | p47 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `adf7acdf` | e273a0ee×1 | 1 | p61 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `b00ed895` | e894cf34×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `b17711bd` | 0c7137df×1 | 1 | p95 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `b19c72f0` | 9a9a28c4×1 | 1 | p40 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `b481157a` | 1ed9d8d8×1 | 1 | p43 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `b7025e45` | ec422921×1 | 1 | p87 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `b7e3b40e` | e6df949f×1 | 1 | p88 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `bc2a2a27` | cd8cb575×1 | 1 | p16 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `be21f3bb` | 0c467979×1 | 1 | p37 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `bffcab35` | e65e7b8e×1 | 1 | p53 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `c233c599` | 08604106×1 | 1 | p57 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `c3133c49` | 1400f150×1 | 1 | p59 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `ca4b5989` | 0f9526f0×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `cb54ea34` | 809ddd94×1 | 1 | p39 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `d14b1a2b` | 8c9c05f9×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `d1d87dfe` | 9da8dc94×1 | 1 | p95 | S_2d | 2D 尾段 p82–p96（文字/图标/UI） |
| `dbdf95be` | 071f5c5e×1 | 1 | p01 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `ddb4fe89` | a1c8afaf×1 | 1 | p50 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `defbf88b` | 5630e27c×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `e1079104` | acc611c3×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `e86e64e9` | 8f45171c×1 | 1 | p49 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `ec9c39a5` | acc611c3×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `ecb84ca0` | 66838940×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `edc633f6` | 38fc9740×1 | 1 | p08 | S_geom | 主几何 MRT6/7 (p08/p10) 或阴影 depth-only (p12–p16) 写入 |
| `f446db07` | ab7649db×1 | 1 | p58 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `f607b5ab` | 228f9985×1 | 1 | p52 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `f7731492` | 191096cc×1 | 1 | p59 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |
| `ff81794d` | 4398274e×1 | 1 | p47 | S_fx | 小RT光照/半分辨率合成/模糊/探针/输出 (p00–07,p17–81) |

---

## HY41F-7-3【P0】NVN 金样①（跳过）

- **做了什么 / 看到什么**：因 7-1 证实 NVN `onlyfs` 同样不生效，按派单「若 NVN onlyfs 无效：跳过并说明，不要硬凑」，本条未执行。
- **结论**：等待 b134 修复 onlyfs 后再补 `HY41F-7-3-nvn-only-1ad85f81.jpeg`。

## HY41F-7-4【P0】NVN 金样②：停掉特效类 shader 的最小可读画面（实验 0123）

- **做了什么**：NVN HUD 洞内单会话，按 7-2 互斥分组逐组 `skipfs`（每组 ≤64、等 5 s 截图、组间 `skipfs ""` 清空）；再细分 `S_fx_light` 为 g4/g5a/g5b。
- **看到什么**（窗口区 crop 290,265–2838,1735；`HY41F-7-4-groups-compare.png`、`HY41F-7-4-fx-subgroups.png`）：

| 停绘组 | keys | NVN mean | mad vs base | frac>20 | 肉眼现象 |
|---|---:|---:|---:|---:|---|
| base | 0 | 38.2 | — | — | 正常洞窟 + 林克 + HUD |
| `a-fxlight`（S_fx_light 全组） | 62 | 7.8 | 31.13 | 83.66% | **3D 几乎全黑**，只剩洞口树/山剪影 + 林克橙红火光 + HUD 2D → 承担最终光照/合成输出 |
| `b-fxblur`（S_fx_blur） | 22 | 37.8 | 3.11 | 2.64% | 与 base 几乎一致 → 预处理/模糊链/探针输出对稳态画面影响很小 |
| `c-shadow`（S_geom_shadow） | 11 | 59.0 | 30.20 | 45.37% | **上半屏灰白噪点云纹**（阴影 depth-only 停后延迟光照采样未初始化阴影贴图），下半屏正常 → depth 依赖坑 |
| `d-2d`（S_2d） | 14 | 40.4 | 4.18 | 4.39% | HUD 文字/图标/小地图消失，3D 不变 |
| `fx_g4`（p17–36 小RT光照） | 11 | 40.2 | 4.46 | 3.60% | 几乎不变 |
| `fx_g5a`（p37–55 合成前置） | 35 | 17.9 | 21.29 | 50.23% | **洞窟全黑，仅剩洞口天空/树剪影与林克火光** → 主要光照合成组 |
| `fx_g5b`（p56–59 HDR 合成输出） | 16 | 34.6 | 6.11 | 10.02% | 场景仍完整可读，仅轻微亮度/林克姿态差 |

- **NVN 金样②（最小正确绘制）**：`MIN = skipfs(fx_g4 ∪ fx_g5b ∪ S_fx_blur ∪ S_2d)` = **63 键**（`HY41F-7-5-min-skipfs.csv`），保留 `S_geom_main + S_geom_shadow + fx_g5a`（必要光照合成）。NVN 实拍 `HY41F-7-5-nvn-min.jpeg`：洞窟、草地、远山、林克均完整可读，无 HUD 2D/模糊/HDR 后处理，与 NVN base mad=4.04（2.96% >20，仅 2D 与轻微噪声）。
- **结论**：在 `onlyfs` 不可用的前提下，用 63 键 `skipfs` 得到「物体几何 + 必要光照合成」的 NVN 最小可读金样；`S_fx_light` 整组停绘会全黑，`fx_g5a` 是承担主要光照输出的组。
- **证据路径**：`log\HY41F-evidence-20261226-0123-nvn-7-4-fxgroups\`（`HY41F-7-4-*.csv`、`HY41F-7-4-{base,a-fxlight,b-fxblur,c-shadow,d-2d,fx_g4,fx_g5a,fx_g5b}.jpeg`、`HY41F-7-4-groups-compare.png`、`HY41F-7-4-fx-subgroups.png`、`HY41F-7-5-min-skipfs.csv`、`HY41F-7-5-nvn-min.jpeg`）。

## HY41F-7-5【P0】MLN 同参数复现 + 逐 pair A/B（实验 0124）

- **做了什么**：MLN b133 进 HUD 洞内，先拍基线，再用同一 63 键 `MIN` 集合停绘拍 `HY41F-7-5-mln-min.jpeg`，与 NVN 金样逐像素 diff；随后在 `MIN` 上加停 `1ad85f81`（64 键）做 A/B，并把 `MIN` 的 4 个组成组在 MLN 上分别单独停绘。
- **看到什么**：
  - **最小集合即不一致**：NVN min mean=39.0 vs MLN min mean=106.6，**mad=85.04、92.98% 像素 >20**；差区为全屏黄绿噪点 + 右侧大扇面 fan（3×3 分块 >20 占比 85.5%–100%），肉眼为满屏黄绿杂点与棕黑宽扇。
  - `MIN + 1ad85f81` 仅令 fan 略收窄（mad 17.72），**黄绿噪点仍在** → 单停 1ad85f81 已不足以解释本轮 MLN 差异。
  - MLN 4 个组成组分别单独停绘的 mean 均 ≈105–107、与 NVN 对应组 diff 均 ≈84 → 单独停任一组均不能消除差异。
  - **对照实验的关键结果**：MLN 停 **整组 `S_fx_light`（62 键）** 时 mean=8.8、与 NVN `a-fxlight` 的 mean=7.8 **mad 仅 5.24、frac>20=8.34%** → 两侧高度收敛！说明差异由 `S_fx_light`（p17–p59 光照/合成链）引入，而非 S_geom 或 S_fx_blur/S_2d。
  - 另注：MLN 基线在两次独立 run 间不稳定 —— 0124 这轮为「满屏黄绿噪点 + 大 fan」（mean 106.5，稳态持续 >60 s 不收敛），0125 下一轮为「黑洞壁 + 大 fan」（mean 46.5，与 0120 同族）→ **间歇性黄噪点是 b133 的额外不稳定现象**，需单列给主 agent。
- **结论**：**第一个不一致的组 = `S_fx_light`（p17–p59 小RT光照/半分辨率合成/延迟光照，62 键）**；停掉它后 NVN/MLN 达到 mad=5.24 的一致基准。`1ad85f81` 仍是 p08 的 fan 几何源，但 MLN 的满屏黄噪点/大 fan 放大来自 G5 光照合成链对它的处理。
- **证据路径**：`log\HY41F-evidence-20261226-0124-mln-7-5-ab\`（`HY41F-7-5-min-skipfs.csv`、`HY41F-7-5-min-plus-1ad85f81.csv`、`HY41F-7-5-mln-{base,min,min-plus1ad,base-skip1ad,base-skip1ad-t2,late,only-*}.jpeg`、`HY41F-7-5-nvn-mln-diff.png`、`HY41F-7-5-mln-group-ab.png`、`HY41F-7-5-mln-skip1ad-check.png`）。

## HY41F-7-6【P1】处理链 shader 逐个加回（实验 0125）

- **做了什么**：在 7-5 已定位 `S_fx_light` 的基础上，对其中三个互斥子组在 MLN 上分别停绘（`fx_g4` 11、`fx_g5a` 35、`fx_g5b` 16），再对 `fx_g5a` 二分（18/17 → 9/9 → 单 key ×9），逐张与 NVN 金样对照。
- **看到什么**：
  | MLN 停绘组 | keys | MLN mean | 现象 |
  |---|---:|---:|---|
  | `fx_g4` | 11 | 106.9 | 黄噪点/大 fan 不消 |
  | `fx_g5b` | 16 | 106.5 | 黄噪点/大 fan 不消 |
  | **`fx_g5a`（p37–55）** | 35 | **9.1** | **黄噪点 + 大 fan 全部消失**，与 NVN `fx_g5a`（17.9）mad 降至 14.52 |
  | `fx_g5a-halfA`（按 draws 降序隔位 18 键） | 18 | **8.9** | fan 完全消失，收敛为洞口剪影（与 NVN `fx_g5a` 同形态） |
  | `fx_g5a-halfB` | 17 | 26.2 | fan 仍在 |
  | `halfA-A1`（前 9） | 9 | 42.5 | fan 仍在 |
  | `halfA-A2`（后 9） | 9 | 23.9 | fan 明显变暗/收窄，残黑棕细束 |
  | A2 单 key ×9 | 1 | 26.5–46.9 | `0f68c27d`（26.5, mad 21.67）与 `966dae9a`（29.3, mad 20.83）影响最大，单停即令亮棕大扇面显著变暗；其余 7 键 mean 39–47 影响很小 |
- **两个最大影响 key 的 NVN draw 详情**（`f13307_index.txt`）：
  - `fs 0f68c27d`：**p43**，`vs 5e6d22fd`，n=3，`blend 0x0`，`cm 0xfffff`，vp `0,0,800x450`（800x450 6-MRT 合成组）
  - `fs 966dae9a`：**p52**，`vs acc611c3`，n=3，`blend 0x1`，`cm 0xf`，vp `0,0,1600x900`（1600x900 0x3f/vk122 全屏输出）
- **结论**：处理链中**第一个引入 NVN/MLN 不一致的组是 `fx_g5a`（p37–p55 半分辨率合成前置，35 键）**，其中 `0f68c27d` 与 `966dae9a` 两笔全屏合成 draw 为最高嫌疑；配合 0113 的 cb6 14 骨差异与 0106 的 draw #686，建议主 agent 沿「686 G-buffer → p43/p52 合成」链路核对 MLN 的 RT 绑定/blend/纹理采样。
- **证据路径**：`log\HY41F-evidence-20261226-0125-mln-7-6-g5a\`（`HY41F-7-6-fx_g5a-{halfA,halfB}.csv`、`HY41F-7-6-halfA{1,2}.csv`、`HY41F-7-6-mln-{base,g5a-halfA,g5a-halfB,A1,A2}.jpeg`、`HY41F-7-6-single-<k>.jpeg`×9、`HY41F-7-6-g5a-bisect.png`、`HY41F-7-6-A1A2.png`、`HY41F-7-6-single9.png`）。

---

## 交主 agent / 待复测

1. **b134 修复 `onlyfs`**：NVN/MLN 两侧均不生效（7-1），修好后补 7-3 的 `onlyfs 1ad85f81` 金样，并可用白名单做更干净的逐 pair A/B。
2. **核查 G5 合成链**：`fx_g5a`（p37–p55）是首个不一致组，重点 `0f68c27d`（p43 800x450 6-MRT，n=3）与 `966dae9a`（p52 1600x900，n=3）；停掉它们可令 MLN 从 mad=85 收敛到mad≈14–5。
3. **解释 b133 MLN 基线间歇性黄绿噪点**：0124 稳态满屏黄噪点（mean 106.5，>60 s 不收敛）vs 0125/0120 黑洞壁+大 fan（mean 46.5），同补丁同流程却不一致。
4. `1ad85f81` 属 S_geom（p08 G-buffer 物体着色），不是光照 pass；结合 0113 的 cb6 骨骼每帧变化，继续核对 686 的顶点/骨骼数据与 G5 合成读取的一致性。
