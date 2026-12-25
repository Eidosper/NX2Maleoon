# pass 与 shader 功能记录

> 用 `tools\pass_debugger.py` / `tools\passdbg_cli.py`（见 `doc\调试指南.md` §5）对 MLN 与 NVN 两条后端
> 做 dump / skipfs / attctl 实验的台账：哪个 pass、哪个 shader（fs/vs key）在画什么。
> **pass 编号只是 index.txt 里的顺序号，会随帧漂移；认 shader 以 fs key 前 8 位为准。**
> 新增场景或新 shader 时在对应表追加一行，并写「依据」（证据文件名）。

## 0. 当前覆盖的场景

| 场景 | 后端 | 证据 index | pass 数 | draws | 截图/备注 |
|---|---|---|---|---|---|
| 标题页（弓手主视觉 + logo + 菜单） | NVN | `log\evidence-20261225-0007-mln-fix\nvn\d0\f1236_index.txt` | 58 | 94 | `vn\base_*.jpeg` |
| 标题页 | NVN（另一时刻） | `vn\d2\f1477_index.txt` / `evidence-20261225-0006-passdbg\nvn_pull\f1154_index.txt` | 58 | 92~94 | 与 f1236 同构 |
| 标题页 | MLN | `evidence-20261225-0006-passdbg\mln_live\f2142_index.txt`、`mln_pull2\f2187_index.txt` | 58 | 84 | 同名后缀，但缺 draw（见 §3） |
| 标题页 | MLN（异常时刻） | `evidence-20261225-0006-passdbg\f2087\index.txt` | 115 | 171 | 57-pass 序列重复两遍 + 末尾合成（帧 2087 时页面轮播/切换，见 §4） |

## 1. 标题页 pass 布局（以 NVN f1236 为准，58 passes / 94 draws）

分组理解：`p0` 一层 1280x720 底；`p1–p12` 一条 320x180 小分辨率后处理链（ser2/ser3 乒乓 → ser4）；
`p13–p25` 一条 120x75 链（ser6/ser7 乒乓 → ser8）；`p26` 1920x1080 主图层 ser9 合成；
`p27–p55` 五个菜单项各 6 个 pass（360x70 底、90x17 三连、180x35、ser9 上 3 draws）；`p56` ser9 主图层叠加；
`p57` 最终合成到 ser30（sRGB）。

| pass | 附件（c0） | draws（fs key） | 功能/角色 | 依据 |
|---|---|---|---|---|
| p0 | ser1 1280x720 RGBA8 | d4fa32da ×2 | 1280x720 底图铺底（**MLN 只有 1 个**） | diff |
| p1–p11 | ser2/ser3 320x180 乒乓 | 交替 b7025e45 / b7e3b40e / 5933cc72 各 1 | 320x180 小分辨率后处理链（模糊/降采样类），待逐个 skipfs 验证 | dump |
| p12 | ser4 320x180 | 90b79e85 | 小链最终 blit 到 ser4 | dump |
| p13 | ser5 480x300 | d4fa32da | 480x300 铺底 | dump |
| p14–p24 | ser6/ser7 120x75 乒乓 | 交替 b7025e45 / b7e3b40e / 5933cc72 | 120x75 小链，待验证 | dump |
| p25 | ser8 120x75 | 90b79e85 | 小链最终 blit 到 ser8 | dump |
| p26 | ser9 1920x1080 RGB10A2 | d4fa32da×4, 10e88719×5, d4fa32da | 主图层 ser9 合成：底色 + 主视觉贴图 + 叠层（**MLN 少开头的 1 个 d4fa32da：3+5+1=9**） | diff |
| p27, p33, p39, p45, p51 | ser10/14/18/22/26 360x70 | 28d0b545, d4fa32da（各 2） | 五个菜单项各自的 360x70 文本/底片（5 组 = 5 个菜单项） | dump |
| p28–p30, p34–36, …（每组 3 个） | ser11/12 等 90x17 | b7025e45, b7e3b40e, 5933cc72 | 每个菜单项字形的三连小 pass，待验证 | dump |
| p31, p37, p43, p49, p55 | ser13/17/21/25/29 180x35 | 90b79e85 | 180x35 blit（字形 → 菜单项） | dump |
| p32, p38, p44, p50 | ser9 1920x1080 | 10e88719, d4fa32da, 28d0b545（各 1） | 把一个菜单项画进 ser9 主图层（贴图 + 铺色 + 文字） | dump |
| p56 | ser9 1920x1080 | 10e88719, d4fa32da, 28d0b545, 6ab0603d×3, (d4fa32da, 10e88719)×4 | ser9 主图层上的整屏叠加（柔化 + 4 组淡入淡出层；**MLN 只有前 6 个 draw**） | diff、skip_*.jpeg |
| p57 | ser30 1920x1080 RGBA8 | 90b79e85 | 最终合成/输出到 present 纹理（**NVN 是 vk 43=sRGB 视图，MLN 是 vk 37=UNORM**） | diff |

