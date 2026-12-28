# hy4flash 任务派单 · 第十六期：推送 b246 验证 slot6 水潭（P0）+ b246 后两组存档四角度复核 / 第一组 NVN 补拍

> 交单格式：回单写 `doc\HY41任务回单\HY41F-第十六期结果回单.md`；证据放 `log\HY41F-evidence-20261228-<编号>-<代号>\`（HY41F- 前缀）；实验号从 **0264** 起顺排（0263 及以前已被主线占用，回单写清条 ↔ 实验号）。
> 前置：读 `doc\HY41任务回单\HY41F-第十五期结果回单.md`、`doc\卡点清账-20261228.md`、`doc\下一阶段准备-L2-L4.md`、`doc\已知问题与潜在风险-优先级清单.md`。
> 纪律：**本单只做设备验证与证据采集，不改 C 代码、不 rebuild、不推其他包**；用户已授权本轮可推 **b246 预构建 HQF**（仅此一个包）。开工先 `nx2m.ps1 status` 确认设备空闲；测试中不退出 app（切后端/换槽除外）；收尾 `nx2m.ps1 stop`，**绝不锁屏**（鸿蒙 PC 锁屏无法自动解锁）。
> 设备当前状态（主 agent 下单时）：`hdc list targets` 已在线 `7QB0226728001177`；`nx2m status` 曾见 `app=alive pid=10966 started=False frames=0`（非 nx2m 启动的残留进程）；`bm quickfix -q` 显示当前 patch **3000044**（b245）。主 agent 本轮不占用设备，等你回单。

## 0. T0（先做）：推送 b246 HQF 并确认生效

- 预构建包：`D:\NX2Maleoon\backends\BOTW2MaleoonNative\artifacts\release\b246\botwrecomp-b246.hqf`
  - `patchVersionCode=3000045`（叠在 3000044 上），5,471 KB，sha256 前缀 `23eceb462ce7bbf4`，`verify-app ok`；对应 `libmain.so` 16,979,048 B。
  - 若当前设备 `bm quickfix -q -b nx2h.ujx94pc.botw` 不是 `patch version code: 3000044`，**不要硬推**，先回报当前版本。
- 先清理残留进程（不要锁屏）：
  ```powershell
  pwsh -File D:\NX2Maleoon\backends\BOTW2MaleoonNative\scripts\nx2m.ps1 stop
  # 或 hdc -t 7QB0226728001177 shell "aa force-stop nx2h.ujx94pc.botw"
  ```
- 手工推预构建 HQF（与 `build_hqf.ps1 -Push` 同一流程；不要重跑 build）：
  ```powershell
  $dev='7QB0226728001177'
  $hqf='D:\NX2Maleoon\backends\BOTW2MaleoonNative\artifacts\release\b246\botwrecomp-b246.hqf'
  $remote='/data/local/tmp/nx2m/botwrecomp-b246-3000045.hqf'
  hdc -t $dev shell "aa force-stop nx2h.ujx94pc.botw"
  hdc -t $dev shell "mkdir -p /data/local/tmp/nx2m"
  hdc -t $dev file send $hqf $remote
  hdc -t $dev shell "bm quickfix -a -f $remote -d -o"
  hdc -t $dev shell "bm quickfix -q -b nx2h.ujx94pc.botw"   # 必须看到 patch version code: 3000045
  ```
- 生效确认：`nx2m status` 与新 `botwrecomp.log` 开头应有新的 `[nx2m] runtime build ...` 标记（与本机 `work\libmain.so` mtime 对应）；若 push/apply 失败，停止并回报，不要自行重签或重装 HAP。

## 1. T1（P0，最高优先，先给中间回单）：slot6 水潭 b246 验证

- 直接运行主 agent 准备的脚本（已 `py_compile`；脚本内部会 `status` 检查、`run -Backend mln -SavePoint group2`、选第 6 槽、稳态 150 s、抓 0/90/180/270 四角度、收日志）：
  ```powershell
  & 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe' `
    D:\NX2Maleoon\work\cli\b246\verify_slot6.py
  ```
- 预期产物（在 `work\cli\b246\`）：`s6_mln_b246_a0.jpg` / `a90` / `a180` / `a270`、`s6_list.jpg`、`b246_depth_feedback.txt`、`b246_s6_dfsk.log`、`b246_log_tail.txt`、`verify_slot6_run.log`。跑完把证据复制到 `log\HY41F-evidence-20261228-0264-b246-s6\`。
- 脚本已把主水面 `003bf0cb` 的 dfsk 合并在同一轮（`LARECOMP_MLN_DUMPFS=003bf0cb DF_ONLY=1 DF_FULL=65536 DUMPFS_FROM=1200 NOPASSPNG=1`），**不要为同一验证重复启动第二次；不要用 `probe24.py` 另开一轮，除非主 agent 要求**。
- 判读并回报（先给 T1 中间结论，不用等 T2/T3 全部跑完）：
  1. **四角度对照**：与 `log\HY41F-evidence-20261228-0246-s6\NVN\HY41F-15-1-s6-nvn-a{0,90,180,270}.jpg` 比，slot6 水潭是否出现/恢复；a0 干河床是否变回水面；崖壁/坡面灰白横带是否消失；水色/波纹/反射/岸边过渡/水底阴影是否改善。
  2. **日志**：`b246_depth_feedback.txt` 是否有 `[mln] depth-feedback drop scopes=...`；记录行数/首行内容，确认是 per-submit 而非重复累计。
  3. **主水面 dfsk**：`b246_s6_dfsk.log` 是否有 `003bf0cb` 的 `dfsk #` / `rt` / `fstex` 记录；若有，摘录关键行（`fs=003bf0cb` 的 n/inst/rt/depth/fstex），供主 agent 判读；若没有记录也照实写。
  4. 若水面仍缺失或仍有灰白横带：停止扩外围尝试，先把四角度原图 + `b246_s6_dfsk.log` 关键行 + 截图差异描述交回；不要用旧 `916ac5ca` 当主水面（它是瀑布/水纹小片）。

