# hy4flash 杂活派单 · 第二期（NVN 基准侧）— 游戏内 3D 场景统计 + 地图页基线

> 给 hy4flash：和第一期一样，**只做测试 / 拉日志 / 统计 / 出参考结论**，不改 C 代码、不重编、不装包；全程 `-Backend nvn`（MLN 侧由主 agent 自己跑）。
> 开工前先读：`doc\调试指南.md`（§3 nx2m CLI、§5 passdbg）、`doc\pass与shader功能记录.md`（§1–§14）、`doc\HY41任务回单\HY41F-结果回单.md`。第一期派单 `doc\HY41F任务派单\hy4flash任务派单.md` 里的红线、速查、交作业格式继续有效，本文件只写第二期的新任务。
>
> **背景（2026-12-25 晚，主 agent b122 之后）**：
> - b122 修了 MLN present 的 HDR 双重 PQ 编码（`vk_present_image_copy`），标题页 / 读档 / HUD / 暂停菜单 / 地图页的「整帧偏暗偏灰」已消失；逐 pass 对照确认 2D 层（HUD、暂停菜单、地图页）在 MLN 上画得对。
> - **剩余大问题 = 3D 场景本身花屏**（游戏内、暂停菜单背景、地图页背景的 3D 底层都是垃圾）。主 agent 接下来要啃 3D，所以这期把 NVN 的 3D 段先统计成「参考地图」。
> - 用户 2026-12-25 晚反馈：**地图页（`-` 键）也有和标题页一样的横向条纹闪烁**，怀疑「动画是按锁定 30fps 设计的」；条纹现象目前只在 MLN 观察到，NVN 侧需要基线节奏数据（S6）。
> - 现状数字（主 agent 用 `f13307_index.txt` 粗算，供起步校准，**最终以你的统计为准**）：HUD 帧共 97 passes / 4821 draws；3D 段 p00–p81 = 4744 draws、190 个不同 fs key；2D 尾段 p82–p96 = 77 draws。draws 最多：p08 3203d（c0 ser12 1600x900 0x25/vk37，91 个 fs）、p15 852d（depth 896x896 vk125）、p44 160d、p23 127d、p20 95d、p10 77d、p56 55d（800x450 0x29/vk97）。fs draws 前几：`9f7e15ce` 453、`1f8a373b` 399、`65060efc` 358、`9fa04516` 247、`0b135b39` 237、`769c4581` 233、`0f2db3c5` 222、`0f502061` 218、`477912f7` 199、`50fc37ed` 160。RT 尺寸出现次数：800x450×35、1600x900×33、200x112×7、320x180×7、100x56×5、192x192×4、400x225×4、1x1×4、256x256×3、128x128×2、160x160×2、96x96×2；19 个 MRT pass、31 个带 depth 的 pass。

## 0. 进度

| # | 任务 | 状态 | 结论落点 | 结果一行 |
|---|---|---|---|---|
| S1 | 游戏内 3D 段 pass 总览表（NVN `f13307` 离线） | ■ | `doc\HY41任务回单\HY41F-3D场景pass统计-nvn.md` + `doc\pass与shader功能记录.md` §15 | 2026-12-25 82 pass 分 7 阶段全表 + 边界依据（4744 draws/190 fs）；落 `HY41F-3D场景pass统计-nvn.md` §1 + `doc\实验记录.md` 0094 |
| S2 | 3D 段 fs key 排行榜 + 按 pass 归类 | ■ | 同上（`HY41F-3D场景pass统计-nvn.md`） | 2026-12-25 190 fs 全为 3D 专属（与 2D 零交集），draws≥50 的 25 个入正文、其余 165 个附录；落 `HY41F-3D场景pass统计-nvn.md` §2 |
| S3 | 3D 段 Top fs skipfs 实测（NVN 游戏内） | ■ | `doc\pass与shader功能记录.md` §15 + 证据 | 2026-12-25 13 个 key 实测，4 个显著超噪声（65060efc/9f7e15ce/3c36bf2a/1f8a373b）；落 `doc\pass与shader功能记录.md` §15 附 + 0094 |
| S4 | 3D 段渲染目标 / 分辨率清单 | ■ | `HY41F-3D场景pass统计-nvn.md` | 2026-12-25 全量附件清单 + 格式解读（1600x900 主、800x450 半、896x896 阴影、无 2048）；落 `HY41F-3D场景pass统计-nvn.md` §4 |
| S5 | 地图页（`MINUS`）NVN 基线：截图 + passdump + fs 清点 | ■ | `doc\pass与shader功能记录.md` §16 + 证据 | 2026-12-25 f7809 165p/339d，新增 10 fs（6 地图专属），28d0b545 停后文字消失；落 §16 + 0095 |
| S6 | NVN 帧率 / 动画节奏统计（验证「锁 30fps」假设） | ■ | `HY41F-3D场景pass统计-nvn.md` 末节 + 证据 | 2026-12-25 确认锁 30fps（33.33ms 极均匀），游戏内 26fps 均匀掉帧；落 `HY41F-3D场景pass统计-nvn.md` §5 + 0096 |
| S7 | 加载 tips 页 2D fs 路径复测（第一期遗留） | ■ | `doc\pass与shader功能记录.md` §11 修正 | 2026-12-25 提前写 skipfs 证实 28d0b545 画「准星的操作」标题，纠正 0088 时机偏差；落 §11 末尾 + 0097 |

