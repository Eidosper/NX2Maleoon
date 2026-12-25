# hy4flash 任务派单 · 第九期（v2）：新位置遗留定点 —— 树杈 `fb806e57`、正面脸 `a9d55e44` + 新 key 效果补录 + 逐层对比

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第九期结果回单.md`；证据放 `log\HY41F-evidence-20261226-<编号>-<代号>\`；文件名一律 `HY41F-` 前缀。
> 前置：读 `doc\HY41任务回单\HY41F-第八期结果回单.md`、`doc\pass与shader功能记录.md` **§24（新增：用户手测的 pass / 林克 fs 表）**、`doc\实验记录.md` 0133–0134、`doc\成功经验.md` S-023。
> 基线：设备当前 **b147（patch 3000072）**，**存档已换到新位置**（洞外：阳光/草地/树/石山；林克背着树杈武器）。
> **v2 相对初版**：用户 2026-12-26 早上自己开着 NVN 会话把新位置的 pass 和主几何 pass 里 11 个林克 fs 都逐个关了（表已落 §24.1/§24.2）。所以初版的「新场景 (vs,fs) 全量清单 / 新 key 逐 key 效果」降级为 9-3【P2 补缺】；新增两个 P0 定点：**9-1 树杈**、**9-2 正面脸**；9-4 逐层对比保留。
> 纪律照旧：`onlyfs` 不可用，只用 `skipfs`（≤64 键）；调试中不退出 app（除切后端）；收尾 `skipfs ""` → `nx2m.ps1 stop`，**绝不锁屏**。**不要改 C 代码**。

## 0. 已知输入（用户手测，NVN，新位置，2026-12-26）

- 用户的 pass 号 = NVN dump **f2200**（134 passes / 4702 draws；本地 `work\cli\p-index-now\f2200_index.txt`）。**pass 数逐帧漂移**（另一帧 f10736 只有 119 passes，主几何 = p32）——回单里写清「帧号 + pass 号 + fs key 前 8 位」，认 shader 以 **fs key** 为准。
- pass 效果要点：p7 天空 / **p22 主几何（2805 draws，含林克全部）** / p32 树影+小灌木 / p35 石头阴影 / p58 物体表面光照（石头树 林克）/ p64 除天空外全黑遮罩 / p85、p86 光照柔光 / p93 林克躯干亮度 / p117 全屏黑只剩 HUD / p119、p121、p127、p132 HUD（全表 §24.1）。
- **p22 里林克/随身件 fs**：`1ad85f81` 躯干+胳膊、`03a88d65` 耳朵、**`a9d55e44` 脸**、`f8c41dd8` 跨带、`87956ce5` 腰布、`cdcdd945` 眼睛、`b00ed895` 石板亮灯、`72d279c0` 后腰装饰、`2bae8504` 希卡石板、`9d7eb31a` 头发、`defbf88b` 短裤；**`fb806e57` = 树杈（武器）**（f10736 5 笔：ba59e0d6×4 n=396/1584×3 + 0beaa31d×1 n=768；f2200 4 笔：1584×3+768）；`af04e183`（68a3fa64×2，144+576）看不出来，可能当前没装备。
- **GLSL 现成资料（注意别搞混）**：`log\HY41F-evidence-20261226-0131-nvn-glsl\nvn-glsl\<key>_fs.glsl` 里 **8-hex 名的是 b147 之前的旧 MLN dump（不是 NVN）**；NVN 的 dump 在该目录里是 ≥9-hex 地址名，要按大小/内容找（见 `log\HY41F-8-2-glsl.py`）。主 agent 已把 **b147 的 MLN dump** 12 个拉到 `work\cli\p-index-now\mln-glsl\`（fb806e57_fs / a9d55e44_fs / f65d0f66_vs / ba59e0d6_vs / 0beaa31d_vs / 68a3fa64_vs / af04e183_fs / 1ad85f81_fs / 7324d87d_vs / cdcdd945_fs / defbf88b_fs / 87956ce5_fs）。离线对比（实验 0135）：b147 只把 `f65d0f66_vs`（脸 VS）和 `7324d87d_vs`（躯干 VS）变成 structured，`fb806e57_fs` / `a9d55e44_fs` 主体一字未改（只多 helper 定义）。需要重 dump 用 `LARECOMP_MLN_SAVE_GLSL=1`。

## 两条注意

- b147 加载慢（上次 ~77 s 仍黑屏、~105 s 才出画面）：`shot` 前先 `nx2m.ps1 status` 看 frames，黑屏就等 15 s 重拍；确认进 HUD 可看 index 的 p22 里有没有 `1ad85f81`。
- 画面可能随游戏内时间/光照变化：每次 `shot` 前等 3–5 s，同组对比图尽量连拍。

---

## HY41F-9-1【P0】树杈 `fb806e57`：MLN(b147) 上断在哪一步

背景：用户确认 b147 后林克躯干/胳膊/头发/短裤/腿全对，但**树杈（武器）还没画**；NVN 上它就是 `fb806e57`。

1. **NVN 对照**：默认视角 `skipfs fb806e57` → 等 4 s → `shot` → `skipfs ""`。给树杈所在区域的紧裁框（坐标）+ before/after 紧裁对图（用户已口述它是树杈，补图作证）。
2. **MLN b147 dlog**：`nx2m.ps1 run -Backend mln -EnvExtra "LARECOMP_MLN_DLOGALL=1800-3200:2:4000"`（主几何提交 draw 数 ~2081–2805 落在此区间；第 2 个参数=最多记几次提交；可选 `LARECOMP_MLN_DLOGVK=<vk8>` 按 vs key 过滤）按标准流程到 HUD → `nx2m.ps1 log <file>` → grep `fk=fb806e57`：
   - **有**：把含 `fk=fb806e57` 的行全贴出来（应有 4–5 行，含 `vk=`、`n=`、`cb6=` 等）；
   - **没有**：贴 `dll` 行里 `fk=` 的去重计数，确认 `dllall draws=` 是 ~2000+ 的主几何提交；并查日志有没有 `fb806e57` 的编译/翻译报错。
3. **MLN GLSL**：b147 的 dump 已在 `work\cli\p-index-now\mln-glsl\fb806e57_fs.glsl`（可不再跑 `LARECOMP_MLN_SAVE_GLSL=1`；要重 dump 就把它和 `LARECOMP_MLN_DLOGALL=1800-3200:2:4000 LARECOMP_MLN_SAVE_GLSL=1` 合并）→ 与拉回的本轮 dump 比一下字节数（应同为 8378B），不一致把差异贴出来。
   - 已做过的离线结论（实验 0135）：b147 前后 `fb806e57_fs` 主体没变；`ba59e0d6_vs`/`0beaa31d_vs` 也没变。所以「树杈没画」不是 b147 翻译形态变化造成的。
4. **若 dlog 有、GLSL 也编过**：对比该 draw 两侧的 blend / colour mask / count（NVN 从 index.txt 取，MLN 从 dlog 的 `be=` `wm=` 取）是否一致。
5. 回单结论：「断在哪一步」= ① draw 没发 ② shader 没编过 ③ 编过但输出空/被剔 ④ 画了但看不到（深度/blend/cb 错）。

## HY41F-9-2【P0】正面脸 `a9d55e44`：MLN 上差在哪、坏在哪一层

背景：用户「转过去看林克的正面还不正常，脸的 shader 估计是之前没弄」；NVN 上 `a9d55e44` = 脸（vs f65d0f66, n=3696, 1 draw）。

1. **转到正面**：用 `nx2m.ps1 input` 转镜头/走位，让林克正面朝镜头（小步多次试，拍图确认）。
2. 同角度 **NVN** 与 **MLN(b147)** 各 `shot`；给林克头部紧裁框坐标 + 两张紧裁对图；描述差在哪（全黑 / 没纹理 / 错色 / 错位 / 透明…）。
3. 该帧两边 `req_next` + `pull` 拿 index：确认 a9d55e44（f65d0f66, 3696）在 MLN dlog 里有（`LARECOMP_MLN_DLOGALL=1800-3200:2:4000`，grep `fk=a9d55e44`）。
4. MLN GLSL：b147 的 dump 已在 `work\cli\p-index-now\mln-glsl\`（`a9d55e44_fs.glsl` 11788B、`f65d0f66_vs.glsl` 58869B；要重 dump 用 `LARECOMP_MLN_SAVE_GLSL=1`）。**注意：`f65d0f66_vs`（脸用的 VS）正是 b147 从 switch 状态机改成 structured 的两个 VS 之一**（另一个 `7324d87d_vs`=躯干，已正常；`a9d55e44_fs` 本身没变）→ 如果脸在 G-buffer 层就错，优先怀疑这个 VS 的 structured 翻译。
5. **层定位**：MLN 用 `passdbg_cli.py req_next` + `pullpng` 拿该帧主几何 pass 的 per-pass PNG（`passdump/f<N>/p<id>.png`，pass id 看该帧 index），看 G-buffer 层脸这块是否已不对；NVN 侧用 skipfs 隔离或整图紧裁对照。结论写：**G-buffer 层就错** 还是 **后面 p58 光照/合成层才错**。

## HY41F-9-3【P2】新位置 vs 7-2 旧表的「新增 fs key」+ 逐 key 效果（补缺，低优先）

- `req_next` → `pull` 拿新位置 index（NVN），与 `log\HY41F-7-2-pairs.txt`（204 fs key）对照：列新增 fs key 表（vs、draw 数、pass 号、n 分布）。
- 对新增 key 里**不是** p22 林克那 11 个的，在 NVN 上 `skipfs`（≤64 键/批）记效果，有可见变化的做紧裁对比图；无变化也照写。用户已做 pass 级表（§24.1），不用重复。

## HY41F-9-4【P1】实体逐层对比（pass 层 + draw 层）

- **(a) pass 层**：MLN per-pass PNG（`req_next` + `pullpng` / `passdump/f<N>/p<id>.png`）逐层 vs NVN（skipfs 隔离法），找「第一个不一致的层」。
- **(b) draw 层**：同帧取 p22（主几何）的实体 draw，比两侧的 vs/fs key、n、属性、cb 是否一致（NVN index.txt vs MLN dlog `dll` 行）。
- 回单给「层 → NVN vs MLN 一致/不一致」表 + 第一个不一致点判断。

## HY41F-9-5【P2】`af04e183`（vs 68a3fa64×2, 144+576）是什么

用户当前看不出效果（怀疑没装备）。若换装备/切视角能触发再说，否则记「当前场景不可见」。

---

## 交付

- 回单 `doc\HY41任务回单\HY41F-第九期结果回单.md`：9-1（dlog / GLSL / 结论）、9-2（紧裁图 / 层定位）、9-3/9-4/9-5（做了的）。
- 证据目录 `log\HY41F-evidence-20261226-<编号>-<代号>\`（`HY41F-` 前缀）。
- 收尾：`skipfs ""` → `nx2m.ps1 stop`（**不锁屏**）。
- 9-1 / 9-2 任一有结论就先回中间结论。