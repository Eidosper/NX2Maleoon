# hy4flash 杂活派单（NVN 基准侧）

> 给 hy4flash：这批活**只做测试 / 拉日志 / 统计**，不改 C 代码、不重编、不装包。
> **分工（2026-12-25 用户定）：代码修改由主 agent 负责；hy4flash 只跑 log、做测试、出参考结论。**
> 全部在**原 NVN 后端**（`-Backend nvn`）上做 —— NVN 画面是对的，先把它当「标准答案」采齐；MLN 侧的对照后面再派。
> 开工前先读：`doc\调试指南.md`（§1 环境、§3 nx2m CLI、§5 passdbg）和 `doc\pass与shader功能记录.md`。
> 每做完一条，把下面「进度」表的 □ 改成 ■，在「结果一行」里写日期 + 一句话结论 + 结论落在哪个文档。
> **归档约定（2026-12-25 用户定，以后照此执行）**：任务派单统一放 `doc\HY41F任务派单\`，结果单 / 回单统一放 `doc\HY41任务回单\`；共享台账（`doc\实验记录.md`、`doc\pass与shader功能记录.md`）与证据目录（`log\HY41F-evidence-…\`）保持原位。
>
> **第一期 T1–T8 已全部完成（回单 `doc\HY41任务回单\HY41F-结果回单.md`）。第二期派单见 `doc\HY41F任务派单\hy4flash任务派单-第二期.md`（S1–S7：3D 场景 pass/fs 统计、3D skipfs、3D RT 清单、地图页 NVN 基线、帧率节奏、tips 页 2D 复测；实验编号从 0094 起）。**

## 0. 进度

| # | 任务 | 状态 | 结论落点 | 结果一行 |
|---|---|---|---|---|
| T1 | 回填实验记录 0070–0080 | ■ | `doc\实验记录.md` | 2026-12-25 补 0070/0071/0072/0080 四条并注明 0073–0079 未留证据不占号；落 `doc\实验记录.md` |
| T2 | 标题页 4 个未验证 fs 的 skipfs 实测 | ■ | `doc\pass与shader功能记录.md` §2 | 2026-12-25 4 个 key 均有 NVN 前后对照与功能结论，已更新 §2 表；落 `doc\pass与shader功能记录.md` §2 + `doc\实验记录.md` 0081 |
| T3 | 读档界面 pass/fs 清点 + skipfs 实测 | ■ | `doc\pass与shader功能记录.md` 新节 | 2026-12-25 f7160 58p/213d，+118 draw 来源与 4 个新 fs 功能结论已写 §10；落 `doc\pass与shader功能记录.md` §10 + `doc\实验记录.md` 0082 |
| T4 | 游戏内 HUD 2D + 暂停菜单 + 加载页清点 | ■ | `doc\pass与shader功能记录.md` 新节 | 2026-12-25 三态 dump 与 skipfs 结论已写 §11–§13，0088 补测加载页独立 skipfs 并证伪共享 key 推断；落 `doc\pass与shader功能记录.md` + `doc\实验记录.md` 0083/0088 |
| T5 | 每层输出尺寸表（RT 尺寸 + 实际绘制 bbox） | ■ | `doc\HY41任务回单\HY41F-渲染层尺寸表-nvn.md`（新建） | 2026-12-25 NVN 无 pNNN.png（0/58），改用 index 附件+vp/sc 生成三状态尺寸表；落 `doc\HY41任务回单\HY41F-渲染层尺寸表-nvn.md` + `doc\实验记录.md` 0084 |
| T6 | NVN 全流程基线截图包 | ■ | `log\HY41F-evidence-…-nvn-baseline\` + `doc\实验记录.md` | 2026-12-25 7 张基线 jpeg 齐全（标题/读档/确认/tips/HUD×2/暂停）；落 `log\HY41F-evidence-20261225-0085-nvn-baseline\` + `doc\实验记录.md` 0085 |
| T7 | 标题页动画连拍（位移/淡入淡出节奏） | ■ | `log\HY41F-evidence-…-nvn-anim\` + `doc\实验记录.md` | 2026-12-25 10 连拍确认平滑淡入淡出、稳定~100–120 帧/切换~90–110 帧、无位移横跳；落 `HY41F-evidence-20261225-0086-nvn-anim\` + `doc\实验记录.md` 0086 |
| T8 | NVN 日志特征 + 各阶段耗时基线 | ■ | `doc\HY41任务回单\HY41F-NVN流程日志特征.md`（新建） | 2026-12-25 全量日志提取阶段标记/compile 峰值/耗时，写成阶段表与卡点判读法；落 `doc\HY41任务回单\HY41F-NVN流程日志特征.md` + `doc\实验记录.md` 0087 |

## 1. 红线（动手前默念）

- 设备是鸿蒙 PC MateBook Pro S（MOR-M1）。**绝不** `hdc shell power-shell suspend`、不按电源键、不发 uinput 唤醒 —— 锁屏后只能人工输密码，`aa start` 报 10106102。
- 结束只 `pwsh -File $cli stop`（内部 `aa force-stop` 兜底）。每轮清零现场：`passdbg_cli.py skipfs ""`、`attctl ""`，再 `stop`。
- **只用 NVN**：所有 `run` 都带 `-Backend nvn`。不要跑 MLN，不要改 `backends\...\overlay` 里任何源码，不要 `build_ohos_runtime` / `build_hqf` / `install`。
- 一切走 CLI：`nx2m.ps1` 驱动、`shot` 抓图、`log` 拉日志；不要 uitest、不要模拟点按。
- 只在 `log\` 和 `doc\` 写文件；不覆盖已有文件（重名加后缀 `-b`）。文档只追加、不删旧内容。
- 实验编号从 **0081** 往后接（四位编号 + 代号），证据目录 `log\HY41F-evidence-20261225-<编号>-<代号>\`，并在 `doc\实验记录.md` 末尾追加一条 `## 00NN 代号（2026-12-25）`。
- **交作业文件名一律带前缀 `HY41F`**（用户 2026-12-25 定）：hy4flash 新建的证据目录、截图、日志、脚本、文档，名字都要以 `HY41F-` 开头（如 `HY41F-evidence-20261225-0081-…\`、`HY41F-s2-savelist.jpeg`、`doc\HY41任务回单\HY41F-渲染层尺寸表-nvn.md`）；往已有共享文档（实验记录/功能记录）追加的内容不要求。
- 跑 NVN 时如果没有把握，先 `status` 看是不是 `app=dead`；有残留就 `stop` 再来。

## 2. 速查（照抄即可）

```powershell
$env:HDC_SERVER_PORT = '8710'
$cli  = 'D:\NX2Maleoon\backends\BOTW2MaleoonNative\scripts\nx2m.ps1'
$py   = 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe'
$pdbg = 'D:\NX2Maleoon\tools\passdbg_cli.py'