## 1. 红线 / 速查（第一期同款，照抄）

- 设备鸿蒙 PC MateBook Pro S：**绝不** `power-shell suspend` / 按电源键 / uinput 唤醒；结束只 `nx2m.ps1 stop`。每轮收尾 `passdbg_cli.py skipfs ""`、`attctl ""`、`stop`。
- 只用 NVN，不改源码、不 build、不 install。一切走 `nx2m.ps1` / `passdbg_cli.py`。
- **文件名一律 `HY41F-` 前缀**；证据目录 `log\HY41F-evidence-20261225-<编号>-<代号>\`；实验编号从 **0094** 往后接（0093 是主 agent 的）；`doc\实验记录.md` 末尾追加 `## 00NN 代号（2026-12-25）`；文档只追加不删改旧内容。
- 快捷命令：
  ```powershell
  $env:HDC_SERVER_PORT = '8710'
  $cli  = 'D:\NX2Maleoon\backends\BOTW2MaleoonNative\scripts\nx2m.ps1'
  $py   = 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe'
  $pdbg = 'D:\NX2Maleoon\tools\passdbg_cli.py'
  pwsh -File $cli run -Backend nvn -MinFrames 500 -TimeoutSec 240
  pwsh -File $cli input "A:24"; Start-Sleep 3; pwsh -File $cli input "A:10"; Start-Sleep 2; pwsh -File $cli input "A:10"
  # 等 12~15 s 是加载 tips 页；再等 20~30 s 进游戏 HUD
  pwsh -File $cli input "MINUS:10"          # 地图页（游戏内）
  pwsh -File $cli input "PLUS:10"           # 暂停/物品菜单
  pwsh -File $cli shot "D:\NX2Maleoon\log\HY41F-evidence-…\HY41F-xxx.jpeg"
  & $py $pdbg req_next ; & $py $pdbg pull "D:\NX2Maleoon\log\HY41F-evidence-…\HY41F-dump"
  & $py $pdbg skipfs "9f7e15ce" ; & $py $pdbg skipfs ""
  ```
- 现有 NVN HUD dump（S1/S2/S4 直接离线用，不用重跑）：`log\HY41F-evidence-20261225-0083-nvn-2d-states\f13307_index.txt`；暂停 `f17672_index.txt` 同目录；加载 `f3522_index.txt` 同目录。
- 3D 场景是动态的（草/雾/粒子随时间变），skipfs 前后对比要：先 `shot` before → `skipfs` → 等 0.5–1 s → `shot` after → `skipfs ""` 恢复；每张写清文件名带 key 前 8 位。必要时同一 key 拍两张 after 取差异稳定的一张，并在记录里说明。
- 拿不准就写「待复测」，别猜；所有结论要能对应一个证据文件。

## 2. 任务详情

### S1 游戏内 3D 段 pass 总览表（NVN，离线）