## 2. shader（fs key）功能表 — 标题页

实测手段：在 **NVN**（画面正确）上写 `skipfs <key>` 后截图对比；证据目录 `log\evidence-20261225-0007-mln-fix\nvn\`。

| fs key | 搭配 vs key | 出现位置 | 功能（当前结论） | 依据 / 状态 |
|---|---|---|---|---|
| `d4fa32da` | `9e7b3357` | p0、p26、p27…p51、p56 | **纯色填充 quad**（blend 开，`blend 0x1`）：背景底色/渐变底/遮罩底。skipfs 后背景全黑、菜单文字保留 | 实测 `nvn_skip_d4fa32da.jpeg`；MLN 缺部分 draw |
| `10e88719` | `196ac533` | p26、p32/38/44/50、p56 | **带纹理全屏 quad**：key art 主视觉/叠加图层。skipfs 后过渡时刻画面立刻变清晰（弓手在褐色纹样底上） | 实测 `skip_10e88719.jpeg` |
| `28d0b545` | `5ce7454a` | p27…p51、p32…p50 | **菜单文字/字形绘制**。skipfs 后右侧五个菜单项文字全消失，仅剩选中光标小勾 | 实测 `skip_28d0b545.jpeg` |
| `6ab0603d` | `5ce7454a` | p56（连续 3 次） | **柔化/虚化叠加**（同 fs 3 连）。skipfs 后主视觉变成模糊双影 | 实测 `skip_6ab0603d.jpeg` |
| `90b79e85` | — | p12/p25/p31…p55、p57 | **合成/最终 blit**：小图放大 blit、最终 ser30 输出（p57 count 6） | dump；p57 MLN 视图格式错 |
| `b7025e45` | — | p1…p11、p14…p24、p28…等 | 小分辨率后处理链第 1 段，**待验证** | dump |
| `b7e3b40e` | — | 同上 | 小分辨率后处理链第 2 段，**待验证** | dump |
| `5933cc72` | — | 同上 | 小分辨率后处理链第 3 段，**待验证** | dump |

> 待办：对 `b7025e45 / b7e3b40e / 5933cc72 / 90b79e85` 也做 skipfs 截图确认；读档画面、菜单画面出现新 key 时补表。

## 3. 同一时刻 MLN vs NVN 的差异（标题页）

工具：`py -3.13 tools\passdbg_cli.py diff <nvn_index> <mln_index>`。
对比：NVN f1236（58 passes / 94 draws）vs MLN f2142（58 passes / 84 draws）：

| pass | NVN | MLN | 差 |
|---|---|---|---|
| p0 | d4fa32da ×2 | d4fa32da ×1 | **少 1 个 d4fa32da** |
| p26 | d4fa32da×4, 10e88719×5, d4fa32da（10） | d4fa32da×3, 10e88719×5, d4fa32da（9） | **少开头 1 个 d4fa32da** |
| p56 | 6 个基础 draw + (d4fa32da, 10e88719)×4（14） | 只有 6 个基础 draw | **少 4 对 = 8 个 draw** |
| p57 | ser30 … vk 43（sRGB 视图） | ser30 … vk 37（UNORM 视图） | **视图格式不一致** |
| 其余 54 个 pass | — | — | 附件/fs 序列一致 |

对应现象（用户报告）：①图片闪烁（淡入淡出失效）可能 = p56 少的 4 对 `d4fa32da,10e88719` 淡入淡出层；
②位移特效左右横跳 = 过渡动画相关（待验证是否与 UpdateUniform 或上述 draw 丢失同源）；③「开始游戏」等文字缺失 = 菜单项 p27–p55 链 + p32…p50 的文字合成，待查。

## 4. 其它待查线索

- MLN f2087：**115 passes**（57-pass 序列完整重复两次 + p114 合成 pass）；f2142/f2187 都是 58 passes → 状态相关的整段重复，不是系统性双提交，原因待查（与「闪烁/横跳」可能相关）。
- `vk_clear_texture`（`mln_vk.c`）目前是只 `g_missing++` 的桩；`mlnCmdUpdateUniform` 只记 src 指针、lowering 时才 memcpy（有重放缺陷风险）—— 两条都未改码验证。
- `g_missing` 约 20+/帧（标题页 present 行 miss≈38590 @帧1905），具体来源待拆。

## 5. 历史

- 2026-12-25 初版：标题页 58-pass 表、8 个 fs key、skipfs 实测 4 个、MLN/NVN diff 结果（实验 0006 / 0007）。

## 6. 文字 draw 内部机制（b104 起已修复，2026-12-25）

标题页/菜单文字由同一对 shader 绘制：**vs `5ce7454a`（code 3e284f000，vsc 3e284f600+196）+ fs `28d0b545`（code 3e284f700）**，
flags=2，draw = `n=6 idx it=1 inst=8/4/2 fv=0 fi=0 vb0=3e2853000/112/0 s0=28`（每实例 64B 记录来自 ssbo `3e325c100+200`）。

| 部件 | 事实（来自 0018 的 dfsk 全量 dump + 0007 的 GLSL） |
|---|---|
| 顶点缓冲 | vb0 4 顶点 stride 28：`(0,0,0,NaN,0,1,0) (1,0,…) (0,1,…) (1,1,…)` → a0.x/a0.y = 四角标志 0/1 |
| 索引 | ib U16 [0,2,3,3,1,0]（两个三角形） |
| 实例记录（64B，8 条） | w0..w3 = 矩形 (x0,y0,x1,y1)（如 16.15 23 −66.925 −15.5）；w4..w7 = uv 矩形；w8/w9 颜色（0xffffffff）；w10 = 0 或 −1（选色标志）；w11 = 位移量 3.13636；w12 = 0（当前偏移）|
| VS 取记录的方式 | **全局内存读（gmem 通路）**：`cb0[17][0..1]` 是 ssbo 64 位基址；`ga=addr−HEAP_BASE` → `gfind(ga)` 在 GMap 表(gmap[0..n])里二分 → 词下标 → `gfast_.w[fw+k]` 读记录（GFast = 本次 draw 的 ssbo 拷贝，4KB 前置余量）|
| VS 位置数学 | `x' = w0·a0.x + w2 + (w12 − r21·w11)`；`y' = w1·a0.y + w3`；乘 cb3 3×4 → clip → `z=(z+w)/2`；r21 = cb1[vtx]（行标志）；手算 vtx0..3 = (217.6,19.5)(233.7,19.5)(214.4,42.5)(230.6,42.5) px，与 NVN 字形位置吻合 |
| FS | `u=v1.x, v=v1.y, layer=v1.z`（noperspective：乘 gl_FragCoord.w·(1/w)）；`t=texture(t0,vec3(u,v,layer))`；swizzle sig=2111 → t.a = 图集 R 通道 = 覆盖度；`t.a<=0 → discard`；`v0[3]>0` 走主路径输出 (1,1,1,t.a)；`v0[3]<0` 走 case 400 反色 |
| 图集 | R8 2048x4096（层 1），sampler 12800294 |
| **曾经的 bug（b104 前）** | MLN 的 `MLN_GMAP_MAX=64` ≠ shader 的 `GMAP_MAX=32` → 表项数写在 gmap[64].x，shader 读 gmap[32].x = 0 → gfind 返回 0xFFFFFFFF → gmem 零缓冲 → 记录全 0 → 顶点全塌到一点 → 零覆盖（→ 0001 系列实验 0031）|

**结论（修好后）**：文字 draw 本身、FS、图集、swizzle 都是对的；文字缺失唯一的根因就是上面这一处常量不一致。

`LARECOMP_MLN_GLSLDBG` 调试通道（b99–b104 加，默认关闭）：`<stage>:<key8>:<mode>`，可用 mode：fs `magenta`/`mask`/`uv`；vs `fullscreen`/`posn`/`t3`/`t21`/`tg`/`m1`/`m2`/`m3`/`m4`/`m1mx`/`tc0`/`tgmap`/`tgmap1`（把某个量映射成屏幕位置来判定它是否为 0/正确）。用法见 `tools\glsldbg_probe.ps1` / `glsldbg_analyze.py`。

## 7. 更新（2026-12-25，b104 之后）

- §3 的"文字缺失 = 菜单项链待查"已解释：不是 pass 缺 draw，是文字 vs 读 gmem 记录读成 0（见 §6）。
- b104 实机标题页：菜单五条中文全部显示（`log\evidence-20261225-0031-mln-gmapfix-b104\screen.jpeg`）；p027 alpha 169→1111 px。
- 仍待查：图片闪烁（淡入淡出）、位移横跳（w11 位移量相关，可能与 p56 少 4 对 `d4fa32da,10e88719` 有关）、MLN 缩放拉伸。

## 8. 手工开关实测（2026-12-25，用户用 pass 调试工具逐 pass / 逐 shader 手工开关）

| 操作 | 现象（用户观察） | 结论 / 备注 |
|---|---|---|
| 关 p12 | 画面**动态停止**（停在当前帧不动） | p12 = 320x180 的 `90b79e85` blit（ser2/ser3 → ser4）；停它后下游读到的是旧内容 → 动态停 |
| 关 p1 | 背景图**雾气感上升** | p1 = 320x180 `b7025e45`：后处理链第 1 段，参与"雾/柔化" |
| 关 p2 | 背景变**清晰**（雾特效消失） | p2 = 320x180 `b7e3b40e`：雾特效 |
| 关 p3 | 画面**分辨率降低**感 | p3 = 320x180 `5933cc72`：后处理链第 3 段（细节/锐化） |
| 关 p13 | 右侧 **3/4 区域变黑**（遮罩） | p13 = 480x300 遮罩层（右侧 3/4 的 paper 底/遮罩） |
| 关 p26 的 `10e88719` | 图片**光晕消失** | `10e88719`（配 `196ac533`）= 遮罩/光晕层，确认（此前 0007 记作"带纹理全屏 quad"） |
| 关 p27 的 `28d0b545` | **继续游戏等文字消失** | `28d0b545` = 文字（与 §6 一致，已由 b104 修复其前级 gmap） |

**未找到**：逐个开关全部 shader/pass，都没有定位到「时不时出现一帧」的**条纹叠加**那一层；只有把 p12 关掉（画面动态停止）后条纹才消失 → 条纹与**动态帧/过渡**相关，不是某个常驻层的稳定输出。
**另**：整屏色彩比 NVN 正常游戏**偏低（低饱和）**，怀疑仍有一层画错。

**测量（2026-12-25，0052/0053）**：同一蓝衣 Link slide —
- NVN 参考截图 t17：meanS 0.251，meanV 0.444
- MLN 一般截图（"发灰"相）：meanS **0.123**，meanV 0.377（饱和度为 NVN 约一半 → 用户"色彩偏低"成立）
- MLN p057 dump（f14518）：meanS 0.275，meanV 0.54（**完全体**，饱和与 NVN 相当）
→ p057 pass 输出可以是正常的，而同一 slide 的截图多数时候发灰：差别在「淡入/遮罩层时序」或「p57 之后到屏幕的呈现路径」，下一步按同帧对齐比对。

## 9. 更新（2026-12-25，b107/b111 之后）

- b107：BC 纹理 CPU 解码（设备 `BC 0`），p26 的 512x512 BC4 漩涡底纹/8x8 掩码花屏根除 → p26 合成正常出图。
- b111：修 `nvnCommandBufferSetRenderTargets` 的 `views` 指针数组 ABI + RT 视图格式覆盖（sRGB twin view）→ p57 目标 vk43（NVN 一致），底色从深蓝近黑变棕米色 + 漩涡纹。
- 当前仍未定位：① 间歇性「条纹帧」；② 整体低饱和/发灰（见 §8 测量）。
