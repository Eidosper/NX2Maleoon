> **历史资料 · NX2Maleoon**　[原仓库 f081035](https://github.com/Eidosper/NX2Maleoon/blob/f0810351eab3910aecb1b6d3a0654e2d4d3b9529/doc/NX2Maleoon%E5%89%8D%E7%AB%AF%E9%87%8D%E6%9E%84%E8%AF%B4%E6%98%8E.md) 的脱敏阅读副本。历史命令和授权不沿用，当前结论见资料包 01 和 06。

# NX2Maleoon 前端重构说明（任务书）

日期：2026-12-25　状态：M1 完成；M2 壳+CLI 已验收（3.3 第 2 条随 M3 首轮 HQF 完成）；M3 进行中

## 1. 背景与目标

**现状**：移动端 HAP 前端沿用 NX2Harmony 的 ArkTS 壳（`entry/src/main/ets` ~400KB：设置、存档、作弊、触控、诊断面板），构建/签名临时复用 `temp\nx2h`（Python），每轮迭代 = `build_ohos_runtime.ps1` + hvigor 打整包（139MB）+ `hdc install -r`。迭代 MLN 时绝大多数改动只在 `libmain.so` 一个文件里。

**目标**：NX2Maleoon 自带一套极简前端，只做容器（启动链、后端切换、环境注入、迭代通道），不承载游戏/后端逻辑：

- 移动端（第一阶段）：极简鸿蒙 HAP。
- PC 端（第二阶段）：极简命令行工具，取代 `temp\` 脚本与 nx2h。

## 2. 已确认的决定

| 项 | 决定 |
|---|---|
| 包名 | **可配置、不写死**；默认沿用 `<bundle>`（设备上 14GB 的 files 数据原地可用）。换包名 = 新沙箱，需要重推游戏数据。 |
| 迭代通道 | **HQF 增量包为默认**（只替换已存在的 `libmain.so`，约 6.2MB）。不适用（新增 so / ArkTS / 资源 / 其它 so 变化）或安装失败 → 退回完整 HAP 安装。 |
| 壳文件化 | 暂不做（从 files 目录 dlopen 受命名空间限制、还要加 loader），留作以后可选。 |
| 极简前端范围 | 首页：[NVN]/[MLN] 切换 + 开始游戏 + 一行状态/日志摘要；内嵌原 settings/launcher ini 模板注入 `driver_env`；触控走 SDL 默认；不搬旧设置/存档/作弊/诊断页。 |
| **可 CLI 驱动（不靠截图和模拟点按）** | 新前端必须能被命令行直接驱动和观测：按后端/env 启动、**注入游戏输入**（按 A、方向、按键序列/长按等）、查询状态（进程 / 启动阶段 / 帧数 / 日志尾行）、抓图、切段拉日志。验收与调试流程不再依赖“截图判读 + `uitest uiInput click` 模拟点按”（旧 `temp\drive_run.ps1` 那种方式退役）。壳侧要暴露对应的状态/输入接口（NAPI 或运行时脚本输入 env），M2 起可用，M4 收口进 `nx2m` CLI。 |
| **真机安装确认** | **装 HAP 不用逐次询问**（用户 2026-12-25 明确）：`build_hap.ps1` 成功后可直接 `hdc install -r` 到真机验证；HQF 补丁同样直接 `build_hqf.ps1 -Push`。仅回滚到旧 HAP 或换包名（新沙箱）前说明影响即可。 |
| 文档 | 本文件、`doc\参考项目.md`、`doc\调试指南.md`；MLN 技术文档放 `doc\`，日志/证据放 `log\`（已 gitignore）。 |

**包名配置**（优先级从高到低）：

1. 命令行 `-Bundle`
2. 环境变量 `NX2M_BUNDLE`
3. `.\nx2m.local.json` → `app.bundleName`（默认 `<bundle>`）
4. 工程占位 `AppScope/app.json5` 的 `<bundle>`（中性占位，构建时被替换）

用到包名的地方统一走同一份配置：`build_hap.ps1`（已有 `-Bundle` / `$env:TOTK_OHOS_BUNDLE` 入口，统一到 `NX2M_BUNDLE`）、HQF 的 `patch.json`（bundleName / versionCode / versionName 必须与已装包一致）、推送 / 启动 / 截图 / 日志脚本（现在的 `temp\drive_run.ps1` 写死了 pkg）。

## 3. 移动端（第一阶段）

### 3.1 壳 HAP 内容

| 部件 | 内容 |
|---|---|
| 入口 | `EntryAbility`：`sdl.provideArkTSObjects(...)`；建 `filesDir/extracted/exefs`、`filesDir/game-botw`；`botw.setDisplayMaxHz`、`botw.start(filesDir)`；首次写 env.txt |
| 页面 | 单页：`[NVN] / [MLN]` 切换（写 `LARECOMP_BACKEND`）、`开始游戏`、一行状态（后端 / 进程状态 / 日志尾行） |
| 渲染 | `XComponent(SURFACE, libraryname='SDL3')` |
| native | `entry/src/main/cpp`：沿用 `botw_napi.cpp` 的最小集（setEnv / start / setDisplayMaxHz / hotApplySettings 等），裁掉设置、存档、作弊、手柄面板接口；CMake target `main` 的 POST_BUILD 继续把 `work\botwrecomp-ohos\libmain.so` 拷进 `libmain.so` |
| 配置 | 内嵌 `temp\orig_settings.json`、`temp\orig_launcher.ini` 作模板，启动前写 `driver_env`（`LARECOMP_BACKEND=...` 等）到 `settings.json` / `botwrecomp_launcher.ini` |
| 资源 | `AppScope\resources\base\media\app_icon.png`（679KB）、`entry\...\media\game_icon.png`（同图）、`startIcon.png`（234KB）；旧 `ic_*.svg` / `badge_*.svg` 不搬 |

### 3.2 迭代通道：HQF（默认）

适用：只改了 runtime / MLN 的 C 代码（→ `libmain.so`）。流程：

1. `scripts\build_ohos_runtime.ps1` → `work\botwrecomp-ohos\libmain.so`（~20MB）
2. strip → `libmain.so`（6.1MB）
3. `patch.json`：`app.bundleName` / `versionCode` / `versionName` 取已装包（`bm quickfix -q -b <bundle>` 可查，当前 1000000 / 0.1.0）；`patchVersionCode` **单调递增**（从 3000001 起；设备当前残留探针 3000001，下一次至少 3000002）
4. `libs/arm64-v8a/libmain.so`（完整 stripped .so，不用 diff.exe）
5. `java -jar app_packing_tool.jar --mode hqf --json-path patch.json --lib-path libs --out-path xxx-unsigned.hqf --force true`
6. `java -jar hap-sign-tool.jar sign-app ... -signCode 1`（与已装 HAP 同一 debug 证书 / Profile；材料从 `temp\nx2h` 的 `signing.material_for(bundle)` + `agc.decrypt_password` 取）
7. `hdc file send <hqf> /data/local/tmp/...` → `bm quickfix -a -f <path> -d -o` → `aa force-stop` → `aa start`
8. 校验：`bm quickfix -q -b <bundle>` 看 patch version code / native library path（`libs/arm64`）

必须装完整 HAP 的情况：ArkTS、资源、napi、`libSDL3.so`、`libshaderc_shared.so.1`、`libc++_shared.so`、`botwgame.so` 变化，或新增了 so；hqf 安装失败也退回 HAP。

注意：重装 HAP 会清掉已部署的补丁；`bm quickfix -r` 实测提示成功但 `-q` 仍可能显示旧补丁，以重装或更大 patchVersionCode 的覆盖为准。

### 3.3 验收标准

- NVN 下标题、加载提示页、读档后游戏画面与当前装的一致（截图对照）。
- 只推一次 hqf（不装 HAP）完成一轮 MLN 修改并成功启动。
- HAP 内无旧前端页面/资源；`app_icon` / `startIcon` 为从旧前端提取的图标。
- 改 `nx2m.local.json` 的 `bundleName` 后，构建 / patch.json / 推送脚本随之变化（不写死）。

## 4. PC 端（第二阶段）

- 一个 `nx2m` CLI（或一组脚本）：
  - `nx2m build runtime|gamelib|hap|hqf`
  - `nx2m push [--full]`：默认走 hqf，`--full` 强制整包 HAP
  - `nx2m run [--backend nvn|mln] [--env k=v,...]`：写 settings/launcher ini → force-stop → `aa start`
  - `nx2m input <seq>`：**注入游戏输入**（如 `a`=按 A、`a:500`=按住 500ms、`down,a`=方向+A 序列）；从标题→加载提示页→读档全用输入完成，不靠 `uitest uiInput click` 模拟点按
  - `nx2m status` / `nx2m wait <cond>`：查询或等待状态（进程存活、启动阶段、帧数 > 0、日志出现某行），脚本据此判成功/失败而不是截图看
  - `nx2m shot <file>`：`snapshot_display` + `hdc file recv`
  - `nx2m log <file>`：拉 `botwrecomp.log` 并按起始行切段
  - `nx2m env`：看/改 bundle、设备、hdc 端口
- 壳/运行时侧要为 CLI 暴露同一套能力：启动阶段与帧数（`bootStatus()` / `isStarted()`）已有；**输入注入**优先接运行时既有的脚本输入（env 脚本）或 `setPadKey` / `setTouchButton` 这类 NAPI，并可由 PC 侧经 `hdc`（`aa start` 参数 / `uitest` / 文件 / 端口）单条命令触发，无需改 HAP 重装。
- 取代 `temp\drive_run.ps1`、`temp\watch_run.ps1`（当前写死 pkg）和 `temp\nx2h`（签名材料读取可保留，最终直接调用 hap-sign-tool / app_packing_tool）。
- 配置文件统一放 `.\nx2m.local.json`（设备串号、hdc 端口、bundleName、测试编号前缀 nvn_/mln_）。
- PC 渲染容器最后做。

## 5. 阶段拆分

| 阶段 | 内容 | 出口 | 状态 |
|---|---|---|---|
| M1 | 配置（bundle 可调）+ HQF 脚本化 + 真实验证（内容不同的 libmain.so 走 hqf 生效） | 一条命令推 hqf 并看到新日志 | **完成 2026-12-25** |
| M2 | 极简 HAP 前端（NVN 正确） | 验收 3.3 前两条；NVN 标题/加载提示页/读档由 CLI 注入输入走通（不靠截图+模拟点按） | 实施中 |
| M3 | MLN 走 HQF 闭环迭代 | 下一轮 MLN 调试只用 hqf，验证同样用 CLI 驱动 | |
| M4 | PC 端 CLI | temp 脚本退役；`nx2m input/status/wait/shot/log` 齐备 | |

## 6. 风险与回滚

- HQF 补丁的 so 是否真的被加载：先用“内容不同的 libmain.so”（加一行版本日志）验证，再作为默认通道。
- HQF 仅支持 debug 签名应用（当前 HAP 即 debug 证书）；换正式签名后此通道不可用。
- 回滚：保留当前 HAP（artifacts/release/dev）与 `temp\` 脚本；任何一步失败都退回 `build_hap.ps1` + `hdc install -r`。
- 旧前端与 nx2h 暂时不删；`<NX2Harmony>` 也未动。

## 7. 实施记录

### M1（2026-12-25 完成）

- `nx2m.local.json`（仓库根，gitignore）：`device` / `hdcPort` / `app.bundleName` / `hqf.nextPatchVersionCode` / `testPrefix`。
- `backends\BOTW2MaleoonNative\scripts\nx2m_config.ps1`：公共配置解析（`Resolve-Nx2mBundle` 按 `-Bundle` > `NX2M_BUNDLE` > `nx2m.local.json app.bundleName` > `app.json5` 占位；`Get-Nx2mDevice` / `Get-Nx2mHdcPort` / `Get-Nx2mPython`（找带 cryptography 的 Python，不依赖 PATH 上的沙箱 python）/ `Get-Nx2mInstalledInfo` 解析 `bm quickfix -q`）。
- `native-harmonyos\build_hap.ps1`：包名改走 `nx2m_config.ps1`（`-Bundle` / `NX2M_BUNDLE` / 配置），保留 `TOTK_OHOS_BUNDLE` 旧入口；打印 `bundle: <name>`。
- `native-harmonyos\build_hqf.ps1` + `sign_hqf.py`：一条命令完成 strip → patch.json → app_packing_tool(hqf) → hap-sign-tool(sign-app + verify-app) → 落盘 `artifacts\release\<Tag>\botwrecomp-<Tag>.hqf`；`-Push` 走 `hdc file send` + `bm quickfix -a -f <hqf> -d -o` 并用 `bm quickfix -q` 确认新 `patchVersionCode`；`-Run` 仅 `aa force-stop` + `aa start`。`patchVersionCode` 自动 = `max(已装补丁 + 1, nx2m.local.json hqf.nextPatchVersionCode, 3000002)`。
- 构建标记：`overlay\runtime\nvn\vulkan\device.c` 在 `android_log_file()` 之后加 `LOG("[nx2m] runtime build %s %s\n", __DATE__, __TIME__)`（不能放 `plat_reserve_guest`：开日志前的 early 缓冲只保留首行且只在日志文件首次创建时落盘，实测丢行）。日志里可直接看到当前跑的是哪次构建的 `libmain.so`。
- 真机验证（设备 patch 3000001 残留 → 依次推到 3000002、3000003）：
  - `build_hqf.ps1 -Tag m1probe -Push` 输出 `pushed: ... now runs patch version code 3000003`；
  - 用旧前端启动（`temp\drive_run.ps1`，NVN），日志出现 `02:58:09.879 [nx2m] runtime build Dec 25 2026 02:57:16` → 补丁里的 libmain 确实被加载（02:57 构建，HAP 内的是 02:04 的）；证据 `log\evidence-20261225-m1-hqf\`。
  - 包名解析已单测（实验 `0003 bundle-config-resolve`）：`-Bundle` / `NX2M_BUNDLE` / config 三条路径均生效；`NX2M_BUNDLE=nx2h.custom.one` 时 `build_hqf.ps1` 以该包名查已装包并报未安装（不写死）。
  - 实验编号：`0001 hqf-stamp-early`（无效，打点位置不可观测）、`0002 hqf-stamp-openlog`（成功），见 `doc\实验记录.md`。
- 设备现状：已装 HAP（旧前端）+ HQF 3000003（libmain 带构建标记）。下一步 M2 装新 HAP 前需用户确认。

### M2（2026-12-25 实施中：壳 + CLI 已验收，3.3 第 2 条随 M3 首轮 HQF 完成）

- 极简壳：`entry\src\main\ets` 只留 `pages\Index.ets`（单页：NX2Maleoon 标题 / `[NVN]` `[MLN]` 切换 / `开始游戏` / 一行状态）、`entryability\EntryAbility.ets`、`common\Device.ets`；旧 `components\`、`diagnostics\`、`pages\Game.ets`、`cpp\movie_selftest.c`、`ic_*/badge_*.svg`、`movie_test.webm` 删除；保留 `app_icon.png` / `game_icon.png` / `startIcon.png`。
- `cpp\botw_napi.cpp` 只留 `setEnv / start / setDisplayMaxHz / hotApplySettings / isStarted / gameVersion / bootStatus`；`botwrecomp` 目标只编 `botw_napi.cpp` + ace_napi；`main` 占位目标 POST_BUILD 拷 `work\botwrecomp-ohos\libmain.so`。
- 模板：`rawfile\botwrecompandroid.ini`（运行时真正读的 ini，含 `driver_env`，模板清空 `gpu_model`/`driver_env`）、`botwrecomp_launcher.ini`、`settings.json`。开始游戏时写入 `driver_env` = `LARECOMP_BACKEND=<nvn|mln>`（MLN 补 `LARECOMP_MLN_VK=1`，NVN 删），并接受 CLI 传来的额外 token；旧文件里残留的 `LARECOMP_TEST_ID/CODE` 不再带入下一次启动。
- **CLI 通道**（§2 要求落地）：
  - CLI → App：`aa start -b <bundle> -a EntryAbility --ps nx2m <base64(json)>`，`EntryAbility.onNewWant/onCreate` 解码进 `AppStorage('nx2m.cmd')`，页面 `@StorageLink @Watch` 执行；应用在跑时同一 pid（只进 `onNewWant`）。命令：`start{backend,env}` / `input{keys}` / `stop`。
  - App → CLI：页面每 500 ms 写 `filesDir\nx2m_status.json`（`ts/boot/cmdSeq/started/backend/stage/frames/elapsed/inputUntil/inputActive/notice/logTail`）。hdc shell（uid 2000）只能读应用沙箱、写不了，所以命令不走文件。
  - 输入注入：运行时自带 `LARECOMP_INPUT="<frame>:<BUTTON>:<frames>,..."`（`hle\input.c`，frame=`renderer_present_count()`=`bootStatus().frames`）。壳按「`bootStatus().frames` + 8」把相对序列（`A`、`A:20`、`UP+A:6`、`WAIT:30`）换算成绝对帧 `setenv`，序列跑完自动清掉 `LARECOMP_INPUT`。
  - PC 侧：`scripts\nx2m.ps1`（`env/launch/start/run/input/wait/status/shot/log/stop`，复用 `nx2m_config.ps1` 的 device/bundle/port）。`run` = force-stop → aa start → start(backend/env) → 等 frames≥1。
- 验证（实验 `0004 m2-nvn-cli`）：`nx2m.ps1 run -Backend nvn -EnvExtra "LARECOMP_TEST_ID=0004 LARECOMP_TEST_CODE=m2-nvn-cli"` → 24 s 到标题页 30 FPS（浮窗 `#0004 m2-nvn-cli`）→ `input "A"` ×3 → 存档列表「读取哪个数据?」→ 确认「是否读取此数据? 开始」→ 加载提示页「准星的操作 / Next tips A」→ 洞窟读档画面。全程无截图判读、无 `uitest` 模拟点按；证据 `log\evidence-20261225-0004-m2-nvn-cli\`。
- 用户决定（2026-12-25）：**装 HAP 不用逐次询问**，`build_hap.ps1` 后直接 `hdc install -r`。
- 设备现状：已装 M2 HAP（含 CLI 通道，03:14 构建），patch code 0。