## 2. T2（T1 后）：b246 上 group2 六槽 × 四角度复核

- 用主 agent 脚本抓 b246 上 group2 全 6 槽 MLN 四角度（每槽约 3.5 min；脚本 MLN 旋转步长 S-045 = `RSTICK_RIGHT:20`）：
  ```powershell
  & 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe' `
    D:\NX2Maleoon\work\cli\b246\next_phase_capture.py `
    --save-point group2 --backend mln --slots 1,2,3,4,5,6 `
    --out D:\NX2Maleoon\work\cli\b246\next_captures
  ```
- 生成与第十五期 NVN 的配对指标/拼图：
  ```powershell
  & 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe' `
    D:\NX2Maleoon\work\cli\b246\next_phase_compare.py `
    --group group2 --mln-dir D:\NX2Maleoon\work\cli\b246\next_captures `
    --out D:\NX2Maleoon\work\cli\b246\next_phase_b246
  ```
- 回单要求：每槽一行总表（四角度：一致 / 差一点 / 差很多；残影；与 b223 第十五期旧 MLN 相比是否改善）；重点记录 **slot6 水面**、**槽1/4 暗部/阴影**、**槽3 高草偏暗**、**slot2/4/5 远山雾/远景/阴影**；同时检查旋转后瞬时图（若你用自己抓图流程，保留 `-t1` 或旋转后 ≤1.5 s 图用于残影判断）。
- 证据复制到 `log\HY41F-evidence-20261228-0265-...` 起（按槽顺排实验号），每槽至少给出四角度与代表性并排图。

## 3. T3（与 T2 同轮或之后）：第一组 plateau-1226 的 NVN 缺口补拍（slot2、slot5 的 a90/a270）

- 现有参考：slot1/3/4 四角度齐全（`0222-slot{1,3,4}-4ang`）；slot2 复用 `0223-s2-fog` 的 a0/a180、slot5 复用 `0225-s5-moss` 的 a0/a180；**只缺 slot2/slot5 的 a90/a270**。
- 用脚本补拍（`next_phase_capture.py` 已修正：`--backend nvn` 用 S-045 的 `RSTICK_RIGHT:30`，MLN 用 20；若 NVN 启动/稳态不足，可加 `--boot-wait 60 --steady-wait 120`）：
  ```powershell
  & 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe' `
    D:\NX2Maleoon\work\cli\b246\next_phase_capture.py `
    --save-point plateau-1226 --backend nvn --slots 2,5 `
    --out D:\NX2Maleoon\work\cli\b246\group1_refs --prefix HY41F-ref
  ```
- 要求：每槽四角度都抓（会得到 `HY41F-ref-s2-nvn-a{0,90,180,270}.jpg`、`HY41F-ref-s5-nvn-a{0,90,180,270}.jpg`）；核对指南针/小地图约 90° 步进，不要用不足 90° 的图硬当参考；若角度不齐按实记录并补拍一次，不反复校准到崩。证据放入 `log\HY41F-evidence-20261228-0266-refs\`（或按回单编号）。

## 4. T4（有余力再做）：第一组 MLN 四角度复核 + 专项观察

- plateau-1226 五槽 MLN 四角度（b246）：
  ```powershell
  & 'C:\Users\Ei\AppData\Local\Programs\Python\Python313\python.exe' `
    D:\NX2Maleoon\work\cli\b246\next_phase_capture.py `
    --save-point plateau-1226 --backend mln --slots 1,2,3,4,5 `
    --out D:\NX2Maleoon\work\cli\b246\plateau_captures
  ```
  与 `group1_refs` + 0222/0223/0225 参考逐槽对照；重点 slot2 雾（#7）、slot3 苔蔓透明度（#9/#18）、slot4 蓝块/旋转残影（#5/#11/#17）。不要求专门 skipfs 归因。
