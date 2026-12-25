# hy4flash 任务派单 · 第五期

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第五期结果回单.md`；证据放 `log\HY41F-evidence-20261225-<编号>-<代号>\`；文件名前缀一律 `HY41F-`。
> 前置：先读 `doc\实验记录.md` 的 **0105**（b125 已把 fan 两笔 draw 的状态全部 dump 解码，结论是输入状态自洽、不是退化点）和 `doc\pass与shader功能记录.md` §17/§18。
> 本轮测试基线：MLN 用当前 b125（`nx2m.ps1 run -Backend mln`），NVN 用 `-Backend nvn`；进游戏流程 run → `input "A:24"` → 3s → `input "A:10"` → 2s → `input "A:10"` → 等 ~45s 到 HUD 神庙洞内。

## 背景（主 agent 已做到哪）

- 0103：`fs 1ad85f81` 的 skipfs 单停 → fan 大幅收敛；独留它 → fan 复现。它在 HUD 帧只有 2 笔 draw：vs `0beaa31d`（ic=2016）与 vs `7324d87d`（ic=8850）。
- 0105（b125）：这两笔 draw 的 attr/stream/ib/权重/骨索引/cb3（V / P·V / P 三段）/cb6（111 根骨骼矩阵全同）全部解出来并投影 → 落在屏幕底部中间（Link），**顶点与矩阵数据是对的**（此前「投影成亚像素、被远裁」的算错已作废）。
- ⇒ 差异在 **FS 侧 / 管线状态 / 采样器 / varying**。需要你从真机侧把「fan 属于哪一笔 draw、哪个输出、哪段输入」拆开。

## 任务

### HY41F-5-1【P0】MLN：fan 属于两笔中的哪一笔？（单笔跳 draw）
- 用 `LARECOMP_MLN_DRAWLOG`（或 `LARECOMP_MLN_DLOGALL`）在 b125 HUD 帧找 `1ad85f81` 两笔的 draw 序号（同一 submit 内第几号）。
- 用 `LARECOMP_MLN_DRAWMIN/DRAWMAX`（或 passdbg 的等价手段）**分别只跳过 2016 那笔 / 只跳过 8850 那笔**，各截一张图（`HY41F-5-1-skip-2016.jpeg`、`HY41F-5-1-skip-8850.jpeg`），给 fan 是否消失的结论。
- 顺带记录：两笔在 MLN 里各自的 nvn 状态（blend / cull / depth test / MRT 数量）与 NVN 是否一致。

### HY41F-5-2【P0】MLN：fan 是 FS 的哪一段造成的？（GLSL 变体）
用 `LARECOMP_MLN_GLSLDBG` 对 `1ad85f81` 的 FS 做几个最小改动，每个改完进 HUD 截一张图（`HY41F-5-2-<n>-<名>.jpeg`）并写结论：
1. FS 输出改成常数（只写 c0=1,0,0,1）→ fan 还在不在？
2. 只写 c0 / 只写 c1 / 只写 c3（其它 target 不写）→ fan 出现在哪个 target？
3. 绕过法线贴图采样（c0/c1 直接写常数）→ 是否消失？
4. 绕过 v1/v2/v3 varying（直接用 a1/a2 或常数）→ 是否消失？
（变体语法/可用 mode 见 `doc\调试指南.md`；不确定时先发消息问主 agent 再跑。）

### HY41F-5-3【P1】NVN 对照：同一笔 draw 的 uniform / 采样器内容
- 在 NVN HUD 帧，对同样两笔 draw（vs 0beaa31d / 7324d87d + fs 1ad85f81）拿到：cb3（2336B）、cb6、cb7、cb1、Tint、以及 t0..t5 六张采样器各自绑的纹理（尺寸/格式/名称或 id）→ 与 MLN b125 的 dump（`log\_b125_df3_blocks.txt`：cb3 前 1024B、cb6 全量、uni 地址/尺寸清单）做逐项对照。
- NVN 侧现成入口：legacy `debug_draw`（需 `LARECOMP_DEBUG_FRAME`/`g_debug_frame`、`LARECOMP_DEBUG_TEXSTATE`、`LARECOMP_DEBUG_DATA`、`LARECOMP_DUMP_CBUF_FS`）。若现成打印拿不到 cb3/cb6，请写清缺什么，由主 agent 加探针；你先把能拿的（纹理绑定、MRT、blend、state）拿全。

### HY41F-5-4【P1】G-buffer 输出对照
- MLN 侧抓 HUD 帧 passdump（`passdbg_cli req_next/pull`），把 p22 的各个 colour target（G-buffer c0/c1/c3）图落盘；NVN 侧 `f13307` 的 p08 同 target 图也拉出来。
- 结论：fan 是在 G-buffer 输出里就已经出现（→ FS 写出问题），还是 G-buffer 正常、在后段 lighting/composite 才炸开（→ 后续 pass 问题）。

### HY41F-5-5【P2】dispatch 记录（低优先，只记录）
- MLN 每帧 14 次 dispatch（多为 1×1×1，一次 16×1×1），MLN `vk_dispatch` 是空操作。列出这些 dispatch 的 program handle/grid（`LARECOMP_PROBE=1` 的 `mln.dispatch` ev 行已有）与 NVN 侧同帧是否也有、数量是否一致；只写记录，不深挖。

## 交付
- 回单 `doc\HY41任务回单\HY41F-第五期结果回单.md`：每条任务写「做了什么 / 看到什么 / 结论 / 证据路径」。
- 证据目录 `log\HY41F-evidence-20261225-<编号>-<代号>\`。
- 全部测试结束用 `nx2m.ps1 stop` 停 app（**不要锁屏**）。
