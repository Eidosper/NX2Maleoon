# NX2Maleoon 前端重构说明（任务书）

日期：2026-12-25　状态：M1 已完成，M2 实施中

## 1. 背景与目标

**现状**：移动端 HAP 前端沿用 NX2Harmony 的 ArkTS 壳（`entry/src/main/ets` ~400KB：设置、存档、作弊、触控、诊断面板），构建/签名临时复用 `temp\nx2h`（Python），每轮迭代 = `build_ohos_runtime.ps1` + hvigor 打整包（139MB）+ `hdc install -r`。迭代 MLN 时绝大多数改动只在 `libmain.so` 一个文件里。

**目标**：NX2Maleoon 自带一套极简前端，只做容器（启动链、后端切换、环境注入、迭代通道），不承载游戏/后端逻辑：

- 移动端（第一阶段）：极简鸿蒙 HAP。
- PC 端（第二阶段）：极简命令行工具，取代 `temp\` 脚本与 nx2h。

## 2. 已确认的决定

| 项 | 决定 |
|---|---|
| 包名 | **可配置、不写死**；默认沿用 `nx2h.ujx94pc.botw`（设备上 14GB 的 files 数据原地可用）。换包名 = 新沙箱，需要重推游戏数据。 |
| 迭代通道 | **HQF 增量包为默认**（只替换已存在的 `libmain.so`，约 6.2MB）。不适用（新增 so / ArkTS / 资源 / 其它 so 变化）或安装失败 → 退回完整 HAP 安装。 |
| 壳文件化 | 暂不做（从 files 目录 dlopen 受命名空间限制、还要加 loader），留作以后可选。 |
| 极简前端范围 | 首页：[NVN]/[MLN] 切换 + 开始游戏 + 一行状态/日志摘要；内嵌原 settings/launcher ini 模板注入 `driver_env`；触控走 SDL 默认；不搬旧设置/存档/作弊/诊断页。 |
| 文档 | 本文件、`doc\参考项目.md`、`doc\调试指南.md`；MLN 技术文档放 `doc\`，日志/证据放 `log\`（已 gitignore）。 |

**包名配置**（优先级从高到低）：

1. 命令行 `-Bundle`
2. 环境变量 `NX2M_BUNDLE`
3. `D:\NX2Maleoon\nx2m.local.json` → `app.bundleName`（默认 `nx2h.ujx94pc.botw`）
4. 工程占位 `AppScope/app.json5` 的 `nx2h.u000000.botw`（中性占位，构建时被替换）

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
  - `nx2m shot <file>`：`snapshot_display` + `hdc file recv`
  - `nx2m log <file>`：拉 `botwrecomp.log` 并按起始行切段
  - `nx2m env`：看/改 bundle、设备、hdc 端口
- 取代 `temp\drive_run.ps1`、`temp\watch_run.ps1`（当前写死 pkg）和 `temp\nx2h`（签名材料读取可保留，最终直接调用 hap-sign-tool / app_packing_tool）。
- 配置文件统一放 `D:\NX2Maleoon\nx2m.local.json`（设备串号、hdc 端口、bundleName、测试编号前缀 nvn_/mln_）。
- PC 渲染容器最后做。

## 5. 阶段拆分

| 阶段 | 内容 | 出口 | 状态 |
|---|---|---|---|
| M1 | 配置（bundle 可调）+ HQF 脚本化 + 真实验证（内容不同的 libmain.so 走 hqf 生效） | 一条命令推 hqf 并看到新日志 | **完成 2026-12-25** |
| M2 | 极简 HAP 前端（NVN 正确） | 验收 3.3 前两条 | 实施中 |
| M3 | MLN 走 HQF 闭环迭代 | 下一轮 MLN 调试只用 hqf | |
| M4 | PC 端 CLI | temp 脚本退役 | |

## 6. 风险与回滚

- HQF 补丁的 so 是否真的被加载：先用“内容不同的 libmain.so”（加一行版本日志）验证，再作为默认通道。
- HQF 仅支持 debug 签名应用（当前 HAP 即 debug 证书）；换正式签名后此通道不可用。
- 回滚：保留当前 HAP（artifacts/release/dev）与 `temp\` 脚本；任何一步失败都退回 `build_hap.ps1` + `hdc install -r`。
- 旧前端与 nx2h 暂时不删；`D:\NX2Harmony` 也未动。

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