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
| `90b79e85` | — | p12/p25/p31…p55、p57 | **合成/最终 blit**：小图放大 blit、最终 ser30 输出（p57 count 6）。NVN skipfs 后画面**完全冻结在停绘瞬间那一帧**（非黑屏，hold 三张 mad=0.77；恢复后继续轮播 mad=38.12）→ 所有 blit 与 p57 最终合成被停，不再产生新帧 | 实测 `HY41F-90b79e85-hold0..2/free0.jpeg`、`HY41F-T2-hold-compare.png`；dump；p57 MLN 视图格式错 |
| `b7025e45` | — | p1、p14、p28/p34/p40/p46/p52（NVN 共 7 draw） | 小分辨率后处理链第 1 段：雾/柔化起始级，参与淡入淡出过渡相位。NVN skipfs 后画面锁在过渡中间态（发光圆环+纹样），hold 三张 mad≈4.3，而恢复后立刻发生大幅过渡 mad=24.8；用户手关 p1 亦见「雾气感上升」 | 实测 `HY41F-b7025e45-hold0..2/free0.jpeg`、`HY41F-T2-compare.png`；dump；§8 |
| `b7e3b40e` | — | p2/p4/p6/p8/p10、p15/p17/p19/p21/p23 等（NVN 共 15 draw） | 小分辨率后处理链第 2 段：**主视觉的雾/光晕扩散层**。NVN skipfs 后弓手主视觉整体消失，只剩深蓝漩涡底纹 + 塞尔达 logo + 右侧菜单文字；恢复后主视觉/下一 slide 回来；与 §8 关 p2「背景变清晰、雾特效消失」一致 | 实测 `HY41F-b7e3b40e-before/after/restored.jpeg`、`HY41F-T2-b7e3b40e-compare.png`；dump |
| `5933cc72` | — | p3/p5/p7/p9/p11、p16/p18/p20/p22/p24 等（NVN 共 15 draw） | 小分辨率后处理链第 3 段：**细节/锐化级**。NVN skipfs 后仍显示林克立崖 slide 的动态，帧间变化幅度与正常相近（hold mad≈7.3 vs free≈6.2），画面略柔、细节锐度略降；与 §8 关 p3「分辨率降低感」一致 | 实测 `HY41F-5933cc72-hold0..2/free0.jpeg`、`HY41F-T2-hold-compare.png`；dump；§8 |