- 用 `f13307_index.txt`（HUD 帧，97 passes / 4821 draws）。先确认哪些 pass 属于 3D 段、哪些是 2D 尾段（已知 2D 尾段 p82–p96，77 draws，`doc\pass与shader功能记录.md` §12）。
- 对 3D 段每个 pass 一行：`pass | c0(+c1..cN) 附件 ser/尺寸/nvnfmt/vk | depth | draws | 不同 fs 数 | 主要 fs（divs top3） | 阶段/功能推断`。
- 需要把阶段边界找出来并写出判断依据（例：`colour mask 0x0` + `depth 2048x2048` 的阴影 pass；`1600x900 0x25/vk37` 多 MRT 的主几何 pass p08；`800x450 0x29/vk97`、`800x450 0x3f/vk122` 的半分辨率后期 pass；`200x112 / 100x56 vk76`、`320x180`、`192x192` 等小 RT 的粒子/反射/探针类 pass）。不要拍脑袋，写「依据 index 哪几行」。
- 落盘：新建 `doc\HY41任务回单\HY41F-3D场景pass统计-nvn.md`（第 1 节），并在 `doc\pass与shader功能记录.md` 新增 `## 15. 游戏内 3D 场景（NVN，实验 00NN）`，放精简版表格 + 指向回单文件。
- 验收：85 个以内的 pass 一个不漏；每行有尺寸/格式/draws/主要 fs；阶段边界有依据；文件写完在 §14 后的「历史」/文末注明。

### S2 3D 段 fs key 排行榜 + 归类

- 统计 3D 段（p00–p81）190 个 fs key：`fs key | 总 draws | 出现在哪些 pass（idx） | 是否 MRT/阴影 | 一句话归类（能推断就写，不能写「待实测」）`。
- 至少把 draws ≥ 50 的全部列进正文表，其余可以折叠成「其余 N 个见附录」。
- 标出「只在 3D 段出现、2D 段没有」的 key（这批将是 3D 修复的主要排查对象）。
- 落盘到 `HY41F-3D场景pass统计-nvn.md` 第 2 节；`doc\pass与shader功能记录.md` §15 只放 top 15 小表 + 指路。

### S3 3D 段 Top fs skipfs 实测（NVN，游戏内）

- 背景：2D 层已经靠 skipfs 认全了；3D 段只有 0083 做过一个 `1f8a373b`（停绘 mad=5.68）。这期把 3D 的「大头 fs」都过一遍。
- 选 key：S2 排行榜里 draws ≥ 100 的（粗看约 13 个：`9f7e15ce / 1f8a373b / 65060efc / 9fa04516 / 0b135b39 / 769c4581 / 0f2db3c5 / 0f502061 / 477912f7 / 50fc37ed / e06c1d47 / 3c36bf2a / 58287608`，以 S2 实际统计为准），逐个：`run -Backend nvn` → 进游戏 HUD → 等画面稳定 → `shot before` → `skipfs "<key8>"` → 等 1 s → `shot after` → `skipfs ""` → 恢复确认。
- 每 key 写一句「肉眼看到什么变了」：例如地形/天空/植被/角色/阴影/水面/雾气/光晕/后处理消失，或「无明显变化（停绘后画面无差别，可能被后续 pass 覆盖或只是小物件）」。同时记录 before/after 的像素差（mad 或 mean abs diff，可写小脚本算，放 `log\HY41F-*.py`）。
- 注意：3D 是动态的，`mad` 要跟「同 key 前后两张 before-before」的噪声基线比；一次只停一个 key。
- 落盘：`doc\pass与shader功能记录.md` §15 的 3D fs 表加「功能（skipfs 实测）」列 + 证据 `log\HY41F-evidence-20261225-<编号>-nvn-3d-skipfs\`（每 key 一对 before/after jpeg）。
- 验收：每个被测 key 都有一对图 + 一句具体现象 + mad/噪声基线。

### S4 3D 段渲染目标 / 分辨率清单

- 从 `f13307_index.txt` 3D 段把所有附件枚举：`尺寸 WxH | nvnfmt/vk | 作为 c0 的 pass 数（列 pass idx）| 作为 c1/c2/… 的 pass | 作为 depth 的 pass | 用途推断`。
- 重点回答：① 内部渲染分辨率是不是 1600x900（相对 1920x1080 是 0.833x）？有没有 800x450（半分辨率）、320x180、200x112、100x56、192x192 这些专门用途？② `nvnfmt 0x29/vk97`、`0x5/vk76`、`0x2a/vk91`、`vk125/vk126` 这几个格式是什么（对照 `upstream\runtime\nvn\vulkan\textures.c` 的 fmt_of 表或 index 记录的 vk 枚举号，写清推不出来就写「未知」）。③ 阴影贴图有几种尺寸（896x896 / 2048x2048 / 256x256 / 128x128…），分别被哪些 pass 写。
- 落盘：`HY41F-3D场景pass统计-nvn.md` 第 4 节。

### S5 地图页（`MINUS`）NVN 基线

- 背景：MLN b122 打开地图页画面正常（标题「地图」、网格、当前位置、图钉提示、温度、底部按键提示、上下卷纹边）；用户说地图页也有横纹闪烁。NVN 还没抓过地图页。
- 步骤：NVN 进游戏 HUD → `input "MINUS:10"` → 等 4–6 s → `shot` → `req_next` → `pull` 地图页 dump（放 `log\HY41F-evidence-20261225-<编号>-nvn-map\`）→ 统计 passes / draws / fs 集合；列出相对 HUD `f13307` **新增的 fs key**（多半是地图专属 2D 层：地图底图、网格、图钉、温度、边框等）。
- 挑 3–5 个新增 key 做 skipfs 实测并一句话描述（例：地图网格消失 / 温度不显示 / 图钉图标没了）。
- 落盘：`doc\pass与shader功能记录.md` 新增 `## 16. 地图页（MINUS，NVN，实验 00NN）`；实验记录新一条。