- T4 若做，另用 `work\cli\b246\next_phase_diag.py` 做 slot2 雾链 dfsk（`--save-point plateau-1226 --slot 2 --keys c93c9179,8c42c9bc,6e5c0c0e,2a77d31a,bc2a2a27 --tag fog_s2`）或 slot3 苔蔓 dfsk（`--keys be21f3bb --tag moss_s3`），仅在主流程 T1–T3 完成后做，禁止与 T1 同时抢设备。
- 若顺手遇到：读档左下 6 点 loading / 区域名横幅模糊高亮序列、林克残影、slot3 旋转后图层残影，按第十五期的要求存图并在回单专段记录（含角度/时间/是否瞬时可见）。

## 5. 回单与收尾

- 回单 `doc\HY41任务回单\HY41F-第十六期结果回单.md`：至少包含
  1. T0：b246 push 前后 `bm quickfix -q` 输出（patch 3000045 已生效）、runtime build 标记；
  2. T1：slot6 四角度逐角度判定 + `b246_depth_feedback.txt` 行数/样例 + `b246_s6_dfsk.log` 的 `003bf0cb` 关键行；
  3. T2：group2 六槽四角度总表（b246 vs 0241–0246 NVN）、指标 `metrics.csv` 路径；
  4. T3：slot2/5 NVN 补拍路径与角度核对结果（若做 T4 则附第一组五槽表）；
  5. 你判定的「b246 后最值得主 agent 优先修的 3 个残余差异」。
- 每完成 T1 就先回报中间结论；如果某步卡住/设备掉线/包不生效，立即写清现象 + 截图/日志尾并停止，不要自行换包或重装。
- 收尾只 `nx2m.ps1 stop` / `aa force-stop`；不锁屏、不写存档、不动 `files/save`。