> 已补测：上述 4 个 key 已在 NVN 标题页完成 skipfs 截图实测（实验 0081，证据 `log\HY41F-evidence-20261225-0081-nvn-title-skipfs\`）。注意 `skipfs` 按前缀全局停，同一 fs 出现在多个 pass 会一起停；读档画面、菜单画面出现新 key 时补表。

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
- **整屏闪烁 / 横向条纹（约几个像素宽）**：标题页/读档/选择框/HUD/地图页（`-` 键）都出现；截图抓不到（截图会改变渲染管线），有焦点时更明显、失焦后减轻（仅剩正中 1px 竖线）；用户慢动作录像 `D:\Huawei Share\Huawei Share\screenshot_20261225_125320_com.lemon.lvpro.jpg`、`…131050_com_huawei_hmos_camera.jpg`；b122 之后仍存在（用户 2026-12-25 晚：地图页也有同样条纹）。**假设之一：动画按锁定 30fps 设计，MLN 帧节奏/时间步与 NVN 不一致**（NVN 基线节奏由第二期 S6 统计）。排查时先看 `f2087` 的 115 passes 重复（上一条）和 present 帧节奏。
- **地图页（`MINUS`）**：MLN b122 画面正常（见 0093）；NVN 地图页 passdump / fs 清点由第二期 S5 补。

## 5. 历史

- 2026-12-25 初版：标题页 58-pass 表、8 个 fs key、skipfs 实测 4 个、MLN/NVN diff 结果（实验 0006 / 0007）。
- 2026-12-25 补完 §2 剩余 4 个 fs（b7025e45 / b7e3b40e / 5933cc72 / 90b79e85）的 NVN skipfs 实测结论与证据（实验 0081）。
- 2026-12-25 新增 §10「读档界面（NVN）」：58 pass/213 draw 表、+118 draw 来源（基准 f1177 95 draws）、4 个新 fs 的 skipfs 实测（实验 0082）。
- 2026-12-25 新增 §11 加载页 tips、§12 游戏内 HUD、§13 暂停菜单三节 NVN 清点表与 skipfs 实测结论（实验 0083）。
- 2026-12-25 实验 0088 补测加载 tips 页独立 skipfs，证伪 §11 原「套用暂停菜单结论」推断，改为实测负结果（28d0b545/d4fa32da/10e88719 停绘后 tips 元素均保留）。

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

## 10. 读档界面（NVN，实验 0082）

NVN 标题页 `A:24` → 读档界面（「读取哪个数据?」+ 4 条存档缩略图/日期/名称 + 取消 B + 模糊背景）。
dump `f7160` = **58 passes / 213 draws**（与 NVN 0062 `f2809`、MLN 0072 b120 `f4593` 逐 pass 同构）。
相对本次同会话标题页 `f1177`（58 passes / 95 draws）净增 **+118 draws**：p0 −1（2→1）、p26 −2（11→9）、p56 **+121**（14 → 135）。若以 0062 早期标题页 94 draws 为基准，则净增 +119（派单所说「多出来的 130 个 draw」对应更早 83 draws 的标题帧）。

| pass | 附件（c0） | draws（fs key） | 功能 / 角色 | 依据 |
|---|---|---|---|---|
| p0 | ser1 1280x720 nvnfmt 0x25 vk 37 | 1：`d4fa32da` | 1280x720 底色铺底（标题页 2 draws → 读档 1） | dump `f7160_index.txt` |
| p1–p11 | ser2/ser3 320x180 0x25 | 各 1：交替 `b7025e45 / b7e3b40e / 5933cc72` | 320x180 小分辨率后处理链（同标题页，§2 已实测） | dump；§2 |
| p12 | ser4 320x180 0x25 | 1：`90b79e85` | 小链 blit 到 ser4 | dump；§2 |
| p13 | ser5 480x300 0x25 | 1：`d4fa32da` | 480x300 遮罩铺底 | dump |
| p14–p24 | ser6/ser7 120x75 0x25 | 各 1：交替 `b7025e45 / b7e3b40e / 5933cc72` | 120x75 小链（同标题页） | dump；§2 |
| p25 | ser8 120x75 0x25 | 1：`90b79e85` | 小链 blit 到 ser8 | dump |
| p26 | ser9 1920x1080 0x3d vk 64 | 9：`10e88719`、`d4fa32da` | 主图层 ser9 合成（标题页 10~11 draws） | dump |
| p27–p55 | ser10…ser29 360x70 / 90x17 / 180x35 + ser9 1920x1080 | 5 组菜单项链（每组 2+1+1+1+1+3 = 9），`28d0b545 / d4fa32da / b7025e45 / b7e3b40e / 5933cc72 / 90b79e85 / 10e88719` | 右侧五个菜单项的文本/底片与合成（同标题页） | dump；§2 |
| **p56** | **ser9 1920x1080 0x3d vk 64** | **135**：`d4fa32da`×66、`10e88719`×28、`9b989759`×16、`6ab0603d`×15、`28d0b545`×3、`0f2cfdd5`×4、`855eae4f`×2、`c9463038`×1 | **读档界面主体合成**：模糊背景 + 存档列表黑底/缩略图/日期文字 + 选中框/空存档槽；标题页此处仅 14 draws，+121 全在此 pass | dump + 4 个新 fs 的 skipfs 实测 |
| p57 | ser30 1920x1080 0x25 vk 43 | 1：`90b79e85` | 最终合成输出到 present 纹理（同标题页） | dump |

**+118 draws 来源明细（基准 f1177 95 draws）**：p56 +121（`d4fa32da` +61、`10e88719` +23、`6ab0603d` +12、`28d0b545` +2、新增 4 key 合计 +23 = `0f2cfdd5` +4 + `855eae4f` +2 + `9b989759` +16 + `c9463038` +1），p0 −1，p26 −2。

**相对标题页新增的 4 个 fs key**（全部只在 p56，1920x1080 ser9 全屏 vp/sc，blend 0x1，count 6）：

| fs key（vs key） | draws | 功能（当前结论） | 依据 / 状态 |
|---|---|---|---|
| `9b989759`（`9da8dc94`） | 16（p56） | **选中存档条的高亮描边/发光框**：skipfs 后第 1 条（初始台地，选中项）矩形边框的高亮轮廓消失/变暗；存档缩略图、日期文字、其余条目保留 | 实测 `HY41F-9b989759-before/after.jpeg`、`HY41F-T3-diffmap.png`（热区集中在第 1 条选中框，mad 0.45） |
| `0f2cfdd5`（`808635e3`） | 4（p56） | **选中框极淡的描边/高光微层**：skipfs 后仅第 1 条选中框边缘微弱变化（mad 0.09，0.08% 像素 >12），单看几乎不可辨 | 实测 `HY41F-0f2cfdd5-before/after.jpeg`、`HY41F-T3-diffmap.png` |
| `855eae4f`（`272cf601`） | 2（p56） | **空存档槽底框/暗条层**：skipfs 后第 5 条空存档槽的红褐底框消失/变暗，同时选中框四角微变（mad 0.56，四组中变化最大） | 实测 `HY41F-855eae4f-before/after.jpeg`、`HY41F-T3-diffmap.png` |
| `c9463038`（`0c7137df`） | 1（p56） | **选中框/空槽的辅助底色微层**：skipfs 后第 1 条框与第 5 条空槽有轻微变化（mad 0.33），具体图形待复测 | 实测 `HY41F-c9463038-before/after.jpeg`、`HY41F-T3-diffmap.png` |

> 注意：`skipfs` 按前缀全局停；以上 4 个 key 都只出现在 p56。停绘后存档缩略图/日期文字/菜单文字均不消失（它们由 `10e88719 / 28d0b545 / d4fa32da` 等已有 key 绘制）。证据目录 `log\HY41F-evidence-20261225-0082-nvn-savelist\`。

## 11. 加载页 tips（NVN，实验 0082/0083）

`A:24` → `A:10` → `A:10` 后短暂的加载 tips 页（「准星的操作」+ 说明文字 + `Next tips A` + 右下 zelda logo + 顶部米色块/下方黑底 + 左下加载圆圈）。
dump `f3522` = **98 passes / 4982 draws / 212 个 fs key**；其中 p82–p97 尾段为 2D tips/HUD 合成（16 passes / 79 draws / 14 fs keys）。

| pass 段 | 附件（c0） | draws（fs key 代表） | 功能 / 角色 | 依据 |
|---|---|---|---|---|
| p00–p05 | ser1 512x512 / ser2 256x256 / ser3 256x256 / ser4 128x128 / ser6 160x160 / ser8 256x256 | 1+6+1+4+4+1 = 17（`343a0448 / 22f8bdc9 / 6cb8919f / dbdf95be / a77a444c / a9128e7f / 3fe42f99`） | 预处理/模糊金字塔（同游戏内 3D 链） | `f3522_index.txt` |
| p06–p81 | 1600x900 / 800x450 / 200x112 / 100x56 等降采样与深度附件 | 4886（含 p14/p21 3198d+851d 的 3D 几何主体、p26/p29 95d+127d 阴影/光照链） | 加载中 3D 场景/过渡渲染（绝大部分 draw 在此） | `f3522_index.txt` |
| p82–p97 | ser85 1920x1080 0x3d/vk64、ser86 96x96、ser87 696x42、ser92/93 165x1080、ser94 288x288、ser95 1920x1080 0x25/vk43 | 79：`058188a1`、`26825bdc`、`d4fa32da`、`6ab0603d`、`10e88719`、`28d0b545`、`90b79e85`、`7d1cb494`、`bbada1e2`、`c9463038`、`d1d87dfe` 等 | 2D tips/HUD 尾段合成：顶栏米色块、下方黑底、tips 文字、右下 logo、圆形小地图 | `f3522_index.txt`、`HY41F-s4-loading-tips.jpeg` |

**skipfs 实测结论（实验 0088，加载 tips 页独立实测，4 张均确认处于 tips 页）**：

| fs key | mad | 实测现象 | 结论 |
|---|---:|---|---|
| `28d0b545` | 0.75 | 「准星的操作」标题、两行说明、`Next tips A`、米色顶栏、黑底、右下 zelda logo **全部保留**；左上角 3 颗血心/耐力环淡入（与 `10e88719` 组同步出现，属时间相位） | **tips 文字不由 `28d0b545` 绘制**（与标题页/暂停菜单不同），不可套用 §13 结论 |
| `d4fa32da` | 0.47 | 米色顶栏与下方黑底、tips 文字、zelda logo 全部保留，无肉眼可辨变化 | tips 顶栏/黑底不由这组 `d4fa32da` draw 决定（或被后续覆盖） |
| `10e88719` | 0.80 | zelda logo、tips 文字全部保留；仅左上血心淡入（同 `28d0b545` 组，时间相位） | tips 页纹理层不依赖这组 `10e88719` draw |

> 另：`90b79e85` 是 p97 唯一最终合成 blit（ser95 1920x1080 0x25/vk43），按 §2/§13 已验证的机制，停绘会冻结输出（本轮未单独拍 tips 态对照）。
> 结论：加载 tips 页的 2D 走的是与标题页/暂停菜单不同的绘制路径（或其 2D 尾段 draw 被后续覆盖），**此前按共享 key 套用暂停菜单结论的推断不成立**，已由 0088 实测证伪并纠正。tips 页文字/底色具体由哪些 fs 绘制仍**待复测**（下一步可对 `f3522` 的 2D 尾段 p82–p97 按 fs 逐个 skipfs，或在 MLN 侧对齐 dump）。证据：`log\HY41F-evidence-20261225-0088-nvn-loading-skipfs\`（`HY41F-loading-baseline.jpeg`、`HY41F-loading-skip-*.jpeg`、`HY41F-T4-loading-skipfs.png`）。

**S7 复测（实验 0097，第二期，改「提前写 skipfs 再 run 到 tips 页」）**：离线比对 `f3522` 的 2D 尾段 p82–p97 与 HUD `f13307` p82–p96，唯一差异是 `28d0b545`（tips 1 draw @p86，HUD 0）；候选 `058188a1 / 28d0b545 / 7d1cb494` 逐个提前写入 `skipfs` 后完整跑一遍到 tips 页截图：
- `28d0b545`：**「准星的操作」标题消失**，而两行 tips 说明文字、`Next tips A`、米色顶栏、黑底、zelda logo 全部保留 → 标题由 `28d0b545`（p86 的 1 draw）绘制；说明文字等另由其它 fs 绘制（待复测）。
- `058188a1` / `7d1cb494`：tips 全部元素保留，无肉眼可辨变化。
- **与 0088 的差异**：0088 是「进入 tips 页后才写 skipfs」，当时 `28d0b545` 未生效；0097 提前写控制文件后生效。结论以 0097 为准（说明 `skipfs` 在页面切换瞬间写入可能漏采，复测时务必提前写）。
- 证据：`log\HY41F-evidence-20261225-0097-nvn-tips-fs\`（`HY41F-tips-<key>-t0/t1.jpeg`、`HY41F-tips-fs-compare.png`）。

## 12. 游戏内 HUD（NVN，实验 0083）

`f13307` = **97 passes / 4821 draws / 210 个 fs key**。p00–p81 是 3D 场景（p08 3203d、p15 852d 为几何主体），p82–p96 是固定位置的 2D HUD 尾段（15 passes / 77 draws）。

| pass | 附件（c0） | draws（fs key） | 功能 / 角色 | 依据 |
|---|---|---|---|---|
| p82 | ser85 1920x1080 0x3d/vk64 | 1：`058188a1` | **3D 主画面合成输出**（skipfs 后主画面全黑） | dump + 实测 `HY41F-hud-058188a1-*` |
| p83 | ser86 96x96 0x1/vk9 | 2：`26825bdc` | HUD 小图标底格（停绘无可辨变化，待复测） | dump + 实测 |
| p84 | ser85 1920x1080 0x3d/vk64 | 3：`d4fa32da` | HUD 底色/遮罩铺底 | dump + 实测 |
| p85 | ser87 696x42 0x25/vk37 | 1：`6ab0603d` | 底部提示条/柔化叠加 | dump + 实测 |
| p86–p91 | ser88 48x48、ser89/90 24x24、ser85 1920x1080 | 2+1+1+1+1+23 | 小地图/图标小链与 HUD 主合成（`10e88719 / c9463038 / 7d1cb494 / bbada1e2 / 9b989759 / d4fa32da`） | dump + 实测 |
| p92–p95 | ser92/93 165x1080、ser94 288x288、ser85 1920x1080 | 1+1+18+20 | 左右侧栏 blit、圆形小地图底（288x288 `d4fa32da`×18）、第二层 HUD 合成（`10e88719 / d1d87dfe / b17711bd / 7d1cb494`） | dump + 实测 |
| p96 | ser95 1920x1080 0x25/vk43 | 1：`90b79e85` | 最终合成输出到 present 纹理 | dump + 实测 |

**skipfs 实测结论**（3D 主力 fs `1f8a373b` 停绘 mad=5.68，证明游戏内 skipfs 生效；静止 3D 场景下正常帧间差 mad≈2–3）：
1. `058188a1`：**停绘后 3D 主画面整屏变黑，仅右下圆形小地图与左上 HUD 图标保留**（full mad=44.6）→ 3D 主画面合成输出层，证据 `HY41F-hud-058188a1-before/after.jpeg`。
2. `d11d87dfe`：停绘后左上血心/耐力环区域有可测变化（heart mad=9.5、full mad=3.1），精确图形变化待复测，证据 `HY41F-hud-d11d87dfe-before/after.jpeg`、`HY41F-T4-heart-zoom.png`。
3. `90b79e85`：停绘后画面冻结在上一帧（full mad=1.4，仅 HUD 调试计数变化），与 §2 标题页一致。
4. 其余 10 个 HUD 2D 新 key（`26825bdc / 7d1cb494 / bbada1e2 / b17711bd / c9463038 / 0f2cfdd5 / 9b989759 / 855eae4f`）与共用 key（`d4fa32da / 10e88719 / 6ab0603d`）逐个 skipfs 后 full mad=1.4–3.2，肉眼无稳定可辨的 HUD 元素变化（受 3D 动态干扰），具体作用**待复测**；证据 `HY41F-hud-<key>-before/after.jpeg`、`HY41F-T4-hud-compare-small.png`、`HY41F-T4-hud-common-compare-small.png`。

## 13. 暂停菜单（NVN，实验 0083）

`PLUS:10` 打开的物品/装备菜单（武器格、木棒说明、角色立绘、底部 `整理/返回游戏/选择/旋转模式`）。
dump `f17672` = **78 passes / 786 draws / 52 个 fs key**（相对标题页 8 key 新增 44 key；暂停后 3D 几何 draw 大幅减少）。

| pass 段 | 附件（c0） | draws（fs key 代表） | 功能 / 角色 | 依据 |
|---|---|---|---|---|
| p00–p05 | ser1 1920x1080 0x3d/vk64、ser2 96x96、ser3 1920x1080 depth、ser6 1920x1080 MRTS | 13+2+1+21+23+1 = 61（`10e88719 / d4fa32da / 26825bdc / 90b79e85 / 26de54d8 / 9d7eb31a` 等） | 全屏背景底色 + 暂停时 3D 场景残留 | `f17672_index.txt` |
| p06–p17 | ser3 1920x1080 depth、ser11 960x540、ser12 480x272 等逐级降采样 | 26（`02d13d37 / 11719fab / 21d43f8a / 2be2b4c6 / 3f92adbc / 7b3b76c1 / a7386a4e / a9b70a05 / 134b2ad2 / adf7acdf / 11eb9273 / 17bf3bff / 76d0ca92 / c602d85d`） | 背景模糊/柔化降采样金字塔 | `f17672_index.txt` |
| p18–p27 | ser1 1920x1080 0x3d/vk64、ser25 320x100 0x25/vk37 | 324（`a929e75a / 0a849327 / 90b79e85 / 10e88719 / 6ab0603d / 855eae4f / 9b989759 / 28d0b545 / c9463038 / d4fa32da / 690951bd`） | 菜单主背景 + 角色立绘/主视觉纹理 quad + 右侧大标题文字 | dump + 实测 |
| p28–p46 | ser25/26 75x810、ser28/29 160x50 小链、ser30 160x50 0x1/vk9 | 19（`90b79e85 / 28d0b545 / b7025e45 / b7e3b40e / 5933cc72`） | 左侧武器格框/小字模糊链与 blit | dump |
| p47–p61 | ser1 1920x1080、ser31/32 75x300、ser33 80x80、ser36 90x90、ser40 80x80 等 | 254（`0f2cfdd5 / 10e88719 / 28d0b545 / 6ab0603d / 855eae4f / 9b989759 / d4fa32da / bbada1e2 / 95c8f6c3`） | 武器格与选中框、图标格、木棒说明文字区合成 | dump + 实测 |
| p62–p76 | ser1 1920x1080、ser42 1050x252、ser44/45/46 222x60 等 | 101（`10e88719 / 28d0b545 / 6ab0603d / 7d1cb494 / bbada1e2 / 7dec6d7d / b38c69ee / 95c8f6c3`） | 底部按键提示条、说明框与 HUD 尾段合成 | dump + 实测 |
| p77 | ser49 1920x1080 0x25/vk43 | 1：`90b79e85` | 最终合成输出到 present 纹理 | dump + 实测 |

**skipfs 实测结论**（菜单静止，对照最干净；证据 `HY41F-evidence-20261225-0083-nvn-2d-states\`）：
1. `28d0b545`：**所有菜单/说明文字全消失**（「武器」「冒险笔记」「袋子」「系统」「木棒」说明、底部「整理/返回游戏/选择/旋转模式」），图形与立绘保留（mad=1.63）→ 文字/字形绘制，证据 `HY41F-pause-28d0b545-before/after.jpeg`、`HY41F-T4-pause-common.png`。
2. `d4fa32da`：**3D 背景遮罩/黑底消失，3D 场景与角色立绘露出，画面大幅变亮**（mad=18.02，delta=−17.41）→ 纯色铺底/压暗遮罩，证据 `HY41F-pause-d4fa32da-before/after.jpeg`。
3. `10e88719`：**左上角选中武器（蓝色木棒）缩略图消失，白色选中边框保留** → 带纹理 quad/物品图标，证据 `HY41F-pause-10e88719-before/after.jpeg`、`HY41F-T4-pause-probe.png`。
4. `90b79e85`：**画面冻结在上一帧**（mad=0.83，仅计数变化）→ 最终合成 blit。
5. `6ab0603d`：柔化叠加减弱（mad=1.09），精确图形待复测。
6. 8 个菜单新 key（`7dec6d7d / b38c69ee / 95c8f6c3 / 690951bd / bbada1e2 / 02d13d37 / 9b989759 / c9463038`）单独 skipfs 的 mad=0.7–1.6，肉眼无稳定可辨变化 → 装饰微层，具体作用**待复测**；证据 `HY41F-pause-<key>-before/after.jpeg`、`HY41F-T4-pause-compare-a/b.png`。

## 14. present 阶段（最后一个 2D pass 之后）与「整帧偏暗偏灰」根因（实验 0089–0092，b122）

**pass 序号之外的阶段**：`p96 / p86 → 最终合成（fs 90b79e85）写 1920x1080 显示纹理 → mlnVkPresent → vk_mln_present_image → vk_frame_end → 交换链`。这一段不在 passdump 里（pass 调试工具只能看到 `90b79e85` 为止）。

| 步骤 | 谁做 | 做了什么 | 备注 |
|---|---|---|---|
| 1 | `vk_mln_present_image`（device.c） | `vk_frame_begin(black)` → letterbox viewport → 把 1920x1080 显示纹理画进 2560x1517 的窗口中间图 → `vk_frame_end(NULL)` | MLN 专用路径 |
| 2 | `vk_frame_end` prerot 分支（device.c） | 开 HDR compose（HDR Vivid，`[hdr] compose pass enabled`）时把窗口中间图 `vk_present_rotate(mode=0)` **编码成 BT.2020+PQ** 写交换链 | legacy NVN 路径也只在此处编码一次 |
| 3 | `vk_present_rotate` / `vk_present_draw`（exec.c） | fs 是 stage 后的 `present.frag`：`pv[2] > 0.5` 时 `srgb_to_lin → BT.2020 → PQ`，`pv[2] = 0` 时只做 blit | `vk_present_draw`（legacy）= 纯拷贝；`vk_present_rotate` 在 `ohos_hdr_should_encode()` 时填 `pv[2]=1` |

**b122 之前的 bug**：`vk_mln_present_image` 在步骤 1 里调的是 `vk_present_rotate`（`pv[2]=1`，已经编码过一次 PQ），步骤 2 的 `vk_frame_end` 又把 PQ 码值当 sRGB 再编码一次 → **MLN 在 HDR Vivid 下整帧两次 PQ 编码**，表现为整个画面偏暗发灰、色彩被压低（标题页/读档/HUD/暂停菜单全部中招，用户从早期就反馈的「偏灰、色彩偏低」就是它）。同时 `vk_present_rotate` 用 `vk_default_sampler(false)`（nearest）放大，legacy `vk_present_draw` 用 `vk_default_sampler(true)`（bilinear），放大后的边缘也不同。

**证据**：同一帧 `f10272` 的 p125/p131 逐 pass PNG 里 HUD 图标是饱和亮色（红心 `(255,0,0)`、图标 `(255,254,228)`），但同刻屏幕截图整个游戏窗口最大亮度只有 ~130/255；NVN 基准窗口最大 ~236。日志 `[hdr] swapchain ... active=VIVID white=203`、`[hdr] compose pass enabled (identity, no rotation)` 证明 HDR Vivid 开着。修复后（`vk_present_image_copy`，`pv[2]=0`、bilinear、同 letterbox viewport，HDR 转换只留给 `vk_frame_end` 做一次）窗口亮度最大 249 / p99 229，与 NVN（247 / 229）一致。

**MLN 逐 pass 对照结论（用于排查其它 2D 问题）**：
- 游戏内 HUD：MLN `f2413` 2D 尾段 p116–p131 与 NVN `f13307` p82–p96 的 fs 序列 / draws 数一致；`f10272` 亦然。HUD 2D 层在 MLN 上**画得对**。
- 暂停菜单：MLN `f3077`（87 passes / 786 draws）vs NVN `f17672`（78 passes / 786 draws）：draws 总数与 fs 序列完全一致（MLN 只是把 NVN 同一 pass 里不同附件组的 draw 拆成多个 pass，多出 9 个 0-draw/拆分 pass，属记录粒度差异）。`28d0b545` 文字、`10e88719` 图标、`d4fa32da` 压暗遮罩等在 MLN 逐 pass PNG 里都可见。
- 暂停菜单背景：NVN 的「模糊场景」来自 p10–p26 降采样/升采样链（`134b2ad2 / adf7acdf / 11eb9273 / 17bf3bff / 76d0ca92 / c602d85d`，960x540→480x272→240x136→120x68→60x34→30x17→回采样），MLN 有同样的链和同样的 fs；它的输入是 3D 场景输出（ser3 vk122，nvnfmt 0x3f）。MLN 当前 3D 画面本身是花屏垃圾，所以模糊链输出/背景也是垃圾——**属 3D 渲染工程，不是 2D 层丢失**。

## 15. 游戏内 3D 场景（NVN，实验 0094 起）

> 完整统计见 `doc\HY41任务回单\HY41F-3D场景pass统计-nvn.md`（82 pass 逐行表、190 fs 排行榜、全量附件清单）；
> 数据源 `log\HY41F-evidence-20261225-0083-nvn-2d-states\f13307_index.txt`（97 passes / 4821 draws）。
> **3D 段 p00–p81 = 82 passes / 4744 draws / 190 fs key；2D 尾段 p82–p96 = 15 passes / 77 draws / 14 fs；两段 fs 集合零交集，190 个全是 3D 专属。**

| 阶段 | pass | draws | 附件 / 功能推断（依据详见回单 §1） |
|---|---|---:|---|
| G1 预处理 / 小 RT 准备 | p00–p07 | 29 | ≤512x512、无 depth；p01 模糊三连、p03–p05 0x2a/vk91+c1 MRT2 |
| G2 主几何 + 深度解析 | p08–p11 | 3282 | p08 1600x900 MRT6 + depth vk126（3203d/91 fs）+ p10 77d 同附件组 |
| G3 阴影贴图（纯深度） | p12–p16 | 859 | p15 **896x896 vk125 / 852d / 6 fs**（`9f7e15ce` 453），c0=(none) + MASK0 |
| G4 小 RT 光照 / 体积 / 探针 | p17–p36 | 258 | 200x112/100x56 `0f2db3c5` 95+127d；80x56→2x2 降采样链 |
| G5 半分辨率合成 / 延迟光照 | p37–p59 | 278 | 800x450 0x25/vk37 / 6-MRT；p44 1600x900 7-MRT `50fc37ed`×160；p56 800x450 0x29/vk97 HDR 55d |
| G6 降采样 / 升采样模糊链 | p60–p73 | 30 | 640x360→320x180→…→1x1 + p72 1600x900 0x3f/vk122 |
| G7 环境探针 mip 链 + 3D 输出 | p74–p81 | 8 | 192→96→…→3 的 0x29/vk97 MRT2；p81 1600x900 0x3d/vk64 → 2D 尾段 p82 |

**Top 13 fs（3D 段，draws ≥ 100；完整 25 个 draws ≥ 50 见回单 §2）**：

| fs key | draws | 主要 pass | 归类（推断） | 功能（skipfs 实测） |
|---|---:|---|---|---|
| `9f7e15ce` | 453 | p15 | 阴影贴图 896x896 depth-only | 待 S3 |
| `1f8a373b` | 399 | p08, p15 | 主几何 + 阴影共用 | 0083 已测 mad=5.68（生效），S3 复测 |
| `65060efc` | 358 | p08 | 主几何批 1 | 待 S3 |
| `9fa04516` | 247 | p08 | 主几何批 1 | 待 S3 |
| `0b135b39` | 237 | p08 | 主几何批 1 | 待 S3 |
| `769c4581` | 233 | p15 | 阴影贴图 896x896 | 待 S3 |
| `0f2db3c5` | 222 | p20, p23 | 小 RT 光照/体积（0x5/vk76） | 待 S3 |
| `0f502061` | 218 | p08 | 主几何批 1 | 待 S3 |
| `477912f7` | 199 | p08 | 主几何批 1 | 待 S3 |
| `50fc37ed` | 160 | p44 | 1600x900 二次全屏几何/掩码 | 待 S3 |
| `e06c1d47` | 132 | p08 | 主几何批 1 | 待 S3 |
| `3c36bf2a` | 119 | p08 | 主几何批 1 | 待 S3 |
| `58287608` | 100 | p08 | 主几何批 1 | 待 S3 |

> 分组 draws 与全帧校验详见回单 §1；§15 实测表在 S3 完成后追加。

### §15 附：3D Top fs skipfs 实测（实验 0094）

NVN 游戏内 HUD 稳态（洞窟口望向户外，林克背对镜头），噪声基线 = 连续两张 before-before 的 `mad = 2.76`（`frac>12 = 5.05%`）。每个 key 一对 `HY41F-3d-<key>-before/after.jpeg`，证据目录 `log\HY41F-evidence-20261225-0094-nvn-3d-skipfs\`。

| fs key | draws | mad | 噪声倍数 | 肉眼现象（skipfs 后） | 结论 |
|---|---:|---:|---:|---|---|
| `65060efc` | 358 | **26.75** | 9.68× | **洞窟内壁大块消失变成露天天空/树木**（左右岩壁被剥掉，露出户外草地与山），左上血心随之变动 | p08 主环境/洞窟几何主体 |
| `9f7e15ce` | 453 | **13.24** | 4.79× | **洞窟阴影/暗部消失**，洞壁变平亮棕褐色，地面受光剧变，右下出现黑色三角块 | p15 896x896 阴影贴图主体 |
| `3c36bf2a` | 119 | **12.24** | 4.43× | **洞窟左右两侧出现矩形窗口透出户外草地/蓝天**（洞壁遮挡几何被剥掉），并出现棕色矩形块 | p08 洞壁/遮挡几何批次 |
| `1f8a373b` | 399 | **6.77** | 2.45× | 洞窟左侧出现亮绿色草丛/地面块、右侧与地面光照变亮，阴影与遮挡关系错乱 | p08+p15 主几何与阴影共用批次 |
| `9fa04516` | 247 | 2.95 | 1.07× | 前后无肉眼可辨差别 | 无明显变化（可能被后续 pass 覆盖或仅小物件） |
| `0b135b39` | 237 | 1.86 | 0.67× | 前后无肉眼可辨差别 | 无明显变化，待复测 |
| `769c4581` | 233 | 2.47 | 0.90× | 前后无肉眼可辨差别 | 无明显变化，待复测 |
| `0f2db3c5` | 222 | 1.88 | 0.68× | 前后无肉眼可辨差别 | 无明显变化，待复测 |
| `0f502061` | 218 | 2.40 | 0.87× | 前后无肉眼可辨差别 | 无明显变化，待复测 |
| `477912f7` | 199 | 2.83 | 1.03× | 前后无肉眼可辨差别 | 无明显变化，待复测 |
| `50fc37ed` | 160 | 2.07 | 0.75× | 前后无肉眼可辨差别 | 无明显变化，待复测 |
| `e06c1d47` | 132 | 2.68 | 0.97× | 前后无肉眼可辨差别 | 无明显变化，待复测 |
| `58287608` | 100 | 2.65 | 0.96× | 前后无肉眼可辨差别 | 无明显变化，待复测 |

> 拼图：`HY41F-3d-compare-0.png`（前 7 key）、`HY41F-3d-compare-1.png`（后 6 key）。
> 4 个有效 key 全部集中在主几何 p08（`65060efc / 3c36bf2a / 1f8a373b`）与阴影 p15（`9f7e15ce`）——主 agent 修 3D 花屏时优先对照这 4 个 fs 的几何/深度/着色路径。

### §15 补：MLN/NVN 缺失 fs（NVN skipfs 实测，实验 0100）

主 agent 0098 发现 MLN 主几何 p22 比 NVN p08 少 10 个 fs key / 404 draws。NVN 游戏内 HUD 稳态对这 10 个 key 逐个 `skipfs`（噪声基线 `mad=3.29`，`frac>12=6.45%`；判显著阈值 ≥3× 噪声 = 9.87）：

| fs key | NVN p08 draws | vs→fs 对 | 肉眼现象（skipfs 后） | mad | 噪声倍数 |
|---|---:|---|---|---:|---:|
| `477912f7` | 199 | `83893369→477912f7` | 0094 已测：前后无肉眼可辨差别 | 2.83 | 1.03×（引 0094，当轮噪声 2.76） |
| `2292aa78` | 96 | `9dbc440c→2292aa78` | 前后无肉眼可辨差别（仅草叶随风动态） | 3.33 | 1.01× |
| `51dac6ea` | 36 | `874a4af1→51dac6ea` | 前后无肉眼可辨差别 | 2.63 | 0.80× |
| `5f131055` | 26 | `4750422b→5f131055` | 前后无肉眼可辨差别 | 3.11 | 0.94× |
| `b356096b` | 18 | `98b1f037→b356096b`、`2c003e4a→b356096b` | 前后无肉眼可辨差别 | 2.60 | 0.79× |
| `80c9a5f7` | 15 | `739b9081→80c9a5f7` | 前后无肉眼可辨差别 | 2.35 | 0.71× |
| `30571617` | 11 | `7ecf3d59→30571617` | 前后无肉眼可辨差别 | 2.99 | 0.91× |
| `69c0a04e` | 1 | `29f6c04f→69c0a04e` | 前后无肉眼可辨差别 | 2.16 | 0.65× |
| `389c139e` | 1 | `dda62768→389c139e` | 前后无肉眼可辨差别 | 3.11 | 0.94× |
| `140f279b` | 1 | `487d8644→140f279b` | 前后无肉眼可辨差别 | 2.53 | 0.77× |

> 结论：10 个 key 单独停绘的 mad 全部落在 0.65×–1.03× 噪声内，**没有一个是单停即见明显缺失的对象**；推测这组 draw 被后续 pass 覆盖、或只影响极小/动态细节。它们虽在 MLN 主几何缺 404 draws，但并非 3D 花屏的直接主因（对比 0094 的 4 个显著 key）。若需进一步定位，应做「组合停绘」或在 MLN 侧对照同帧逐 pass PNG。
> 证据：`log\HY41F-evidence-20261225-0100-nvn-missing-fs\`（`HY41F-missing-noise0/1.jpeg`、9 组 `HY41F-missing-<key>-before/after.jpeg`、`HY41F-missing-compare-0/1.png`、`HY41F-missing-fs-diff.txt`）。

## 17. MLN 游戏内 3D 花屏（fan）skipfs 定位（实验 0103）

MLN b124（patch 3000050）游戏内 HUD 稳定复现「fan」：右半屏从洞口中部向右辐射的棕黑/白条纹扇面，HUD 2D 元素正常。基线 `HY41F-fan-base-0/1.jpeg`（对照 `log\_b124_skip_base.jpeg`、`log\_b124_hud_probe.jpeg`）。
候选 = `f2413` p22 的 81 个 fs key（按 draws 降序，见 `doc\HY41F任务派单\hy4flash任务派单-第四期.md`），`skipfs` 逗号列表热生效，每轮等 3 s（≈30 帧）后 `shot`。

| 轮 | 停的 key 集合 | fan 状态 | 画面其它变化 | 证据 |
|---|---|---|---|---|
| r01 | 降序前 40（大 draw 组） | **仍在**（完整，甚至更显眼） | 洞壁/洞窟几何消失，露出天空/海面/城堡（含 `65060efc` 等） | `HY41F-fan-r01-top40.jpeg` |
| r02 | 降序后 41（小 draw 组） | **完全消失** | 洞窟、洞口远山、右侧岩壁、石头、地面与 HUD 全对（与 NVN 基准一致） | `HY41F-fan-r02-bottom41.jpeg` |
| r03 | 后 41 中前 20 | 变窄/变淡，仍有一束 | 洞窟主体正常 | `HY41F-fan-r03-first20.jpeg` |
| r04 | 后 41 中后 21 | 仍在（较宽） | 洞窟主体正常 | `HY41F-fan-r04-last21.jpeg` |
| r05 | 前 20 中前 10 | 仍在（完整） | 洞窟主体正常 | `HY41F-fan-r05-first10.jpeg` |
| r06 | 前 20 中后 10 | 明显变窄（右上残留一束） | 右侧岩壁/石头部分恢复 | `HY41F-fan-r06-last10.jpeg` |
| r07 | 后 10 中前 5（含 `1ad85f81`） | 变窄，右上仍有细束 | 右侧岩壁/石头/地面恢复 | `HY41F-fan-r07-first5.jpeg` |
| r08 | 后 10 中后 5 | 仍在（较宽） | 洞窟主体正常 | `HY41F-fan-r08-last5.jpeg` |
| 单 key 复核 | **`1ad85f81` 单停** | **大幅收敛**：大面积扇面消失，仅右上残留细束 | **右侧岩壁、石头、地面全部恢复**，接近 NVN 基准 | `HY41F-fan-single-1ad85f81.jpeg`、`HY41F-fan-single5.png` |
| r09 反向验证 | 停后 41 中除 `1ad85f81` 外的 40 个（**独留 `1ad85f81`）** | **fan 完整复现** | 右侧岩壁/石头被条纹覆盖 | `HY41F-fan-r09-except-1ad85f81.jpeg` |

**主因 key：`fs 1ad85f817de34f81`（p22 仅 2 draws）**。在 NVN `f13307` p08 与 MLN `f2413`/`f2313` p22 中两条 draw 完全一致（vs `0beaa31d5cfd4f1b` count 2016、vs `7324d87d7d8443c2` count 8850，`blend 0x0`，`vp 0,0,1600x900`，`sc 0,0,1600x900`，`tgt 1600x900`；colour mask NVN `0xf0f0ff` / MLN `0xf0ff` 属 dump 记法差异，全 pass 普遍存在）。**同一 fs 在 NVN 正常、在 MLN 产生 fan**，应重点查该 fs 的 shader 翻译、管线/描述符、或大 count draw 的 lowering/索引重放。

- **结论**：`1ad85f81` 是 fan 的必要且主因 key（单停后主体恢复，独留即复现）；单停后残留的右上细束另有次要来源，待复测。
- **S3 未做**：S1 已定位单个 key，按派单「S1 没定位到才做」跳过 draw 序号区间二分。
- 证据：`log\HY41F-evidence-20261225-0103-mln-fan-skipfs\`（基线 2 张 + r01–r09 + 5 个单 key + `HY41F-fan-single5.png` + `HY41F-fan-log.txt`）。

## 16. 地图页（`MINUS`，NVN，实验 0095）

游戏内 HUD `input "MINUS:10"` → 地图页（标题「地图」、深蓝网格、当前位置三角、图钉/地图标记、温度 41°C、上下卷纹边、底部按键提示）。
dump `f7809` = **165 passes / 339 draws / 21 个 fs key**（对比 HUD `f13307` 97 passes / 4821 draws / 204 fs；地图页不含完整 3D 场景，背景为压暗/模糊的 2D 合成）。

**相对 HUD 新增的 10 个 fs key**（共 86 draws；其中 6 个为本期首次出现、标 ★）：

| fs key | draws | 出现的 pass | 备注 |
|---|---:|---|---|
| `28d0b545` | 31 | p6,p16,p17,p38,p48,p49,p59,p80,p93,p94,p105,p116… | 文字/字形（标题与暂停菜单已认识） |
| `95c8f6c3` | 14 | p14,p25,p35,p46,p57,p67,p77,p89,p103,p114,p125,p137… | 200x40 / 100x20 小链 blit（暂停菜单已见） |
| `9b989759` | 14 | p93 | 选中框高亮（读档界面已认识） |
| `070708be` ★ | 11 | p16,p93 | 地图专属新 key |
| `30ecfb2a` ★ | 7 | p93 | 地图专属新 key |
| `b38c69ee` | 3 | p6,p38,p49 | 暂停菜单已见 |
| `3911f651` ★ | 2 | p91 | 地图专属新 key |
| `3ba8b9d7` ★ | 2 | p93 | 地图专属新 key |
| `788c13ca` ★ | 1 | p0 | 地图专属新 key |
| `e91b1fb6` ★ | 1 | p93 | 地图专属新 key |

> p93 是地图主合成 pass（ser1 1920x1080 0x3d/vk64），集中了 `9b989759`×14、`070708be`×11、`30ecfb2a`×7、`3ba8b9d7`、`e91b1fb6`；p164 为最终输出（ser84 1920x1080 0x25/vk43 `90b79e85`）。p00–p163 内含多组 200x40→100x20 小链（`b7025e45 / b7e3b40e / 5933cc72 → 95c8f6c3 → 90b79e85`）用于底部按键提示与地图文字的模糊/描边。

**skipfs 实测**（地图页有全局背景动画噪声：网格滚动/上下蓝色波纹，5 组 mad 均在 2.27–3.20；差分热区 `HY41F-map-diffmap.png`）：

| fs key | mad | 肉眼现象 | 结论 |
|---|---:|---|---|
| `28d0b545` | **3.20** | **「当前位置」「图鉴/地钉」文字与底部按键提示文字消失**，三角/图标/网格保留 | 地图文字/字形绘制（与 §13 一致） |
| `070708be` | 2.36 | 无稳定可辨元素消失（热区与背景动画噪声重合） | 待复测 |
| `30ecfb2a` | 2.27 | 无稳定可辨元素消失 | 待复测 |
| `9b989759` | 2.35 | 当前位置框区有轻微差异，无稳定可辨元素消失 | 待复测 |
| `95c8f6c3` | 2.73 | 底部提示小链微变，无稳定可辨元素消失 | 待复测 |

证据：`log\HY41F-evidence-20261225-0095-nvn-map\`（`HY41F-map-base.jpeg`、`f7809_index.txt`、5 组 `HY41F-map-<key>-before/after.jpeg`、`HY41F-map-skipfs-compare.png`、`HY41F-map-diffmap.png`）。

## 18. 3D 蒙皮 VS + G-buffer 材质 FS（`1ad85f81` 族，实验 0103–0105）

| shader | 角色 | 关键事实 |
|---|---|---|
| vs `0beaa31d` | GPU 蒙皮 VS（Link 等角色） | 每顶点 3 骨影响：`a4[0..2]` 权重（RGBA8_UNORM）、`a6[0..2]` 骨索引（RGBA8_UINT，×0x30 取 cb6 的 12 float 仿射矩阵）；**先 `S=V·S_skinned`（cb3[0..2] 带平移，L281/286/292/300）再 `gl_Position=P·S`（cb3[7..10]）**；`gl_Position.z=(z+w)*0.5`；输出 v0=uv(a8)，v1/v2=V 的 3×3 旋过的切向/法向，v3[0]=cb5[12][0]+…，v3[1]=v3[0]*0.7 |
| vs `7324d87d` | 同族蒙皮 VS（另一批网格，ic 8850） | 同上：cb3[0..2]=V、cb3[7..10]=P、cb6 骨骼 |
| fs `1ad85f81` | 延迟渲染 **G-buffer 材质 FS**（世界空间 MRT 写 c0/c1/c3，无 c2） | 6 张采样器 t0..t5（binding32..37）+ `Tint`(b19) + CB1(inline 常量) + CB7(b7,48 vec4)；用 v0 uv、v1/v2 法向切向、v3 做 normal/tangent 计算；c0 写 (常数, cb7[35][2], 0, 0) 等 |

**cb3（相机块 2336B）布局**（b125 实测解出）：`[0..2]` = V（视图矩阵 3 行含平移）；`[3..6]` = P·V；`[7..10]` = P。
**cb6**：骨骼仿射矩阵数组（每骨 48B=12 float）。b125 dump（帧 2313）重解：draw 687 的 112 根（5328B）矩阵正常变化；**draw 686 的 14 根（672B）几乎全同（yaw≈141°，T≈(-1063.1,249.2,1832.4)）**，而 NVN f1800 同笔 672B 的 14 根互不相同（实验 0108/0110）——待核实是否与 MLN `vk_dispatch` 空操作有关。
**MLN 侧现状**：两笔 `1ad85f81` draw 的 attr/stream/ib/cb3/cb6 全部自洽并落在屏幕底部中间（Link）→ 数据不是 fan 的直接原因；查 FS 侧（采样器/cb7/varying、MRT 写出）。
证据：`log\b125_glsl\{0beaa31d_vs,7324d87d_vs,1ad85f81_fs}.glsl`、`log\_b125_df3_blocks.txt`。

## 19. fan 主因 draw 686 的 GLSL 语义细化 + 第五期 5-2~5-4（实验 0107–0110）

| shader | 事实 |
|---|---|
| fs `1ad85f81`（686/687 共用） | **c0 = (0x3d50d0d1≈0.051, cb7[35][2], 0, 0) 几乎常数**（末尾 `ltint[0].w>0` 走 Tint 调色，MLN 侧 Tint 绑零 → 不走）；**c1 = (r4,r5,r6,r7) 材质色/粗糙度等（t3/t4 采样混合）**；**c3 = (r8,r9,r10,r11) 法线编码 n*0.5+0.5 + 掩码**；采样 uv = v0.xy，法线切线基用 v1/v2/v3。→ `GLSLDBG fs:*:magenta|mask|uv` 只改 c0，对判断 fan 来源**无鉴别力**（0107 magenta 下 fan 仍在）。 |
| vs `0beaa31d`（draw 686，ic=2016，460 顶点，672 tri） | 3 骨蒙皮（`a4` 权重、`a6` 骨索引，实测只用骨 6/7，权重和=1，索引 0..135）；`a0`=half4 位置（局部 ±0.05），`a1`=A2B10G10R10_SNORM，`a2`=RGBA8_SNORM，`a8`=R32_SINT（UV 位模式，GLSL `in vec4 a8` 用 as_u 位转）。 |
| vs `7324d87d`（draw 687，ic=8850，112 骨 cb6 5328B） | 同族；5-1 证明**对 fan 无贡献**。 |

- 0106：单笔跳 draw → **686 是大面积 fan 唯一主因**；跳它后洞窟正常，残一条右上细束（另源 draw，待找）。
- 0109：MLN passdump **p022 的 c0 已含 fan 平色扇面** → fan 在 p22 内产生（几何覆盖面）。
- 0108/0110：NVN 与 MLN 状态/RT/VP/SC/blend 一致；cb3 前 16B 逐位一致；cb6 672B 内容不同（NVN 14 骨互异 vs MLN 14 骨几乎同一；687 的 112 骨两侧正常）。
- MLN 诊断入口：`LARECOMP_MLN_DUMPFS=1ad85f81` + `_FROM=<frame>` dump 状态；`LARECOMP_MLN_GLSLDBG=stage:key8:mode[,…]` 改 GLSL；`LARECOMP_MLN_DLOGALL=<min>-<max>:<n>:<maxdraws>` 全 draw 状态日志。
- `skipfs`/`attctl` 热生效，调试二分时**不要退出 app**（单会话切换 + 等 5 s 稳定再截图，详见 `doc\调试指南.md` §5「skipfs/attctl 调试纪律」）；0112 的细束定位即按此执行。
证据：`log\HY41F-evidence-20261225-0106..0109-*`、`log\HY41F-5-3-nvn.txt`、`log\_b125_df3_blocks.txt`、`log\b125_glsl\`。

## 20. 第六期 b127 全量 dump / 细束定位 / NVN cb6·cb5 对照（实验 0111–0113）

- **0111（6-1）**：b127 `LARECOMP_MLN_DF_FULL=65536` 生效，HUD 帧 `dfsk #` 6 次命中（3×2016 / 3×8850），全量 IB（4048B）、vb0/1/2（3680/5520/3680B）、cb6（672/5328B）、cb7 624B 与 5 个新块（`uni1_4(cb7)`、`uni0_2(cb5)`、`uni1_2(cb5)`、`uni1_3(cb6)`、`uni0_0(cb3)`）齐全无截断 → 供 CPU 按 `0beaa31d` VS 语义重算 2016 顶点。
- **0112（6-2）**：跳 `1ad85f81` 后残留的右上细束为**多笔叠加**，不是单一 fs；A1 十键（含同 VS `0beaa31d` 的 #691 `f8c41dd8` ic=1812、#710 `fb806e57` ic=768）去掉黄棕主体；最后必要单笔 **draw #689（p22 local#358, vs `f65d0f66`, fs `a9d55e44`, ic=3696）**，与 `1ad85f81`+A1 共 16 key 构成最小闭合停绘集合。
- **0113（6-3/6-4）**：NVN cb6 672B 帧内 13 块互异、1800→1805 162/162 全变（max_diff=1833）→ 排除「时刻差」，MLN「14 骨全同」为实锤数据差异；NVN `PROBE=1` dispatch 14–16/帧与 MLN 同量级。NVN cb5 256B 与 MLN `uni0_2(cb5)` 624B 的前 256B 数值完全一致 → 同一常量 bank、绑定长度差，非编号映射差。
- 证据：`log\HY41F-evidence-20261225-0111-mln-6-1-dffull\`、`…-0112-mln-6-2-beam\`、`…-0113-nvn-6-3-cb6\`；回单 `doc\HY41任务回单\HY41F-第六期结果回单.md`。

## 21. G-buffer 槽位语义（旧项目紫毫 / NVN 侧资料，2026-12-26 查阅）

> 来源：`D:\NX2Harmony\doc-botw\BOTWRecomp鸿蒙G-buffer优化资料整理-2026-12-22.md`、`…\doc-botw\紫毫后端\旷野之息第二后端-紫毫后端-G-buffer分析与优化方案-2026-12-22.md`、`…\紫毫后端\G-buffer热点Shader离线归因-2026-12-23.md`、`…\紫毫后端\旷野之息第二后端-紫毫后端-Step1真实帧分析-2026-12-22.md`、`…\基于totk的botw移植\光照研究\01~06`、`…\基于totk的botw移植\BOTW架构学习\08-着色器与BOTW渲染管线案例.md`。
> ⚠ 这些全部是**旧项目紫毫后端（NVN→Vulkan，旧 NX2Harmony）的 NVN 侧实测/dump**；hash 是 gpuprof 16-hex 体系，与 passdbg FNV 8-hex key 对不上属正常（两边哈希的采样起点偏移/长度不一样，同一个 shader 也算出不同 hash）→ **不能靠 key 去旧 dump 里找对应 shader，要按内容/指令特征匹配**。旧 47 个 GLSL 样本里按内容搜 `0x3d50d0d1` 也未命中，但那只是 top-N 抽样，不能据此断言旧项目没有对应 shader。**只能当 BOTW 的 G-buffer 语义参考，不是 MLN 行为的证据。**

### 槽位与格式（6 色主批次；gpuprof 标 1600×900 是 guest 逻辑尺寸，1080p 档实渲 1920×1080）

| 槽 | 格式 | 内容 |
|---|---|---|
| color0 | RGBA8_UNORM（fmt 37） | 材质 ID / 材质分类：**R 通道 = material ID**（`t_mat.r*255`）；已证实水面=22 |
| color1 | RGBA8_SRGB（fmt 43） | albedo |
| color3 | RGBA8_UNORM（fmt 37） | 世界空间法线 `n*2−1` |
| color5 | B10G11R11_UFLOAT（fmt 122） | HDR 附加材质通道（语义待细查） |
| depth | D32F（fmt 126） | 深度 |
| 槽 2 / 4 | NO VIEW | 槽 1 / 3 的别名槽（同一图像两槽；NVN 路 `exec.c` 的 `pass_dup_null` 置空） |

- 8 色 pass（242 draws）：写 c0,c1,c3 + c7（fs `fd051f…`）或 c5（`50fc37…`），含 R32_FLOAT(100)；半分辨率 6 色 800×450；另有 64×64 / depth-only 等小类。
- 对齐：旧 1080p 6 色主批次 **2049 draws / 25 pass**（帧 3400）↔ 我们 MLN HUD 世界帧 dlog 的 `nc=6 dw=1` 桶 **2026 笔**（前 2600 笔统计）→ 同一套结构。
- 光照是**采样纹理读 G-buffer**（Step1 §4.3：29 组 input-attachment 全 none，不是 subpassLoad）；`p090`（HDR）才是延迟光照/大气合成（9 全屏 draw、EQUAL）。
- G-buffer 被 `split_long_pass` 切片：同套目标被十几个 pass 反复绘制（地形/植被/角色/decal 分批），每切片 store+reload 整套（1080p 一套 41.47 MB）。

### 对上我们的 shader

- **fs `1ad85f81`（draw 686/687）写 c0/c1/c3 = 标准 6 色 G-buffer 材质 shader**（「只画图」，不是光照）。
- `c0 = (0x3d50d0d1 = 0.05098, cb7[35][2], 0, 0)` → 0.05098×255 = **13.0** → **686 的 material ID = 13**（旧资料只证实水面=22，其余枚举未整理）。
- `c3` = 法线编码、`c1` = albedo/粗糙度等 → 与旧资料「c1 albedo / c3 法线」一致。

### 旧项目在 G-buffer 上踩过的坑（→ MLN 侧待对照项，均未验证 MLN）

| 坑 | 旧项目结论 | MLN 侧状态（2026-12-26 仅代码搜过） |
|---|---|---|
| 重复 MRT 槽（c1==c2、c3==c4，同图两槽） | BOTWRecompAndroid「林克剪影、只剩雾」；NVN 路 `exec.c` `pass_dup_null` 按 draw 写掩码保留槽 | `mln_vk.c` 没搜到对应逻辑 → 待查 MLN 遇到同图双槽怎么绑/怎么写回 |
| G-buffer feedback loop（decal 读自己正在写的 G-buffer） | feedback snapshot 12 次/帧、`LARECOMP_FEEDBACK_INPLACE` | mln 里没搜到 feedback/snapshot 处理 → 待查 |
| 材质 ID UNORM8 `trunc` 偏 1 | BOTWRecompAndroid 修复项 | 待查 |
| 1×1 小目标 GPU→CPU 回读 stale | 水黑 / 腿陷地（MacNativeGames #239） | 与 fan 无关，备查 |
| G-buffer 切片 store+reload | 性能账（1080p 9 片 ≈663 MB/帧） | 性能，不影响对错 |

## 22. 第七期「最小正确绘制」A/B 与 G5 合成链定位（实验 0122–0125）

- **onlyfs 阻断（0122）**：b133 `onlyfs` 白名单在 **NVN 与 MLN 两侧均不生效**（NVN `onlyfs 1ad85f81` 前后 mad=2.19，仅 fan 噪声），需主 agent b134 插桩修复；7-3 跳过，其余改用 `skipfs`。
- **NVN (vs,fs) 全量分类（0123）**：`f13307_index.txt` 97p/4821d/**204 fs** → S_geom 105 keys/4139d（p08/10 主几何 + p12–16 阴影）、S_fx 84/602（细分 `fx_g5a` p37–55 = 35/535、`fx_g5b` p56–59 = 16/67、`fx_g4` p17–36 = 11/33、`S_fx_blur` p00–07+p60–81 = 22/67）、S_2d 14/77、未知 3/7。**`1ad85f81` 属 S_geom（p08 写 G-buffer 的物体着色，非光照 pass）**；全表见回单 7-2 附表与 `log\HY41F-7-2-pairs.txt`。
- **NVN 最小可读金样（0123）**：`MIN = skipfs(fx_g4 ∪ fx_g5b ∪ fx_blur ∪ S_2d)` = 63 键，保留 S_geom + `fx_g5a` 必要光照合成；停 `S_fx_light` 或 `fx_g5a` 则 3D 全黑只剩洞口剪影；停 `S_geom_shadow` 上半屏灰白噪点（阴影 depth 依赖）。
- **MLN A/B 与首个不一致组（0124–0125）**：同参数 `MIN` 下 NVN/MLN **mad=85.04 / 92.98% >20**（MLN 满屏黄绿噪点 + 大 fan）；停整组 `S_fx_light` 62 键后两侧收敛到 **mad=5.24 / 8.34%**；继续二分定位 `fx_g5a`（p37–55, 35 键）为首个不一致组，其 18 键子集 `halfA` 停绘即令 MLN 消噪收敛（mean 106.5→8.9）；单 key 影响最大为 **`0f68c27d`**（p43 800x450 6-MRT, 3 draws）与 **`966dae9a`**（p52 1600x900, 3 draws）。另注 b133 MLN 基线存在间歇性黄噪点（0124 mean 106.5 vs 0125 mean 46.5）。
- 结论：用户「fan 像光照」的观感对应 **G5 合成链处理 686 的 G-buffer 时放大/误读**，而非 686 本身是光照 pass；主 agent 优先沿「686 G-buffer → p43/p52 合成」核对 MLN 的 RT/blend/纹理采样。
- 证据：`log\HY41F-evidence-20261226-0122..0125-*`；回单 `doc\HY41任务回单\HY41F-第七期结果回单.md`。

## 23. 第八期 NVN 林克部位 ↔ fs 映射 + GLSL 翻译差异（实验 0130–0132）

- **裁切方法（重要）**：对比林克时用紧裁框 `T=(1400,990,1720,1530)`（320×540），周边框 `M=(1250,850,1850,1650)` 减 T；连拍噪声基线紧裁 mad=5.04 / 8.52% >20，周边 3.81 / 6.74%。
- **8-1 部位映射**：**`1ad85f81` 是林克躯干/双臂/头发/头下部唯一主因**（停后皮肤像素 2189→28，-98.7%；头/短裤/腿/脚/剑鞘/腰带仍在；NVN 上无 fan、无细束）；`fb806e57`=斜挎剑鞘/背带；`72d279c0`=右侧腰包；`65060efc` 林克躯干不变、周边 mad=8.21（噪声 2.16×，353/358 draws 属非蒙皮 VS，属周边遮罩型）；其余 8 个 fs 单停 mad 5.35–7.14 接近噪声，无明确部位缺失。无「整条消失/只剩轮廓」的 fs。
- **8-2 GLSL 路径差异**：NVN 与 MLN 的翻译输出**不逐字节一致**——fs `1ad85f81` 14360B vs 10803B、vs `7324d87d` 81915B vs 59937B；NVN 带 `// pc` 注释与 `CBP` 常量 bank 补丁（binding 23）+ `cbw6/cbrw6`，MLN 无 CBP、`cbr(cb6,...)`×241 直接展开；核心常数 `0x3d50d0d1u` 与 `a6` 蒙皮输入对应。
- **8-3 draw**：13 个蒙皮 VS 共 32 笔全在 p08；躯干 = #384(`0beaa31d`, n=2016) + #385(`7324d87d`, n=8850)，对应 MLN DRAWMIN 686/687。
- **8-4**：停 64 个非林克 S_geom fs 得「林克完整 + 背景清空」紧裁图，洞口石拱/地面因 64 键上限残留。
- 证据：`log\HY41F-evidence-20261226-0130..0132-*`；回单 `doc\HY41任务回单\HY41F-第八期结果回单.md`。