### S6 NVN 帧率 / 动画节奏统计（验证「锁 30fps」假设）

- 背景：用户怀疑「动画按锁 30fps 设计」，MLN 上标题页/地图页出现横向条纹闪烁。
- 要做：
  1. NVN 在**标题页**和**地图页（MINUS）**各连拍 ≥10 张 `shot`（间隔 ~0.5–1 s，记下每张的 `status` frames 或日志 `[vk] t=... frame ...`），算相邻帧差，看动画变化步长（是不是每 2 帧/每 4 帧才变了，或每帧都在变）。
  2. 从完整日志 `[vk] t=... frame ...` 行算：NVN 实际帧率、帧间隔是否均匀（目标 30fps 时 33.3ms；有没有 60fps 上限/掉帧）、draws/passes 每帧波动。
  3. 结论写清：NVN 是否锁定 30fps；动画是每帧推进还是固定步进；地图页动画周期大约多少帧（对比标题页 0086 的 100–120 帧/切换 90–110 帧）。
- 落盘：`HY41F-3D场景pass统计-nvn.md` 末节 + 实验记录一条（证据 `log\HY41F-evidence-20261225-<编号>-nvn-fps\`）。

### S7 加载 tips 页 2D fs 路径复测（第一期遗留，可做就做）

- 第一期 0088 已证伪「tips 页文字/底色由 `28d0b545/d4fa32da/10e88719` 绘制」的推断，tips 页 2D 真实 fs 路径待查。
- 思路：用已存的 `f3522_index.txt`（tips 帧，98 passes / 4982 draws，2D 尾段 p82–p97）先看 p82–p97 里出现、而 HUD `f13307` 2D 尾段没有的 fs key；**提前**把候选 key 写进 `skipfs`（设备端控制文件），再 `run -Backend nvn` → `A:24` → `A:10` → `A:10` → 等 ~12 s 落在 tips 页 → `shot` → `skipfs ""`。一次一个 key。若 tips 页持续太短抓不到，改等 10 s 处连拍 2 张，并如实写「未抓到 / 待复测」。
- 落盘：`doc\pass与shader功能记录.md` §11 末尾补「0088 补测结果：…」，实验记录新一条。

## 3. 交作业

- 回单：`doc\HY41任务回单\HY41F-第二期结果回单.md`（进度表 + 关键基准结论 + 待复测 + 证据索引）。
- 每任务在 `doc\实验记录.md` 追加 `## 00NN 代号（2026-12-25）`；共享表改动写进对应 `doc\pass与shader功能记录.md` 新节。
- 收尾：`skipfs ""`、`attctl ""`、`nx2m.ps1 stop`（`app=dead`）。