pwsh -File $cli status
pwsh -File $cli run -Backend nvn -MinFrames 500 -TimeoutSec 240     # 约 20 s，frames≈500 回到标题页
pwsh -File $cli input "A:24" -TimeoutSec 60
pwsh -File $cli shot "D:\NX2Maleoon\log\HY41F-evidence-<…>\HY41F-xxx.jpeg"   # 仅作证据，判定靠肉眼+后面的测量
pwsh -File $cli log "D:\NX2Maleoon\log\xxx.log"
pwsh -File $cli stop

& $py $pdbg status
& $py $pdbg req_next                                               # 下一帧 dump（偶发请求丢失，日志无 armed 就重试 3~4 次）
& $py $pdbg pull "D:\NX2Maleoon\log\HY41F-evidence-<…>\HY41F-dump"        # 拉最新 f<N>/index.txt + pNNN.png，并打印逐 pass 摘要
& $py $pdbg skipfs "d4fa32da"                                      # 多 key 逗号分隔；清空传 ""
& $py $pdbg attctl "d4fa32da:1"
& $py $pdbg diff <nvn_index> <mln_index>
```

**NVN 从启动到游戏内的固定按键序列**（`doc\调试指南.md` §3，已实测）：

| 步 | 动作 | 画面 | 建议 |
|---|---|---|---|
| 1 | `run -Backend nvn -MinFrames 500 -TimeoutSec 240` | 标题页（弓手主视觉 + logo + 菜单） | `shot` |
| 2 | `input "A:24"`，等 3 s | 读档列表（「读取哪个数据?」+ 存档缩略图） | `shot` |
| 3 | `input "A:10"`，等 2 s | 确认框「是否读取此数据? 开始/取消」 | `shot` |
| 4 | `input "A:10"`，等 12~15 s | 加载页（tips「准星的操作」/ 心+环 / zelda logo） | `shot` |
| 5 | 再等 20~30 s | 进游戏（3D 场景 + 2D HUD：左上血心、右下圆形小地图） | `shot` |

- 游戏内 `-`/`+` 键的键名：`MINUS` / `PLUS`，例如 `input "PLUS:10"`、`input "MINUS:10"`（先查 `nx2m.ps1` 确认语法；若未生效就把 `PLUS` 换成 `MINUS` 试、并看 `status` 的 `inputUntil`）。
- 按键注入实测：`A:24` 是长按 24 帧（会读成一次确认）；短按 `A:10` 更稳。
- 抓图 `shot` 出来的整屏 jpeg 是 3120×2080（含桌面），游戏窗口在里面；做图像测量时以窗口内区域为准（标题栏以下那块）。

## 3. 任务详情

### T1 回填实验记录 0070–0080

- 目的：`doc\实验记录.md` 只写到 `## 0069`，但证据目录已经有 `0070`/`0071`/`0072`/`0080`。
- 步骤：
  1. 看 `log\evidence-20261225-0070-mln-b119-save`、`…-0071-mln-b119-save-series`、`…-0072-mln-b120-save-png`、`…-0080-mln-passdbg-trans` 里的 `index.txt` / 截图 / 文本笔记，再看 `log\` 下同期的 `_b12x*.log`、`_nvn_*.log`。
  2. 在 `doc\实验记录.md` 末尾按既有格式（`## 00NN 代号（2026-12-25）` + 要点列表）补 0070/0071/0072/0080 四条。每条写：做了什么、看到什么、结论、证据路径。
  3. 0073–0079 没有证据目录 —— 在 0080 那条后面加一行说明「0073–0079 未留证据，不占号」，不要编内容。