## 24. 新存档位置：用户手测 pass / 林克 fs 功能表（2026-12-26，NVN，实验 0134）

> 来源：用户开着游戏（NVN 后端，新存档位置）用 pass 调试 GUI 逐个关 pass、并在主几何 pass 里逐个关林克的 fs，口述效果。
> **编号对齐**：用户 GUI 看的那帧 = NVN dump **f2200**（134 passes / 4702 draws，本地 `work\cli\p-index-now\f2200_index.txt`；同批设备帧还有 f2166/f2179/f2189/f2313）。**pass 数逐帧漂移**（同位置另一帧 f10736 只有 119 passes、主几何 = p32，2081 draws / 64 fs；f2200 的主几何 = p22，2805 draws / 81 fs）。引用时带帧号，认 shader 用 fs key 前 8 位。

### 24.1 pass → 效果（用户口述，f2200 编号）

| pass | f2200 实际（draws / 输出 / fs） | 用户口述效果 |
|---|---|---|
| p7 | 287d, 64x64, fs 21 个 | 整个天空（关了天空就没了）——像天空 LUT/大气预计算 |
| p22 | 2805d, 1600x900, 7 att + depth, fs 81 个 | 主几何（含林克全部部件） |
| p24 | 1d, 1600x900, fmt 0xa | 石头旁边过渡地面的土坡 |
| p25 | 77d, 1600x900, fs 60f90627+fd051fb1 | 关了地面有些地方变黑（原理没看出来） |
| p26 | 2d, 1600x900, fs 211d31f5+5291d747 | 关了似乎就是夜晚的天空 |
| p28 | 1d, depth only, fs 2be2b4c6 | 雾气遮罩 |
| p30 | 1d, 800x450, fs c93c9179 | 关了 zindex 不正常：上半屏的远处云画到前面 |
| p32 | 135d, depth only 896x896, fs 1f8a373b 等 5 | 树的阴影 + 小灌木本体 |
| p35 | 4d, 800x450, 4 fs | 石头的阴影 |
| p41 | 95d, 200x112, fs 0f2db3c5 | 某种雾气遮罩 |
| p43 | 1d, 200x112, fs 1d3dcff7 | 也是雾气遮罩 |
| p48 | 13d, 200x112, fs 652cca1c | 某种雾气遮罩 |
| p58 | 2d, 800x450, fs a8fe71a6+be21f3bb | 物体表面的光照（石头、树木、林克） |
| p59 | 1d, 800x450, fs 740e3008 | 树木阴影 |
| p64 | 4d, 800x450, 4 fs（0d9a9bac 等） | 整个除了天空都会变黑（应该是遮罩） |
| p81 | 3d, 800x450, 3 fs | 天空变色 |
| p85 | 2d, 800x450, fs 6d5cdfdc+8c62ea01 | 树木石山光照或柔光 |
| p86 | 1d, 1600x900, fs c233c599 | 同 p85？ |
| p93 | 1d, 320x180, fs 17bf3bff | 林克躯干亮度 |
| p116 | 1d, 1600x900, fs a929e75a | 关了画面暂停（冻结） |
| p117 | 1d, 1920x1080, fs 058188a1 | 全屏黑屏只剩 HUD |
| p119 | 3d, 1920x1080, fs d4fa32da | 左上心心 + 上下左右技能提示 + 右下温度盘一部分 |
| p121 | 1d, 1920x1080, fs 10e88719 | 右下角 HUD 的一部分 |
| p127 | 23d, fs 5 个（10e88719, 7d1cb494, bbada1e2 …） | 几乎整个 HUD（左上角 + 右下角） |
| p132 | 20d, fs 5 个（10e88719, 7d1cb494, b17711bd …） | 整个 HUD（左上角 + 右下角全部） |

