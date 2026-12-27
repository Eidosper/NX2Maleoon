> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/HY41%E4%BB%BB%E5%8A%A1%E5%9B%9E%E5%8D%95/HY41F-%E7%AC%AC%E4%BA%94%E6%9C%9F%E7%BB%93%E6%9E%9C%E5%9B%9E%E5%8D%95.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# HY41F 第五期结果回单（MLN b125 + NVN 对照，2026-12-25）

> 对应派单：`doc\HY41F任务派单\hy4flash任务派单-第五期.md`（HY41F-5-1 ~ 5-5 全部执行）。
> 后端：MLN b125（`-Backend mln`）+ NVN 对照（`-Backend nvn`）；只测 / 截图 / 统计 / 出参考结论，不改 C 代码、不重编、不装包。
> 设备收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`）。

## 0. 进度总览

| 任务 | 优先级 | 状态 | 核心结论 | 证据目录 |
|---|---|---|---|---|
| HY41F-5-1 | P0 | ■ | **686（ic=2016）是 fan 大面积扇面唯一主因**；687（ic=8850）无贡献 | `…-0106-mln-5-1-drawidx\` |
| HY41F-5-2 | P0 | ■（部分） | 现有 GLSLDBG 仅 `magenta/mask/uv` 且只改 c0；c0 常数化后 fan 结构仍在 → 需主 agent 补 c1/c3 变体 | `…-0107-mln-5-2-glsl\` |
| HY41F-5-3 | P1 | ■ | NVN 两笔 MRT/纹理/采样器/cb3/cb5/cb6/cb7 全拿到；cb3 前 16B 与 MLN 逐位一致；MLN 缺 cb7 内容与纹理绑定清单 | `…-0108-nvn-5-3-uniform\` |
| HY41F-5-4 | P1 | ■ | **fan 在 p22 的 G-buffer c0 输出里就已存在**（非后段 lighting/composite） | `…-0109-mln-5-4-gbuf\` |
| HY41F-5-5 | P2 | ■ | MLN 每帧 dispatch=12（38 条 ev，1×1×1 为主）与 NVN 14–16/帧同量级；只记录 | `…-0106-mln-5-1-drawidx\` |

---

## HY41F-5-1【P0】fan 属于两笔中的哪一笔？

- **做了什么**：
  1. `LARECOMP_MLN_DLOGALL=4000-5000:3:5000` 抓 HUD submit 的逐 draw 日志，但 `g_la_buf` 160KB 硬上限只够打印前 ~451 笔，且配额被加载期 4133/4091/4160-draw submit 用完，未能直接打印第 686/687 笔。
  2. 离线从 `f2313_index.txt`（0104）逐 draw 序号定位：`1ad85f81` 两笔是连续 draw **#686**（vs `0beaa31d`，ic=2016，mask `0xf0ff`）与 **#687**（vs `7324d87d`，ic=8850，mask `0xf0ff`），均在 p22。
  3. 因 `LARECOMP_MLN_DRAWMIN/MAX` 仅支持「只画 [min,max)」闭区间，用**排除法**（保留后续合成，避免全黑）：`DRAWMIN=686`（含两笔）、`DRAWMIN=687`（跳过 686/2016）、`DRAWMIN=688`（两笔都跳）各跑一次截 HUD 图。
  - 备注：`DRAWMIN=686 DRAWMAX=688`（只画 2 笔）会跳过后续 G-buffer 合成/present，必然全黑，不能用于判 fan（当时截图 `HY41F-5-1-only-686-687.jpeg` 全黑属预期，非故障）。
- **看到什么**：
  - `DRAWMIN=686`（含两笔）：大面积黄噪点 + **完整 fan 扇面**（`HY41F-5-1-both.jpeg`）。
  - `DRAWMIN=687`（跳过 686/2016，留 687/8850）：**大面积 fan 消失**，只剩右上细束，洞窟/岩壁/石头/地面恢复（`HY41F-5-1-skip-2016.jpeg`）。
  - `DRAWMIN=688`（两笔都跳）：右上细束与 687 组几乎相同（`HY41F-5-1-skip-both.jpeg`）。
- **结论**：**686（vs `0beaa31d`，ic=2016）是大面积 fan 的唯一主因**；687（vs `7324d87d`，ic=8850）对 fan 无贡献；右上残留细束来自 1ad85f81 之外的 draw（待复测）。两笔状态在 NVN `f13307` p08 与 MLN `f2313` p22 一致：`blend 0x0`、MRT 6 target + depth 1、vp/sc 1600x900、colour mask NVN `0xf0f0ff` / MLN `0xf0ff`（全 pass 通用记法差异）；cull/depth test 在 DLOGALL 前 451 笔中取不到这两笔，待复测。
- **证据**：`log\HY41F-evidence-20261225-0106-mln-5-1-drawidx\`（`HY41F-5-1-both.jpeg`、`HY41F-5-1-skip-2016.jpeg`、`HY41F-5-1-skip-both.jpeg`、`HY41F-5-1-only-686-687.jpeg`、`HY41F-5-1-dlogall.log`、`HY41F-5-1-dlogall2.log`）；脚本 `log\HY41F-5-1-drawidx.py`、`HY41F-5-1-align.py`、`HY41F-5-1-map.py`。

## HY41F-5-2【P0】fan 是 FS 的哪一段造成的？

- **做了什么**：检查 `mln_shader.c glsl_dbg_patch()`（b99）与 `log\b125_glsl\1ad85f81_fs.glsl`，现有 fs mode 仅 `magenta / mask / uv`，三者都只改 `c0[0..3]`（GLSL 行 189–192），不改 `c1`（193–196）与 `c3`（197–200）；按可用语法跑 `LARECOMP_MLN_GLSLDBG=fs:1ad85f81:magenta` 与 `...:uv`。
- **看到什么**：
  - `magenta`（c0 常数 (1,0,0,1)）：**fan 结构仍在**（右下配色从棕黑变为黑底 + 黄绿条纹，扇面与左侧黄噪点均保留）。
  - `uv`（c0 = v1.x/y/z）：**fan 仍在**，形态与基线接近。
- **结论**：仅把 c0 输出常数化或换成 v1 varying 不能消除 fan → c0 不是 fan 的唯一来源，指向 `c1`(r4..r7) / `c3`(r8..r11) 写出或 MRT 管线状态。**派单要求的 4 个变体在当前 b125 无法实现**（不改 C 代码的红线），需主 agent 在 `glsl_dbg_patch()` 增加 mode，建议 patch 点基于 `1ad85f81_fs.glsl`：
  - `allconst`：c0/c1/c3 全写常数（行 189–200）
  - `onlyc0` / `onlyc1` / `onlyc3`：保留单一 target，其余写 0
  - `c1const` / `c3const`：分别常数化 `c1[0..3]=as_f(r4..r7)` / `c3[0..3]=as_f(r8..r11)`
  - `nonormal`：绕过 `texture(t0..t5, ...)`（行 74–96）
  - `novary`：绕过 `v1/v2/v3` 的 noperspective 换算（行 99–107）
- **证据**：`log\HY41F-evidence-20261225-0107-mln-5-2-glsl\`（`HY41F-5-2-1-magenta.jpeg`、`HY41F-5-2-4-uv.jpeg`）。

## HY41F-5-3【P1】NVN 对照：同两笔 draw 的 uniform / 采样器

- **做了什么**：NVN 设 `LARECOMP_DEBUG_FRAME=1800 LARECOMP_DEBUG_FRAMES=1 LARECOMP_DUMP_CBUF_FS=1ad85f817de34f81 LARECOMP_DEBUG_TEXSTATE=1 LARECOMP_DEBUG_DATA=2` 跑进 HUD（frame 1800，画面正常），拉全量日志抽 8 条 `[cbdump]` 与 2 笔 `[draw]` 全状态。
- **看到什么**（NVN frame 1800，两笔 draw 状态完全一致）：
  - `rt 6`：1600x900 f0x25 / f0x38 / f0x38 / f0x25 / f0x25 / f0x3f + `d0x34` depth；`vp 0 0 1600 900`；`blend 0`；`ds 010104`；`poly 0201`；`chmask 00f0f0ff`；`vs cb 0x68 fs cb 0x82`。
  - 6 张 FS 纹理绑定（两笔相同）：t0 `0x5e0d088d00 256x512 f0x4b lv10`、t1 `0x5e0d088b00 256x512 f0x49 lv10`、t2 `0x5e0d088e00 128x256 f0x49 lv9`、t3 `0x5e0d088700 256x512 f0x46 lv10`（sampler 334, **bias -1.000**）、t4 `0x5e0d088a00 256x512 f0x42 lv10`、t5 `0x5e0d088800 256x512 f0x49 lv10`；其余 sampler 292（bias 0，wrap 1 1，aniso 1.0）。
  - cbuf：`cb3 size 0x100`、`cb5 size 0x100`、`cb6 size 0x2a0`（第 1 笔）/ `0x14d0`（第 2 笔）、`cb7 size 0x270`（第 1 笔末 `1.15587`，第 2 笔末 `0.831911`）。
  - 与 MLN `_b125_df3_blocks.txt` 对照：**cb3 前 16B 逐位一致**（`0.779619, 0, 0.626254, -318.748` = hex `9f95473f 00000000 9051203f 5c5c9fc3`）；cb6 尺寸 672B/5328B 一致；cb7 size 624B(=0x270) 与 MLN `uni[1][4] (cb7) size=624` 一致。
- **结论**：NVN 侧能拿的 uniform/纹理/MRT 已拿全，cb3 关键数值与 MLN 一致；**仍缺 MLN 侧 cb7 内容 hex 与 FS t0..t5 纹理绑定清单**（现有 `_b125_df3_blocks.txt` 只有 cb3 前 1024B、cb6 全量与 uni 地址/尺寸清单），另 cb5 尺寸 NVN 256B vs MLN 624B 需主 agent 确认映射；请主 agent 补 dump 后逐值对照 cb7 与采样器。
- **证据**：`log\HY41F-evidence-20261225-0108-nvn-5-3-uniform\`（`HY41F-5-3-nvn-1800.log`、`HY41F-5-3-nvn.log`、`HY41F-5-3-nvn-hud.jpeg`）；抽取结果 `log\HY41F-5-3-nvn.txt`、脚本 `log\HY41F-5-3-nvn.py`。

## HY41F-5-4【P1】G-buffer 输出对照

- **做了什么**：MLN HUD 帧 `req_next` + `pull`（`f2200_index.txt` 134p/4702d，p22 2805d/81 fs 含 `1ad85f81`）+ `pullpng 22` 导出 `p022.png`（c0 1600x900 0x25/vk37），并做对比度拉伸。
- **看到什么**：`p022.png` 原图 mean=10.43 / max=96 / 94.5% 像素非零（视觉近黑）；拉伸图（`HY41F-5-4-p022-stretch.png`）清晰显示**右侧从洞口中部向右辐射的绿/黑条纹扇面 + Link 轮廓**，与屏幕上的 fan 形态一致。
- **结论**：**fan 在 p22 的 G-buffer c0 输出里就已经存在**，不是后段 lighting/composite 才炸开；根因锁定在 p22 主几何 pass 的 FS 写出或 MRT 管线状态。NVN 侧不落逐 pass PNG（第一/二期已证 `pullpng` 0/58），无法做 NVN 同 target PNG 逐像素对照，已用 5-3 的状态/纹理/cbuf 对照替代。另 `mln_pass_img_dump`（`mln_vk.c:2222`）仅导出 8-bit RGBA / A2B10G10R10，**c1/c3 的 HDR 格式（0x38/vk43、0x3f/vk122）不导出**，需主 agent 扩展才能看 c1/c3 图。
- **证据**：`log\HY41F-evidence-20261225-0109-mln-5-4-gbuf\`（`f2200_index.txt`、`p022.png`、`HY41F-5-4-p022-stretch.png`、`HY41F-5-4-hud-shot.jpeg`）。

## HY41F-5-5【P2】dispatch 记录

- **做了什么**：从 0106 日志 `LARECOMP_PROBE=1` 的 `[probe] ev mln.dispatch` 与 `stats` 行统计，与 0099 NVN 数据对照。
- **看到什么**：MLN HUD 38 条 ev（采样，格式 `a=program b=gx c=gy d=gz`），13 个不同 program handle，grid 以 `1×1×1` 为主，少量 `7×1×1 / 4×1×1 / 2×1×1`；`stats who=mln` 每帧 `dispatch=12 cmddispatch=12`。NVN 0099 HUD 每帧 14–16 dispatch（每 2 s 750–860 次），数量级一致。
- **结论**：双方 dispatch 数量同量级，MLN `vk_dispatch` 是空操作但 NVN `SKIP_CS=store` 同样跳过仍正常 → 非 fan 主因；仅记录，不深挖。
- **证据**：`log\HY41F-evidence-20261225-0106-mln-5-1-drawidx\HY41F-5-1-dlogall2.log`、`log\HY41F-5-1-drawidx.txt`。

## 待复测 / 需主 agent 支持

1. 补 `LARECOMP_MLN_GLSLDBG` 的 `allconst / onlyc0 / onlyc1 / onlyc3 / c1const / c3const / nonormal / novary` mode（5-2）。
2. 补 MLN 侧 cb7 内容 hex 与 FS t0..t5 纹理绑定清单、确认 cb5 尺寸映射（5-3）。
3. 扩展 `mln_pass_img_dump` 支持 HDR 格式以导出 c1/c3 的 G-buffer 图（5-4）。
4. 右上残留细束来源（DRAWMIN=687 与 688 均保留），以及 686 那笔 `1ad85f81` 输出在 c1/c3 的具体故障点。

## 证据索引（`log\`，全部 `HY41F-` 前缀）

| 目录 | 内容 |
|---|---|
| `HY41F-evidence-20261225-0106-mln-5-1-drawidx\` | DLOGALL 日志 + 686/687/688 排除法截图 + dispatch ev |
| `HY41F-evidence-20261225-0107-mln-5-2-glsl\` | `magenta` / `uv` 两个 GLSLDBG 截图 |
| `HY41F-evidence-20261225-0108-nvn-5-3-uniform\` | NVN frame 1800 cbdump / 纹理 / MRT 日志与截图 |
| `HY41F-evidence-20261225-0109-mln-5-4-gbuf\` | MLN p22 `f2200_index.txt` + `p022.png` + 拉伸图 |