- 验收：四条都有证据路径，且能对上目录里真实存在的文件。

### T2 标题页 4 个未验证 fs 的 skipfs 实测（NVN）

- 背景：`doc\pass与shader功能记录.md` §2 的「待办」——`b7025e45 / b7e3b40e / 5933cc72 / 90b79e85` 只有 dump 依据、没做过 skipfs 实测。
- 步骤：
  1. `run -Backend nvn` 到标题页；`req_next` + `pull` 确认当前帧里这几个 fs 都在。
  2. 对每个 key 单独：`skipfs "<key>"` → 等 1 s → `shot` → `skipfs ""` → 截图存档（文件名带 key 前 8 位）。
  3. 肉眼描述现象：画面哪里变了（模糊？清晰？分辨率下降？全黑？没变化？）——一句一句写具体，不要写「看起来正常」这种空话。
  4. 把现象 + 证据文件填进 §2 表里这 4 行的「功能（当前结论）」「依据 / 状态」列，并把「待办」那句改掉。
- 注意：`90b79e85` 是最终合成（p57），停可能整屏黑/卡在上一帧 —— 照实记；`skipfs` 是按前缀全局停，同一 fs 在多个 pass 出现会一起停，写结论时注明这点。
- 验收：4 个 key 各有一张 skipfs 前后对照 jpeg + 一行功能结论。

### T3 读档界面 pass/fs 清点 + skipfs 实测（NVN）

- 步骤：
  1. NVN 到读档界面（步 2）→ `req_next` → `pull`，读 index：58 passes / 约 213 draws。
  2. 列出**相对标题页集合新增的 fs key**（已知：`0f2cfdd5`、`855eae4f`、`9b989759`、`c9463038`；以实际 dump 为准），统计每个 key 出现在哪些 pass、多少 draw。
  3. 逐个 `skipfs` → `shot` → 恢复，肉眼描述（「第 N 条存档消失」「档案日期文字没了」「取消提示没了」「选中框没了」…）。
  4. 在 `doc\pass与shader功能记录.md` 新增一节「读档界面（NVN）」，表格：pass / 附件（c0 尺寸格式）/ draws（fs key）/ 功能 / 依据。新 fs 补进 §2 的总表或新表里。
- 验收：新增 fs 都有功能结论 + 依据截图；pass 总表能说清读档界面比标题页多出来的 130 个 draw 是哪些。

### T4 游戏内 HUD 2D + 暂停菜单 + 加载页清点（NVN）

- 用户关心的是这三块 2D：
  - 加载 tips 页（步 4）
  - 游戏内 HUD：左上血心、右下圆形小地图、底部提示条等
  - 暂停菜单：`-` / `+` 键打开的菜单页
- 步骤：分别在三个状态各做一次 `req_next` + `pull`，统计各自的 pass 数 / draw 数 / fs 集合（与标题页对比哪些是新 key）。
- 对「游戏内 HUD」和「暂停菜单」里新出现的 fs 逐个 `skipfs` → `shot` → 描述现象（例如：关掉 X 后小地图消失 / 血心消失 / 地图上的指引三角没了 / 菜单文字没了 / 菜单背景遮罩没了）。
- 写进 `doc\pass与shader功能记录.md` 新节「加载页（NVN）」「游戏内 HUD（NVN）」「暂停菜单（NVN）」。
- 注意：游戏内截屏时 3D 场景在动，是正常的；HUD 的 2D 元素位置固定。若 `PLUS`/`MINUS` 注入后菜单没出来，看 `status` 的 `inputUntil` 是否推到位、以及截图确认；仍不行就记「CLI 键名待确认」，不要卡死在这里。
- 验收：三节各有一张 dump 表和至少 3 条 skipfs 实测结论。

### T5 每层输出尺寸表（NVN）