### 24.2 主几何 pass（f2200 p22）里的林克 fs（用户按 GUI 红条顺序逐个关）

| # | fs key | 效果 | 配的 vs（顶点数） | draws |
|---|---|---|---|---|
| 1 | `1ad85f81` | 躯干和胳膊 | 0beaa31d(2016) + 7324d87d(8850) | 2 |
| 2 | `03a88d65` | 耳朵 | 5630e27c(1482) | 1 |
| 3 | `a9d55e44` | **脸** | f65d0f66(3696) | 1 |
| 4 | `f8c41dd8` | 胸前后一圈跨带 | 0beaa31d(1812) + 8f413222(612) + e894cf34(408) | 3 |
| 5 | `87956ce5` | 腰里的布 | 5630e27c(1398) | 1 |
| 6 | `cdcdd945` | 眼睛 | 033e5a61 ×2（144×2） | 2 |
| 7 | `b00ed895` | 希卡石板的亮灯 | e894cf34(366) | 1 |
| 8 | `72d279c0` | 后腰的装饰 | ba59e0d6(1494+1548) + 8f413222(42) | 3 |
| 9 | `2bae8504` | 整个希卡石板 | e894cf34(1506) | 1 |
| 10 | `9d7eb31a` | 头发 | c0a0418e(4632) + 93704614(1236) + d1a6084b(723) | 3 |
| 11 | `defbf88b` | 短裤 | 5630e27c(1416) | 1 |
| — | `fb806e57` | **树杈（武器）** | ba59e0d6×4(396+1584×3) + 0beaa31d×1(768) | 5 |
| — | `af04e183` | 看不出来（可能当前没装备 → 不可见） | 68a3fa64×2(144+576) | 2 |

- 上表 vs/顶点数取自 f2200 p22，与 f10736 p32 逐项一致（唯一差别：fb806e57 在 f10736 多一笔 ba59e0d6 n=396）。
- **VS 分族**：`5630e27c`→耳朵/腰布/短裤；`0beaa31d`→躯干胳膊+跨带；`7324d87d`→躯干胳膊；`f65d0f66`→脸；`8f413222`→跨带+后腰装饰；`ba59e0d6`→后腰装饰+树杈；`c0a0418e`/`93704614`/`d1a6084b`→头发；`033e5a61`→眼睛；`68a3fa64`→`af04e183`；`e894cf34`→跨带+希卡石板+亮灯（挂在躯干上的刚性小件族）。
- 之前 8-1 的「`fb806e57`=斜挎剑鞘/武器挂件+部分背带」由用户本轮实测更正为：**树杈（武器）**。

## 25. 第九期：树杈 `fb806e57` 断点 + 正面脸 `a9d55e44` 受限项（实验 0136–0138）

- **树杈紧裁框 `(1280,950,1850,1700)`**：NVN `skipfs fb806e57` 后背后斜挎整根树杈消失（0136）。
- **MLN b147 断点（0137）**：HUD 主几何每帧只提交 **2 笔 `fk=fb806e57`**（`ba59e0d6` n=1584 cb6=384B + `0beaa31d` n=768 cb6=5328B）vs NVN f2200 p22 的 **4 笔**（1584×3+768，f10736 另多 396 一笔）；b147 五份相关 GLSL 均 structured（switch=0、`#define fmin min`、cbw=0），be/wm/cm/bl 与正常林克 draw 一致；MLN `skipfs fb806e57` 前后紧裁 mad=5.54、diff 无树杈白块 → **① 少发 2–3 笔 + ③ 已发 2 笔输出空/被剔（或 ④ cb6/深度不可见）**，非 ② 编译失败。FS `discard` 阈值 `cb7[38][1]` 待核。
- **正面脸 `a9d55e44`（0138）**：NVN/MLN 各 1 笔（vs `f65d0f66`, n=3696），MLN dlog 命中、b147 GLSL structured（11788B / 58869B），但脚本输入不支持右摇杆轴无法转正面、且 per-pass PNG 未写出（119 pass 全 missing）→ **层定位待补测**。
- **新增 fs / draw 层**：新位置 f2200 相对旧表新增 19 fs 全属 p7 天空预计算 / p26 夜空；13 个林克 fs 的 (vs,fs,n) 两侧一一对应，MLN 实际少提交 2–3 笔 `fb806e57`；`af04e183` 当前不可见。
- 证据：`log\HY41F-evidence-20261226-0136..0138-*`；回单 `doc\HY41任务回单\HY41F-第九期结果回单.md`。
- **0139/0140 更正（b148/b149，2026-12-26）**：树杈不是少发 draw —— MLN `vk_tex_upload_now` 只传了 mip level 0，fb806e57 采样的 t1/t2（BC1 256x256 L9）非 0 级是未初始化显存；b148 补齐逐级上传后**树杈直接出现**，侧面脸 a9d55e44 也正常（`RSTICK_RIGHT:25` 可脚本转视角）。「少 2–3 笔」是 cross-frame 比较的误判（见 F-035）。

## 26. b150–b152：渲染目标视图 / 数组纹理 / layer·level 切片（实验 0141–0143）

- **b150 探针读数（`work\cli\b150\log_run.txt`）**：`rtstats calls=152282 arrColorSlots=40332 layerView=172071(layerNZ=32463) lvlView=172071 dupPass=4920 depthArr=1312 depthLayer=21394 depthLvl=21394 txbindView=3442064 arrtex=34`；`texskip=0/0/8`。
- **数组纹理（`arrtex`，34 个）**：`1024x1024x83 fmt=0x46`、`512x512x83 0x42`、`128x128x100 0x48`、`64x128x49`、`512x512x8 0x4b/0x49`、`512x512x8 0x25/0x2a`、`896x896x3 0x32`（三级联 shadow）、`448x448x3`、`800x450x2`、多个 `16x16x6/64x64x6` cube、`8x8x8`（LUT：b151 后 `bld_layout` 的 depth=8，layers=1；b150 时按 g32(0x18)=8 当 layers）。b150 这些全部 `use_layers=1`。
- **渲染目标视图**：`rtview` 前 40 个新签名里 `#12` = `8x8 nc=8 c0:3f 8x8L1 sm3/0..0 c1..c7 layer 1..7`（LUT 8 槽逐 layer）；`#22/#23` `1x1 L2 layer 0/1`；`#26..#40` `32x32 L1` 逐 layer 0..14+；普通 pass 多 `sm3/0..0@0`（位被置、值为 0）。shadow 数组 = `896x896x3` 深度，`depthLayer` 2.1–2.3 万次（三级联各层分别渲染）。`dupPass` 4920 → b152 时 4106（同一纹理占多个颜色槽；NVN `pass_dup_null` 按写掩码丢被屏蔽槽，MLN 未做）。
- **b152 切片视图创建（`rt slice view`，共 273 个，前 16 例）**：`0x25 1920x1080L1 lv=0 ly=0`、`0x3f 8x8L1 lv=0 ly=0`（LUT）、`0x25 1x1L2 lv=0 ly=0/1`、`0x1 32x32L1 lv=1..5`、`0x49 32x32L1 lv=0..3`、`0x49 32x32L1 lv=1..3`。b152 `rtstats` 末尾：`calls=138729 arrColorSlots=35897 layerView=154662(layerNZ=28939) dupPass=4106 depthArr=1120 depthLayer=17943 depthLvl=17943 txbindView=2895105 arrtex=34 rtslice=273`。
- **画面（b152）**：纯黑阴影区消失、高草密布（`b152-now.jpeg`）；教堂+高松+岩壁+高草、林克侧背正常（`b152-rot1.jpeg` / `b152-rot1_link.png`）；松林+红土高地+河（`b152-rot2.jpeg`）；死亡之山+城堡+湖+逆光雾（`b152-rot3.jpeg`）。PLUS 暂停菜单袋子页整页正确（`b152-pause.jpeg`）：林克正面立绘（脸/眼/发/胸带/短裤/腿/脚/腰间希卡石板）、树杈图标、文字面板、分类图标；背景纯黑（模糊背景层待查）。
- **待查**：`dupPass`；3D 纹理（8x8x8 LUT 仍建为 2D 单层，`ly>0` 会被钳回 0 —— 只在 `rt slice view` 里出现过 `8x8L1 ly=0` 一次）；采样侧 layer/level 视图；暂停菜单背景模糊层；`maxwell_cb_window`。

## 27. b153：3D 纹理（target 2）清单与切片（实验 0144）

- 探针 `tex3d#N`（`mln_vk.c` `vk_tex_get`，前 24 个）+ `rt slice view` 行改为 `WxHxDLN`（3D 显示 `宽x高x深`）：
  - `tex3d#1 0x3f(vf122 R16G16B16A16_SFLOAT) 8x8x8 L1` — 颜色 LUT（暂停/菜单调色）；同一次 b150 `rtview#12`：`8x8 nc=8 c0..c7 sm3 layer 0..7` = 一个 pass 8 个颜色槽分别画 8 个 z 切片。b153 建出切片视图 `lv=0 ly=0..7`（`rt slice view fmt=0x3f 8x8x8 lv=0 ly=0..7 (#3..#10)`）。
  - `tex3d#2 0x1(vf9 R8G8B8A8_UNORM) 32x32x32 L6`、`tex3d#3 0x49(vf9) 32x32x32 L6` — 体积纹理（mip 1..5 逐切片画：b150 `rtview#26..#40` 32x32 L1 `@1` layer 0..14）。
  - `tex3d#4 0x29(vf97 RGBA16F) 256x32x16 L1` — 天空散射 LUT（tegra.c 注释里那个「3D 纹理按 depth 方向分块」的用例）。
  - `tex3d#5/#6 0x3f 8x8x8 L1` — 更多 8x8 LUT。