- 背景：用户问过「能不能记录 shader 对应的输出尺寸（屏幕实际绘制的尺寸）」——想用「画得对不对、尺寸对不对」来定位层。
- 步骤：
  1. NVN 标题页 `pull` 得到 `f<N>\index.txt` + `pNNN.png` 每 pass 一张（如果有）。
  2. 写一个一次性 Python 脚本（放 `log\` 下即可）对每张 `pNNN.png` 算：图宽高、非黑/非透明像素 bbox（x0,y0,x1,y1）、bbox 占整屏（1920×1080 或该 pass 附件尺寸）的比例、RGB 均值。
  3. 结合 index 里的附件尺寸，输出表：`pass | 附件 WxH 格式 | fs key | png 尺寸 | bbox | 覆盖率 | 均值 | 备注`。
  4. 落盘到新建的 `doc\HY41任务回单\HY41F-渲染层尺寸表-nvn.md`；对读档界面 / 游戏内 HUD 各做一份同理的表（能做多少做多少，做不完在表里留「TODO」）。
  5. 顺便统计：哪些 pass 的 png 是「全黑 / 全透明 / 纯单色」——这些是空层，后面可跳过不看。
- 验收：表能一眼看出「哪层只占画面一小块（如菜单项）、哪层铺满全屏、哪层空」。

### T6 NVN 全流程基线截图包

- 步骤：按 §2 的 5 步走一遍，每一步截图存 `log\HY41F-evidence-20261225-<编号>-nvn-baseline\`，文件名 `HY41F-s1-title.jpeg`…`HY41F-s6-hud.jpeg`；暂停菜单也补一张。
- 截图前等 1~2 s 让画面稳定；如有需要连拍 2 张，选清楚的那张（在记录里说明）。
- 在 `doc\实验记录.md` 新增一条，列出 6 张图的路径和每张一句话说明（哪一页、有什么元素）。
- 验收：6~7 张 jpeg 齐全 + 路径写进实验记录。

### T7 标题页动画连拍（NVN）

- 背景：MLN 有「图片位移横跳（原始位置/移动位置交替）」「图片闪烁（淡入淡出失效）」，需要 NVN 的正常节奏做基线。
- 步骤：NVN 标题页停住后，每隔约 0.5 s `shot` 一张，连拍 10 张（`log\HY41F-evidence-20261225-<编号>-nvn-anim\HY41F-t00.jpeg`…`HY41F-t09.jpeg`）；记录每张对应的 `status` 里的 `frames`。
- 肉眼/脚本对比相邻两张：背景主视觉、logo、菜单文字有没有位移/淡入淡出、周期大概多少帧（`frames` 差）。
- 把「NVN 位移/淡出的节奏」（约每 N 帧动一次？位移幅度？）写进 `doc\实验记录.md` 对应条目。
- 验收：10 张图 + 一句节奏结论 + frames 对得上。

### T8 NVN 日志特征 + 各阶段耗时基线

- 步骤：
  1. 完整跑一遍 §2 的 1→5 步，期间 `nx2m.ps1 log` 拉一份完整日志到 `log\HY41F-evidence-20261225-<编号>-nvn-logflow\HY41F-botwrecomp.log`。
  2. 找出：启动标记 `[nx2m] runtime build …`、`stage` 变化对应哪一行日志、shader warm-up 结束的标志、加载开始/结束的标志、音频 `[audren]` 出现时机。
  3. 记录各阶段耗时：run 命令返回的 elapsed、从按下 A 到读档界面、到确认框、到加载页、到进游戏（用 `status` 的 frames/elapsed 差或日志时间戳）。
  4. 写成新建的 `doc\HY41任务回单\HY41F-NVN流程日志特征.md`：一张阶段表（阶段 | 触发输入 | status 特征 | 日志特征行 | 耗时）+ 一段「怎么用这份表判断卡在哪」。
- 验收：照着这份表，只看 `status` + 日志就能判断当前在哪个阶段。

## 4. 交作业的格式

- **文件名一律带前缀 `HY41F`**：hy4flash 新建的目录/截图/日志/脚本/文档名都要以 `HY41F-` 开头（例：`log\HY41F-evidence-20261225-0081-<代号>\HY41F-s2-savelist.jpeg`、`doc\HY41任务回单\HY41F-渲染层尺寸表-nvn.md`）。往 `doc\实验记录.md` / `doc\pass与shader功能记录.md` 追加的条目不用带前缀。
- 每条任务在 `doc\实验记录.md` 追加一条：`## 00NN 代号（2026-12-25）`，正文 3~6 条 bullet：做了什么 → 看到什么 → 结论 → 证据路径。
- 改了 `doc\pass与shader功能记录.md` 的，在文末「历史」追加一行 `2026-12-25 <改了什么>`。
- 拿不准的现象就写「待复测」，别猜；所有结论要能对应一个证据文件。