- 实现要点：3D 图 `VK_IMAGE_TYPE_3D` + `VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT`；采样主视图 `VK_IMAGE_VIEW_TYPE_3D`（`tx->type==TEXTYPE_3D` 用主视图，2D 采样 3D 纹理取 `vk_tex_slice_view(0, layer_min)`）；渲染/清除走逐 z 的 2D 视图（`baseArrayLayer=z, layerCount=1`）；上传 `lvd=tegra_level.d` 一次 `tegra_deswizzle(..., d=lvd)` + `vkCmdCopyBufferToImage(imageExtent.depth=lvd, layerCount=1)`。
- b153 运行读数（`work\cli\b153\log_run.txt`）：`present#2353 1920x1080 frames=2353 fail=0 texup=1293 texskip=0/0/0 pipes=2150 shaders=331/0 … miss=6687 unsup=0 rss=2563MB`；`rtstats calls=146490 arrColorSlots=33715 layerView=166105(layerNZ=26874) lvlView=166105 dupPass=4923 depthArr=1339 depthLayer=21298 depthLvl=21298 txbindView=3454966 arrtex=34 rtslice=377`。
- 画面：`b153-now/after/rot1.jpeg` 与 b152 一致正常；左下角橙色模糊块是区域名浮字淡入中间帧（6s 后消失）；PLUS 暂停菜单 `b153-pause.jpeg` 与 b152 相同（袋子页正确，背景深黑是 BOTW 物品菜单本来的暗底）。

## 28. 第十期：高原缺草主层、遗迹天蓝缺口与 HUD 时序（实验 0175–0179）

- **8 个真缺 fs 的视觉归属**（0175，NVN 初始台地 `skipfs` 紧裁）：`3604f1a6`（vs `63d532ed`，27 笔）与 `28b4661d`（vs `4337994a`，13 笔）是前景密高草主层，停掉任一个 GL 区 `(300,1150,1400,1750)` 均有 >77% 像素变化 >20；其余 6 个（`e7e2a621 / 8223c936 / 464526fa / a5574c52 / 97f9bd63 / 02d58e39`）full mad 4.26–4.81，仅 1.1–1.26× 噪声（3.81），单停无可见变化。
- **缺草分层**（0176）：MLN 完全缺「密高草叶 + 小白花」两层，三叶草状地被、林克身边零星短草、树/石/水均已有 → 按层验收应盯 `3604f1a6` + `28b4661d` 这两层的提交。
- **色偏纠偏**（0176）：原 SKY 框被 NVN 右上 MONITOR 浮层污染，剔除后干净天空 `(300,400,2800,700)` 两侧亮度差仅 −0.89、MLN 饱和 +2.11；真实色偏在草坡 GRASS（MLN 暗 −11.44、饱和 −1.44）与林克 LINK（暗 −2.22、饱和 −1.83）。林克头 y：NVN 1046 vs MLN 1159（低 113 px ≈ 窗高 7.15%），脚 y 1456 vs 1471。
- **遗迹天蓝缺口**（0177/0178）：NVN 崖体完整；MLN 4 块主缺口 `G1 (1250,600,2150,950)` / `G2 (1450,930,1800,1200)` / `G3 (950,300,1300,650)` / `G4 (2100,650,2450,1000)` + 底部青绿块。本期 `passdump/pullpng` 可用：`f2655` 的 `p165–p221` 近全黑（mean≈1.7，疑 HDR 附件不导出），终段 `p230`（450×800，mean=105.9，blue%=53.05%）已含同形缺口；12 个地形 fs 单停均不收敛 → **第一个出错层未定位**，候选为 p165 深度/法线/MRT 通道或 p230 合成输入。
- **遗迹 HUD 时序**（0178）：MLN 30 s 黑屏加载无 HUD，60 s 起血心/希卡石板/小地图全出现、90 s 保持 → 此前「无 HUD」是拍早了，证伪 0170 的推测。
- **巡游**（0179，部分）：MLN 日志已存 508 MB；`RSTICK_RIGHT` 致 app 退出、按钮 input 卡死，360° 巡游未完成，仅两张基线图无密高草，标待复测。
- 证据：`log\HY41F-evidence-20261226-0175..0179-*`；回单 `doc\HY41任务回单\HY41F-第十期结果回单.md`；脚本 `log\HY41F-10-5-quant.py`。

## 29. fs key 说明总表（整合：NVN 高原手测 + 既有全部 shader 说明，2026-12-26 晚）

> **运行时数据源**：`tools\shader_notes.csv`（列：`fs_key,说明,来源`；共 120 行 / 107 个 key）。pass 调试器启动时读取它，鼠标悬停 shader 方块显示该 key 的全部行（有几次测试记录就同时显示几条；没有记录的 key 不弹提示）。新增/修正说明直接改 CSV（一行一条记录，同一 `fs_key` 可多行），不用改代码。
> 本表由 CSV 生成，与 CSV 内容一致。来源：用户 2026-12-26 晚 NVN 高原手工测层口述（A 组原文，`？` 为未完全确定；`c93c9179-c0` 按原文记为 `c93c9179`）＋ 本文件既有各节（§2、§10–§16、§18、§22、§23、§24、§28）。
> 注：pass 级手测说明仍留在 §24.1（f2200 编号；pass 编号逐帧漂移，不并入按 key 的悬停提示）。

### A. NVN 高原场景（用户 2026-12-26 晚手工测层）

| fs key | 说明 | 来源 |
|---|---|---|
| `cd4b5975` | 远处的树林 | 2026-12-26 用户NVN高原手测 |
| `1f8a373b` | 中等近距离的树的叶子 | 2026-12-26 用户NVN高原手测 |
| `1f8a373b` | p08 主几何 / p15 阴影共用；p32 树影+小灌木 | §15/§24.1 旧记录 |
| `d76d67d0` | 远处的阴影 | 2026-12-26 用户NVN高原手测 |
| `56094424` | 近处的石头 | 2026-12-26 用户NVN高原手测 |
| `40a886c4` | 远处的山体 | 2026-12-26 用户NVN高原手测 |
| `c275cf2a` | 远处未知物体 | 2026-12-26 用户NVN高原手测 |
| `d62e0f28` | 近处地面？ | 2026-12-26 用户NVN高原手测 |
| `58287608` | 远处的山体 | 2026-12-26 用户NVN高原手测 |
| `3c36bf2a` | 最远的山体 | 2026-12-26 用户NVN高原手测 |
| `3c36bf2a` | p08 遮挡/洞壁批次，停绘露窗 | §15 旧记录 |
| `0f502061` | 最远的山体 | 2026-12-26 用户NVN高原手测 |
| `388ac749` | 最远的山体 | 2026-12-26 用户NVN高原手测 |
| `8d31e303` | 远处的地面 | 2026-12-26 用户NVN高原手测 |
| `0b135b39` | 远处的山体 | 2026-12-26 用户NVN高原手测 |
| `ea9dd61d` | 最远的山体 | 2026-12-26 用户NVN高原手测 |
| `e06c1d47` | 近处的草 | 2026-12-26 用户NVN高原手测 |
| `ecdd46b6` | 远处树的光影，关了变黑 | 2026-12-26 用户NVN高原手测 |
| `9fa04516` | 中等近距离的树的光影，关了变黑 | 2026-12-26 用户NVN高原手测 |
| `70b4b629` | 远处的地面 | 2026-12-26 用户NVN高原手测 |
| `59bd3cfd` | 近处地面的草皮 | 2026-12-26 用户NVN高原手测 |
| `12830618` | 近处地上的草皮 | 2026-12-26 用户NVN高原手测 |
| `60f90627` | 近处地面贴图 | 2026-12-26 用户NVN高原手测 |
| `60f90627` | p25，停绘部分地面变黑 | §24.1 旧记录 |
| `211d31f5` | 天空不含云 | 2026-12-26 用户NVN高原手测 |
| `211d31f5` | p26，停绘似变夜空 | §24.1 旧记录 |
| `2be2b4c6` | 侧入的光线？ | 2026-12-26 用户NVN高原手测 |
| `2be2b4c6` | p28 雾气遮罩 | §24.1 旧记录 |
| `c93c9179` | 雾气还有光的 pass？（原文 c93c9179-c0） | 2026-12-26 用户NVN高原手测 |
| `c93c9179` | p30 800x450，停绘远处云错层到前面 | §24.1 旧记录 |
| `9f7e15ce` | 林克影子 | 2026-12-26 用户NVN高原手测 |
| `9f7e15ce` | p15 896x896 阴影贴图主体，停绘暗部消失/变平亮 | §15 旧记录 |
| `26de54d8` | 林克一部分影子 | 2026-12-26 用户NVN高原手测 |
| `0f2db3c5` | 中等距离雾？ | 2026-12-26 用户NVN高原手测 |
| `0f2db3c5` | p20/p23 200x112 小 RT 雾气遮罩 | §24.1 旧记录 |
| `652cca1c` | 中等和远距离雾？ | 2026-12-26 用户NVN高原手测 |
| `652cca1c` | p48 200x112 雾气遮罩 | §24.1 旧记录 |
| `be21f3bb` | 近处含林克的光 | 2026-12-26 用户NVN高原手测 |
| `be21f3bb` | p58 物体表面光照 | §24.1 旧记录 |
| `b481157a` | 疑似远近地面遮罩 | 2026-12-26 用户NVN高原手测 |
| `0d9a9bac` | 疑似远近树灌木遮罩 | 2026-12-26 用户NVN高原手测 |
| `0d9a9bac` | p64，停绘除天空全黑 | §24.1 旧记录 |
| `0f68c27d` | 疑似林克含武器遮罩 | 2026-12-26 用户NVN高原手测 |
| `0f68c27d` | G5 合成 p43，影响最大的 key 之一 | §22 旧记录 |
| `5b0d2fcc` | 疑似水体有关的遮罩（用户 2026-12-28 MLN 手测；待确认） | 2026-12-28 用户MLN手测 |
| `5b0d2fcc` | 全屏单采样拷贝：t0（UV=v2.zw/w）写入 c1/c2/c3（同值），c0 常数 (1,0,0,1)、c4=0；NVN p49 / MLN p91 800x450 6-MRT 光照组第 4 笔（vs 346d92ed，与 b481157a/0d9a9bac/0f68c27d 同组） | §29/2026-12-28 离线 GLSL 判读 |
| `50fc37ed` | 远处的水面 | 2026-12-26 用户NVN高原手测 |
| `50fc37ed` | p44 1600x900 二次全屏/掩码 | §15 旧记录 |
| `50fc37ed` | 2026-12-28 用户 MLN 手测复核：p208（G-buffer 7-MRT pass）其余 4 个 fs 全关后露出的水面波纹就是它（再关就彻底没水）→ 确认是水体表面 G-buffer 材质 | 2026-12-28 用户MLN手测 |
| `b89725d0` | 与 `50fc37ed` 同族 G-buffer 材质片元（10 个 sampler；输出 c0/c1/c3/c5）；NVN f5157 p46 / MLN f3250 p80 尾部 1 笔（vs e8c8fa8b，count 522） | §29/2026-12-28 离线 GLSL 判读 |
| `656e8634` | 与 `50fc37ed` 同族 G-buffer 材质片元（10 个 sampler；输出 c0/c1/c3/c5）；同 pass 尾 1 笔（vs 76a68e1f，count 594） | §29/2026-12-28 离线 GLSL 判读 |
| `bffcab35` | 分不清楚是太阳还是月亮 | 2026-12-26 用户NVN高原手测 |
| `556d06cb` | 天空某层 | 2026-12-26 用户NVN高原手测 |
| `1517a78e` | 一部分游云 | 2026-12-26 用户NVN高原手测 |
| `6de943d2` | 远处地上山间的雾气 | 2026-12-26 用户NVN高原手测 |
| `4995c8d1` | 地平线山间一部分雾气 | 2026-12-26 用户NVN高原手测 |

### B. 旧 3D 场景 / G5 合成记录

| fs key | 说明 | 来源 |
|---|---|---|
| `65060efc` | 主环境/洞窟几何主体（p08；停绘洞壁大块消失） | §15 |
| `769c4581` | 阴影贴图 896x896（p15；单停无明显变化，待复测） | §15 |
| `477912f7` | 主几何批 1（p08；单停无肉眼可辨变化） | §15/§15补 |
| `2292aa78` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `51dac6ea` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `5f131055` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `b356096b` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `80c9a5f7` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `30571617` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `69c0a04e` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `389c139e` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `140f279b` | 主几何批（p08；单停无肉眼可辨变化，待复测） | §15补 |
| `966dae9a` | G5 合成 p52 1600x900（3 draws；影响最大的 key 之一） | §22 |

### C. 林克部位（用户 2026-12-26 手测，f2200 p22）

| fs key | 说明 | 来源 |
|---|---|---|
| `1ad85f81` | 林克躯干和胳膊（G-buffer 材质 FS；fan/花屏主因 key） | §24.2/§18/§22 |
| `03a88d65` | 林克耳朵 | §24.2 |
| `a9d55e44` | 林克脸 | §24.2 |
| `f8c41dd8` | 林克胸前后一圈跨带 | §24.2 |
| `87956ce5` | 林克腰里的布 | §24.2 |
| `cdcdd945` | 林克眼睛 | §24.2 |
| `b00ed895` | 希卡石板的亮灯 | §24.2 |
| `72d279c0` | 林克后腰的装饰（右侧腰包） | §24.2/§23 |
| `2bae8504` | 整个希卡石板 | §24.2 |
| `9d7eb31a` | 林克头发 | §24.2 |
| `defbf88b` | 林克短裤 | §24.2 |
| `fb806e57` | 林克树杈（武器） | §24.2 |
| `af04e183` | 看不出来（可能当前没装备/不可见） | §24.2 |

### D. 高原缺草 8 个真缺候选

| fs key | 说明 | 来源 |
|---|---|---|
| `3604f1a6` | 前景密高草主层（vs 63d532ed，27 笔；MLN 高原真缺） | §28 |
| `28b4661d` | 前景密高草主层（vs 4337994a，13 笔；MLN 高原真缺） | §28 |
| `e7e2a621` | 高原缺草真缺候选之一（NVN 单停无可见变化） | §28 |
| `8223c936` | 高原缺草真缺候选之一（p71；NVN 单停无可见变化） | §28/0146 |
| `464526fa` | 高原缺草真缺候选之一（p88；NVN 单停无可见变化） | §28/0146 |
| `a5574c52` | 高原缺草真缺候选之一（NVN 单停无可见变化） | §28 |
| `97f9bd63` | 高原缺草真缺候选之一（NVN 单停无可见变化） | §28 |
| `02d58e39` | 高原缺草真缺候选之一（NVN 单停无可见变化） | §28 |

### E. UI / 后处理 / 阴影与背景链（标题页、读档、HUD、暂停、地图）

| fs key | 说明 | 来源 |
|---|---|---|
| `d4fa32da` | 纯色填充/铺底遮罩（标题底/读档黑底/暂停压暗/HUD 底） | §2/§10/§12/§13 |
| `10e88719` | 带纹理全屏 quad（标题主视觉叠加/菜单与暂停物品图标） | §2/§13 |
| `28d0b545` | 菜单/地图文字字形（标题、暂停、地图；tips 标题「准星的操作」） | §2/§11/§13/§16 |
| `6ab0603d` | 柔化/虚化叠加（同 fs 3 连；底条/说明框） | §2/§12/§13 |
| `90b79e85` | 最终合成 blit 输出到 present 纹理（停绘画面冻结） | §2/§12/§13 |
| `b7025e45` | 小分辨率后处理链第 1 段：雾/柔化起始级 | §2 |
| `b7e3b40e` | 小分辨率后处理链第 2 段：主视觉雾/光晕扩散层 | §2 |
| `5933cc72` | 小分辨率后处理链第 3 段：细节/锐化级 | §2 |
| `9b989759` | 读档选中存档条高亮描边/发光框；地图当前位置框区（轻微） | §10/§16 |
| `0f2cfdd5` | 读档选中框极淡描边/高光微层 | §10 |
| `855eae4f` | 读档空存档槽底框/暗条层 | §10 |
| `c9463038` | 读档选中框/空槽辅助底色微层（HUD/暂停也出现，待复测） | §10/§12/§13 |
| `058188a1` | 3D 主画面合成输出（停绘 3D 整屏黑，仅 HUD 保留） | §12 |
| `26825bdc` | HUD 小图标底格 96x96（单停无可辨变化） | §12 |
| `7d1cb494` | tips/HUD/暂停 2D 层（单停无稳定可辨变化，待复测） | §11/§12/§13 |
| `bbada1e2` | HUD/暂停 2D 层（单停无稳定可辨变化，待复测） | §12/§13 |
| `b17711bd` | HUD 2D 层（p92–95 出现，待复测） | §12 |
| `d1d87dfe` | HUD 2D 层（p92–95 出现，待复测） | §12 |
| `95c8f6c3` | 暂停/地图 200x40→100x20 小链 blit（底部按键提示模糊链） | §13/§16 |
| `b38c69ee` | 暂停菜单/地图页出现（单停无稳定可辨变化，待复测） | §13/§16 |
| `690951bd` | 暂停菜单出现（单停无稳定可辨变化，待复测） | §13 |
| `7dec6d7d` | 暂停菜单出现（单停无稳定可辨变化，待复测） | §13 |
| `070708be` | 地图页专属 key（单停无稳定可辨变化，待复测） | §16 |
| `30ecfb2a` | 地图页专属 key（单停无稳定可辨变化，待复测） | §16 |
| `3911f651` | 地图页专属 key（待复测） | §16 |
| `3ba8b9d7` | 地图页专属 key（待复测） | §16 |
| `788c13ca` | 地图页专属 key（p0，待复测） | §16 |
| `e91b1fb6` | 地图页专属 key（待复测） | §16 |
| `134b2ad2` | 暂停菜单背景模糊降采样链 | §13/§14 |
| `adf7acdf` | 暂停菜单背景模糊降采样链 | §13/§14 |
| `11eb9273` | 暂停菜单背景模糊降采样链 | §13/§14 |
| `17bf3bff` | 暂停菜单背景模糊降采样链 | §13/§14 |
| `76d0ca92` | 暂停菜单背景模糊降采样链 | §13/§14 |
| `c602d85d` | 暂停菜单背景模糊降采样链 | §13/§14 |
| `02d13d37` | 暂停菜单背景模糊链/装饰（待复测） | §13 |

## 30. 第十一期：存档 2–5 视觉基线、遗迹缺口 b205 复核、中景地面量化（实验 0196–0201）

- **存档 2–5 缺陷清单**（全窗 `W=(290,180,2838,1760)`，均先 `shot` 读档列表确认 5 条未变）：
  - 存档 2（初始台地自动，白天晴）：近景高草/小白花 MLN **有**；中景成片灰白/天蓝破块与碎片（MID mad=21.07/66.50%）；`90b79e85` 横幅 70 s 仍在 MLN、NVN 已消失 → 与存档 1 同问题。
  - 存档 3（初始台地自动，洞内）：洞内主体一致，洞口外与右侧地面灰白/天蓝破块、高草退化为矮灌木、红字横幅残留（CAVE mad=13.58/23.77%）→ 同问题、较轻。
  - 存档 4（时光之神殿遗迹）：缺口 + 密高草/小白花整层缺失 + 红字横幅残留，全窗 mad=20.51/55.24%、饱和 −16.97 → 同问题最严重存档；HUD 70 s 已全（与 0178 一致）。
  - 存档 5（复苏神庙室内）：三尊神像与地面雕刻基本对应，仅轻微偏亮/光斑与提示条差异（全窗 mad=7.41/15.33%）→ 室内不显现植被/远山问题。
- **遗迹天蓝缺口 b205 复核**（0200）：缺口仍与第十期同形（总框 `(950,300,2450,1200)`，bluegrey=38.75%）。停天空 `211d31f5` 后周围天空变棕灰但**缺口依旧天蓝**、停雾 3 key / 山体 8 key / `70b4b629` / `60f90627` / `8d31e303` 均不消缺口 → 排除这些 key 为缺口蓝色来源；缺口显示的是非 `211d31f5` 的另一层蓝（疑似 clear color / `50fc37ed` 水域 / 另一背景 pass），形态为崖面/地形未覆盖。
- **中景地面量化**（0201）：NVN 分层绿色丘陵草场 vs MLN 蓝色水域带 + 淡绿平坦草地；去雾后细节量接近（MID 66.47 vs 64.89），但两侧仍 mad=21.84/52.38% >20 → **不是雾挡着，是地面层/着色本身不同**（指向 `d62e0f28` 与 `50fc37ed` 层序/着色）。
- 证据：`log\HY41F-evidence-20261227-0196..0201-*`；脚本 `log\HY41F-11-analyze.py`；回单 `doc\HY41任务回单\HY41F-第十一期结果回单.md`。

## 31. 第十二期：蓝源组合隔离 / 存档 1·2 草 program 对照 / 破块归因 / 横幅 key（实验 0202–0205）

- **遗迹缺口蓝源**（0202）：停 `50fc37ed`（mad 4.83）、`211d31f5,50fc37ed`（7.98，天空变棕灰但缺口仍蓝）、`211d31f5+雾3`（20.87，天空黑灰缺口仍蓝灰）→ 蓝源非 `211d31f5` 天空、非 `50fc37ed` 水域、非雾 3 key；指向清屏色或其它背景层，形态仍是崖面未覆盖。
- **存档 1 vs 2 草 program**（0203）：`WATCH_FK=3604f1a6,28b4661d,e06c1d47` 下两存档 `wkprog` 各 15 行完全一致，但存档 1 `wbind=8 wdraw=14213` 且两草 key `fkwatch=0`；存档 2 `wbind=24 wdraw=44867` 且 `3604f1a6`×27、`28b4661d`×19 → 存档 2 高草确由这两个 fs 绘制，存档 1 问题在提交层（游戏未 bind/draw），非 shader 编译。
- **破块归因**（0204）：存档 4 停 `d62e0f28` 缺口不变；存档 2 单 key 差异与 `restored` 噪声同级（云动 mad≈12）；存档 3 组合停 `d62e0f28+8山体key` 后洞口外灰白破块仍在 → 2/3/4 破块不能简单归因于 `d62e0f28` 少画露底。
- **横幅**（0205）：存档 2 70 s 在 / 100 s 消失，存档 4 60 s 白字 / 70 s 红字 / 100 s 消失 → MLN 淡出慢（比 NVN 晚约 30 s），非不消失；60 s 横幅仍在时 `skipfs 90b79e85` 横幅完整（mad 1.05）→ 进游戏区域名横幅**不是 `90b79e85`**，具体 key 待复测。
- 证据：`log\HY41F-evidence-20261227-0202..0205-*`；脚本 `log\HY41F-12-analyze.py`、`log\HY41F-12-2-watchfk.py`；回单 `doc\HY41任务回单\HY41F-第十二期结果回单.md`。

## 32. 第十三期：四角度补全 / 存档 2 雾带主 key / 岩拱与洞口苔蔓原分辨率（实验 0222–0225）

> 派单原定 0217 起，因主 agent 占用 0218–0221，本轮顺延 **0222–0225**；证据目录同级顺延。

- **四角度补全**（0222，S-045 协议 NVN step30 / MLN step20，导航 `DOWN:2,WAIT:50`）：slot1/3/4 各 4 角度双侧对齐良好；MLN 横幅残留、云更多，slot3 洞内偏暗，slot4 a180/a270 太阳侧云雾差异大（非角度错位）。**0221 林克残影复核**：slot4 MLN a270 同坐标裁图未见绿色半透明残影，仅高草遮挡+偏暗 → 0221 残影非稳定必现，属瞬时帧态。
- **存档 2 雾带**（0223，`FOG=(1000,650,2200,980)`）：NVN 停 **`c93c9179`** 后雾带完全消失、火山口橙红发光（mad 10.80 / 22.64% >20）→ 主雾带 shader；`0f2db3c5`/`652cca1c` 为远山雾化/染色辅层（7.73/7.22，mean −3.44/−2.59）；其余 5 个候选近噪声。MLN 同框山体对比更硬、雾带明显更弱 → 用户反馈①属实。
- **存档 2 岩拱/远景**（0224）：a180 岩壁+树冠 `(1500,300,2700,1200)` MLN 均值反高 +11.40（岩壁暗蓝灰但树冠稀疏透亮、前草更亮），非整体偏暗；a0 远景山坡 `(900,550,2300,1050)` mad 7.95/12.35%，阴影无明显缺失。
- **洞口苔蔓**（0225）：澄清 slot5 为复苏神庙室内（三尊神像、无洞口苔蔓），**洞口垂挂苔蔓在 slot3（12/24 05:19 洞内视角）**；slot3 a0 `(750,380,1400,950)` NVN 亮黄绿细密半透明、背景树/天空清晰透出，MLN 暗绿偏不透明整片（mean −12.69、P50 −18.56、mad 15.21/29.32%）→ 用户反馈③属实；slot5 室内两侧基本一致（mad 8.22/6.05）。
- 证据：`log\HY41F-evidence-20261227-0222..0225-*`；脚本 `log\HY41F-13-session.ps1`、`HY41F-13-contact.py`、`HY41F-13-analyze.py`；回单 `doc\HY41任务回单\HY41F-第十三期结果回单.md`。

## 33. 第十四期：苔蔓 `be21f3bb` 双侧同 key、岩壁/树冠组级、蓝带未复现、帧率 9.40×（实验 0229–0232）

- **苔蔓主 key**（0229，slot3 MOSS `(1450,380,1900,900)`）：212 key 分 4 组 + 二分锁定 **`be21f3bb`** —— NVN 单停 leaf 1.15→0.14（亮黄白绿苔蔓全消），MLN 同停 leaf 1.01→0.05（同等消失）；两侧索引 pass（NVN p37 / MLN b221 p56）附件与 draw 行**逐字一致**（800x450 `0x25/vk37` + depth `vk125`，`vs 0c467979`，`blend 0x0 cm 0xf count 3`）→ MLN 苔蔓暗绿偏不透明（0225）属输入纹理/采样器/uniform 或下游合成差异，非提交问题。`b481157a` 为洞口右侧岩壁 key（非苔蔓）。
- **a180 岩壁/树冠**（0230）：NVN/MLN g1 停后两框全黑（主几何/树冠基底），g2 停后岩壁蓝灰阴影消失变亮灰白（NVN ROCK mad 26.32、MLN 22.51，两侧同向）；单 key 受云影噪声未稳定分离，如实标。
- **蓝带与横幅**（0231）：b221 slot4 a270 **蓝带未复现**（未做逐槽 attctl）；横幅时序 slot4 NVN ≤60 s 已无、MLN 60–100 s 可见、~110 s 消失（晚 ≥50 s，支持时间膨胀）。
- **帧率基线**（0232）：`measure_rate.ps1` 自检 PASS，MLN **2.963 fps** vs NVN **27.864 fps**（**9.40×**，`log\review-d8df0be\rate-*.json`）→ 确认 0227 的 ~3 fps 为稳态，定量解释横幅/云/UI 时间轴差异。
- 证据：`log\HY41F-evidence-20261228-0229..0231-*`、`log\review-d8df0be\rate-*.json`；回单 `doc\HY41任务回单\HY41F-第十四期结果回单.md`。

## 34. 第十五期：第二组 6 槽 × 四角度 NVN/MLN 全面对照（实验 0241–0246）

- 对象：`group2` 存档点（用户手打 6 槽，本地 `temp\save\save_0`，设备 `saves` 已确认 20 files slots[0..5]）；b223 patch 3000025；实验号因主 agent 占 0239/0240 顺延 **0241–0246**。
- 读档列表槽位：1 2026/1/25 00:20 初始之塔（高台石拱+远山火山）、2 00:16 初始台地（灰石平地+绿丘）、3 00:13 时光之神殿遗迹（高草坡+废墟石墙）、4 00:12 初始台地（松树林+岩壁+高草）、5 2026/1/23 16:32 遗迹（岩石斜坡+草坡）、6 2026/1/23 05:06 遗迹（**水潭+岩壁+草坡**）。
- 四角度 mad/frac>20（NVN vs MLN，960×540 灰度）：s1 7.37/15.32/31.57/27.58；s2 7.90/11.66/16.97/23.62（最一致）；s3 23.68/47.87/46.74/36.35（**最重：MLN 高草暗绿成片不透光**）；s4 20.49/28.10/21.00/44.36（a270 岩壁深黑/前草暗绿）；s5 10.53/22.09/35.87/43.51（岩坡阴影重）；s6 17.68/28.21/23.06/25.13（**唯一水面槽：MLN 水面偏白灰、反射波纹弱**）。
- **残影**：6 槽 × a90/a180/a270 的 t1 瞬时图均未发现不跟转旧画面/林克残影/图层滞留；t1 mad 升高（s1 a180 NVN 15.88、s4 a270 ~10）目视均为正常旋转尾帧/草叶摆动。
- UI 序列：slot1 NVN 进档 0–~10 s 15 张（`0241-s1\ui\`）见米色加载条→黑屏白进度条→画面淡入，未见 6 点交替指示器，区域名横幅未捕获完整淡入淡出。
- **优先修前 3**：① 植被暗绿不透光（s3 最重，与 `be21f3bb` 800x450 合成链/高草提交同向）；② 水面偏白灰缺反射（s6，查 `50fc37ed` 采样与光照）；③ 远山雾弱+岩壁阴影偏重（与 `c93c9179`/0238 雾链 cb3 动态参数同向）。
- 证据：`log\HY41F-evidence-20261228-0241..0246-s1..s6\`；脚本 `log\HY41F-15-session.ps1`、`HY41F-15-analyze.py`；回单 `doc\HY41任务回单\HY41F-第十五期结果回单.md`。

## 35. 第十六期：b246（patch 3000045）实机验证——高草改善、主水面仍未恢复（实验 0269–0277）

- T0：授权推送预构建 b246 HQF（5,602,394 B，sha256 `23eceb462ce7bbf4...`），`bm quickfix -q` 由 3000044 → **3000045**，`[nx2m] runtime build Dec 26 2026 14:03:00`、`shims=197/196`；未改 C/未 rebuild/未推其他包。
- T1（0269，P0）slot6 水潭：`verify_slot6.py` 一轮完成；a0/a90/a180/a270 vs 0246 NVN mad 17.09/28.46/24.50/25.48，**a0 仍干河床、a90/a270 无水面、灰白横带仍在 → b246 未修复主水面**。`b246_depth_feedback.txt` 0 行；`003bf0cb` 的 `dfskb` 761 行 per-submit，完整 dfsk #1–#6（n=96 inst=1 flags=2 vs=36ee07000 fs=36ee07f00 rt 1600x900 dsf=7e，fstex[4]=fmt5 1600x900 / fstex[5]=fmt25 800x450 轮转 / fstex[6]=fmt34 1600x900）→ 持续提交、绑定正常，需查深度输入/着色与下游合成（勿用 `916ac5ca` 当主水面）。
- T2（0270–0275）group2 六槽四角度（b246 MLN vs 第十五期 NVN mad / vs b223 旧 MLN mad）：s1 4.88–20.76 (2.27)、s2 6.51–16.69 (5.39)、s3 7.59–16.84 (11.64–21.38)、s4 9.89–27.91 (8.92–11.30)、s5 7.17–19.53 (14.12)、s6 11.18–28.63 (3.19 / a270 24.27)。**核心正向收益：slot3/4/5 高草由暗绿浓密变亮黄绿透光（s3 vs NVN 25.34→11.39、27.05→16.82）**；slot6 水面仍缺且 a270 出现一次整体暗化（T1 同包 a270 正常，瞬时未收敛）；六槽稳态图无残影。
- T3（0276）第一组 NVN slot2/5 四角度补拍完成（指南针 90° 步进核对通过），补齐 0223/0225 的 a90/a270 缺口；T4（0277）第一组五槽 b246 MLN 四角度 vs b223 旧 MLN mad 仅 2.77–9.98 → **b246 改善集中在第二组场景，第一组基本未变**；slot2 雾弱/草暗绿、slot3 苔蔓同态、slot4 蓝块与残影未复现、slot5 室内一致。
- 优先修前 3：① slot6 `003bf0cb` 主水面深度着色/输入纹理与下游合成（T1 `depth-feedback` 0 行 vs T2 48 行）；② 槽4/5/6 a270 暗部/阴影偏重与旋转后瞬时未收敛（0230 g2 链）；③ 远山雾弱（`c93c9179`）+ 用户 0264–0266 模糊特效家族缺失/云影未绘制（按 0265 A/B 与 0266「冻结静帧→静态模糊」口径另取证）。
- 实验号因主线占 0264–0268 顺延 **0269–0277**；证据 `log\HY41F-evidence-20261228-0269..0277-*`；指标 `work\cli\b246\next_phase_b246\metrics.csv`；脚本 `log\HY41F-16-compare.py`、`HY41F-16-t4.py`；回单 `doc\HY41任务回单\HY41F-第十六期结果回单.md`。

## 36. 水潭水体补记：用户 MLN 手测（p208 四 fs 全关露波纹=50fc37ed）+ `5b0d2fcc` 疑似水体遮罩（实验 0278，2026-12-28）

- **用户 MLN 手测（slot6，b246，实时 pass 列表 p208，1600x900，draws=159）**：该 pass 附件 `c0 ser22 0x25 / c1,c2 ser20 0x38 / c3,c4 ser21 0x25 / c5 ser18 0x3f vk122 / c7 ser23 0xa vk100 / depth ser19 vk126`（fs 摘要只列 `50fc37ed b89725d0 656e8634`）。把该 pass 的 4 个非 `50fc37ed` shader 全关（**必须 4 个全关**）→ 能看到水面波纹；4 个全关 + 再关 `50fc37ed` → 彻底无水 ⇒ 波纹来自 `50fc37ed`（=水面/水体表面 G-buffer 材质，与「远处的水面/水域」旧备注一致）。用户怀疑“zindex（层序/深度）”问题。
- **离线复核（实验 0278）**：
  1. NVN `f5157` p46（154 draws）与 MLN `f3250` p80（154 draws）**同构同序**：`50fc37ed`×152 → 尾随 `b89725d0`×1（vs e8c8fa8b，522）→ `656e8634`×1（vs 76a68e1f，594）→ 提交顺序两侧一致，不是 MLN 重排。p208 的 159 draws 比 f3250 多 5 笔（多出的 draw 待查）。
  2. `50fc37ed` 深度状态两侧一致：MLN dfsk（0235）`dt=1 dw=1 dfn=4 cull=2 poly=2 wm=f,f,0,f,0,f,0,0`；NVN（`HY41F-5-3-nvn-1800.log` L2811238）`ds 010104 poly 0201 chmask 00f0f0ff`。
  3. 设备 `build/glsl` 判读：`b89725d0_fs` / `656e8634_fs` 与 `50fc37ed` 同族 G-buffer 材质 uber（10 sampler；输出 c0/c1/c3/c5），非全屏。
  4. 推论：水面本身能 rasterize；缺水性 = 同 pass 后画的 4 个材质 draw 在 MLN 盖住了水面像素（NVN 里应被水面写入的深度拒绝）。待办：拿到 4 个 key 的名单 → dfsk 对 NVN（dt/dw/func、depth 绑定、VS 深度）。
- **`5b0d2fcc`（用户新怀疑：和水体有关的遮罩）**：GLSL（设备 `build/glsl/5b0d2fcc_fs.glsl`，106 行）为**全屏单采样拷贝**：t0 采样（UV=v2.zw/w）写入 c1/c2/c3（同值），c0 常数 (1,0,0,1)、c4=0；位于 MLN p91 / NVN p49（`b481157a/0d9a9bac/0f68c27d` 同组第 4 笔，vs 346d92ed，800x450 6-MRT 光照 pass 组）。已写入 `tools\shader_notes.csv` 与 §29 A 表。

## 37. passdbg no-pass 桶（b266）

- 无 open pass 的 draw 以前不进 dump（GUI 也看不到），b266 起记入独立桶，index.txt 末尾输出 `pass 65535: N draws (no-pass)`，botw-native.log 追加 `passdbg nopass: frame F draws=N`。实测 title / 游戏内 / +菜单三帧 N=0（详见实验记录 0288）：目前没有发现无 pass 的 draw；关掉 11 个 fs 后仍见林克是因为 p8 主场景等 pass 的 fs 未列入 skipfs。

## 38. +菜单角色层 pass10（9 笔全屏 1920x1080）：用户 NVN 手测 6 个 fs 关掉后林克部件变黑（疑遮罩）（2026-12-28）

- 帧 f6299（b266 mln +菜单，88 pass / 673 draws）pass 10 = 9 draws，`c0: ser 3 1920x1080 nvnfmt 0x3f vk 122`（RGBA16F）+ `depth: ser 10 1920x1080 vk 125`，9 笔全部全屏 count 3：
  - vs 96dce16e fs 2be2b4c6 blend 0x0
  - vs 96f9c3f2 fs a7386a4e ×2（blend 0x1）
  - vs 2eedb0dd fs 21d43f8a / 7b3b76c1 / a9b70a05（blend 0x1）
  - vs 2eedb0dd fs 02d13d37 / 11719fab / 3f92adbc（blend 0x0）
- 用户 NVN 手测（逐个关 fs）：
  | fs | 关掉后 |
  |---|---|
  | 21d43f8a | 林克内裤、手持武器变黑 |
  | 7b3b76c1 | 林克腰带的铜头等变黑 |
  | a9b70a05 | 希卡石板后盖变黑（纹理还在） |
  | 02d13d37 | 林克头发变黑 |
  | 11719fab | 林克躯干变黑 |
  | 3f92adbc | 林克眼睛变黑 |
- 推测：同一套（vs 2eedb0dd）角色材质分层遮罩/层叠，关掉对应层后部件失去遮罩→变黑。已记 tools\shader_notes.csv。

## 39. 排除：134b2ad2 / adf7acdf / 11eb9273 / 76d0ca92 / 17bf3bff 与读档背景模糊无关（2026-12-28 用户手测）

- 用户手测：这 5 个 fs 全部停掉，**不影响读档背景模糊** ⇒ 排除出读档模糊链候选。
- 离线核对（MLN f6299 +菜单帧）：它们组成 **3D 场景 mip 链**，pass 11–24：134b2ad2（1920x1080→960x540）→ adf7acdf（→480x272，c0/c1 双附件）→ 240x136 / 120x68 / 60x34 / 30x17 各一组（11eb9273 降采样 / 76d0ca92 / 17bf3bff），全部 RGBA16F 0x3f + blend 0xfe，vs e273a0ee / 5e9a3262 / 5e47cfd7，count 3 全屏。
- 关键佐证：稳态读档帧 NVN f7160、MLN b261 里这 5 个 key **0 次出现**；游戏内 3D 帧 f5556 出现 14 次（+菜单 f6299 有是因为 +菜单下面 3D 场景还在画）。所以它们只是 3D 渲染的 mip/bloom 链，跟读档界面那张 320x180 快照链无关。
- 已记 tools\shader_notes.csv。
- 旧注（CSV，§13/§14）把它们叫「暂停菜单背景模糊降采样链」：与手测一致——它们是 +菜单/暂停菜单里 3D 背景（f5556/f6299）的 mip 链；读档界面（稳态 f7160/b261）根本不跑这 5 个 fs，所以停它们不影响读档背景模糊。若要查「+菜单黑底/背景模糊」，这组要保留下来当候选。

## 40. +菜单 p31（176 draws，c0 ser1 1920x1080 0x3d）：用户手测停 4 个 fs 不影响背景模糊、影响前景字等（2026-12-28）

- 用户手测：p031 1920x1080 draws=176，fs = 10e88719 855eae4f 9b989759 6ab0603d，`c0: ser 1 1920x1080 nvnfmt 0x3d vk 64` —— 全部停掉**不影响背景模糊**，但影响前景的一些字等。
- 与 MLN f6299（b266 +菜单帧）逐笔对上：pass 31 = 176 draws（10e88719×151、855eae4f×14、9b989759×8、6ab0603d×3），单色附件 c0 ser1 1920x1080 0x3d。⇒ p31 是 +菜单的主 UI 合成层（前景字/图标/条目），画进 1920x1080 0x3d 目标（和模糊背景同目标）。
- 结论：这 4 个 fs 只负责前景 UI，读档/+菜单的背景模糊不是它们产生的；排除出模糊链候选。
- 已记 tools\shader_notes.csv。

## 41. +菜单 p37（23 draws，全屏 count 6 叠层，c0 ser1 1920×1080 0x3d）：用户手测全停后界面几乎全空、只剩一个闪烁复选框（2026-12-28）

- 用户手测：p037 1920x1080 draws=23，fs = c9463038 10e88719 d4fa32da 28d0b545 6ab0603d，`c0: ser 1 1920x1080 nvnfmt 0x3d vk 64` —— 全关后「什么都没了，读档界面只剩下一个复选框在闪动」。
- 与 MLN f6299（b266 +菜单帧）逐笔对上：pass 37 = 23 draws，全部 count 6 全屏（blend 0x1、colour mask 0xffff）：
  - c9463038 ×1（vs 0c7137df）
  - 10e88719 ×16（vs 196ac533）
  - d4fa32da ×4（vs 9e7b3357）
  - 28d0b545 ×1（vs 5ce7454a）
  - 6ab0603d ×1（vs 5ce7454a）
- 含义：p37 是这个界面的「内容合成层」（21 笔 UI 元素+文字叠进 1920×1080 0x3d 目标）；停掉它后剩下的闪烁复选框由别的 pass 画（不在 23 笔里）。注意 pass 级停绘会把该 pass 的所有 fs 写进 skipfs，这几个 fs 在 p31/p57/p86 等也出现，停 p37 会连带停掉它们。
- 已记 tools\shader_notes.csv。

## 42. c9463038：读档界面最下面存档条的淡入淡出（2026-12-28 用户手测）

- 用户手测：关掉 `c9463038` → **读档界面最下面那条存档的淡入淡出就没了**（原本会淡入/淡出）。
- 稳态读档帧（b261 steady.txt）该 fs 只有 1 笔：`[234] c9463038 be=1 P=1920x1080 tg=3d32aee00/40 t0=12c04998/3d/320x180/L1` —— 和 `d4fa32da` 一样**采那张 320×180 0x3d 快照**（用于淡入淡出遮罩）。
- 旧 CSV 注「读档选中框/空槽辅助底色微层（待复测）」更新为：读档最下面存档条淡入淡出（另仍出现在 +菜单 p28/p37）。
- 已记 tools\shader_notes.csv。

## 43. p37 的 d4fa32da 与读档主界面/背景清晰的关系（2026-12-28 用户 NVN 手测，重大发现）

- 用户手测（NVN）：**p37 的 d4fa32da 停掉后，读档主界面画面变黑**；但**淡入淡出过渡时画面会出现**；此时按 A 读档进入，**进入后背景是清晰的**——除了 c9463038 负责的上下边（再把 c9463038 关掉则整个背景清晰）。
- 含义：p37 的 d4fa32da（vs 9e7b3357，4 笔，count 6 全屏 blend 0x1，写入 c0 ser1 1920x1080 0x3d）参与稳态读档界面的「压暗/合成」；它一停主界面黑、淡入淡出才可见；此时进入游戏背景不再被压暗/模糊 → 读者把「稳态读档界面背景模糊」与 p37 的 d4fa32da 那几笔直接关联。
- 工具侧配套：b267 起 passdbg 支持 `drawctl p37:d4fa32da`（只停该 pass 内该 fs，不波及 p1/p14/p27/… 的同 fs），并实测精确生效（实验记录 0290）；GUI 右键 fs 即复制 `p<pass>:<fs>`。
- 待办：用 `drawctl p37:d4fa32da` 在 MLN 复现同样四态（稳态/过渡/停 c9463038/进入后），对照 NVN 行为找差异。
