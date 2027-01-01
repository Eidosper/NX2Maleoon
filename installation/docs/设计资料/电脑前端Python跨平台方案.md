# 电脑前端方案：Python 跨平台（含 macOS / Linux）安装与工具链设计

**日期**：2026-12-30  
**状态**：v2 定位修订（玩家版 release 安装器为主，保留 v1 底层/开发者模式）  
**目标**：release 形态交付**已编译好的 HAP**（同时支持用户重新编译）；Python / hdc / Java 等依赖全部集成进安装包，用户无需自行安装工具链；玩家侧只暴露极简选项。

---

## 0. v2 定位修订：玩家版 release 安装器（2026-12-30）

> 本章为最新产品定位，与下文 v1（开发者/CLI 视角）冲突处以本章为准；v1 内容保留作为底层架构与「开发者模式」的依据。

### 0.1 产品定位

| 模式 | 面向 | 界面 | 能力 |
|---|---|---|---|
| **玩家模式（默认）** | 普通玩家 | 收敛为 5 步向导，不出现 CLI/后端/日志/构建选项 | 已编译 HAP + 签名材料 + 游戏本体/DLC 一键安装 |
| **开发者模式（高级开关）** | 开发者/测试 | 展开 CLI、构建、后端切换、status/log/shot、存档点 | 沿用下文 v1 的 Python 底层，构建走本机 Windows 或远程构建节点 |

CLI 通道（`python -m nx2m ...`）作为内部/高级入口**保留**，不在玩家主界面露出。

### 0.2 依赖集成（用户零安装）

发布包按平台分 `win-x64` / `mac-arm64` / `linux-x64`，用 PyInstaller 或 Nuitka 打包为单文件/目录应用，内置：

- Python 运行时（已打包进可执行）、`hdc` 对应平台二进制；
- Java 17 运行时（AGC `keytool` 与 `hap-sign-tool.jar` 需要）+ OHOS `app_packing_tool.jar` / `hap-sign-tool.jar`；`llvm-strip` 仅在 HQF 增量时按需使用；
- 已编译好的 release HAP 作为内置资源。

> 注意核查华为 SDK jar 与 JRE 的再分发许可；若不允许随包分发，改为首次运行时按需下载工具组件。

### 0.3 玩家侧流程（只有这些选择）

1. **连接设备（自动）**：内置 hdc 检测设备/UDID/剩余空间/端口，无需用户配置。
2. **登录华为网页获得签名材料**：复用旧 `nx2h/agc.py` 的浏览器登录 + 本地回调流程，自动注册设备 UDID、按包名申请 debug `.p12/.cer/.p7b`；自动校验 profile 的 bundle 与包名一致、设备 UDID 在列、未过期。
   - 跨平台改造点：旧 `agc.py` 的 `_dpapi` 依赖 Windows `crypt32`，macOS/Linux 改系统钥匙串（`keyring`）或 0600 权限本地文件；其余 `urllib` + `http.server` 回调逻辑本就跨平台。
3. **命名包名（含改名提示）**：默认 `nx2h.ujx94pc.botw`。用户改名时明确提示三件事：**换包名 = 新沙箱，游戏本体与存档需重新推送**；**必须按新包名重新申请签名材料并重签 HAP**；**旧存档建议先备份/导出**。
4. **选择游戏位置**：支持已解压目录（`exefs`/`romfs` + `aoc1`/`aoc2`）或 NSP/NSZ/XCI/XCZ 等压缩包；**仅当选择压缩包时**显示「选择 `prod.keys`（可选）」——已解压好的游戏不需要选。复用旧 `nx2h/scan.py` 与 `vendor/switchfs` 做格式识别与解包，并校验版本（BOTW 1.9.0）与 DLC。
5. **推送 HAP + 游戏本体 + DLC**：进度显示、按大小/哈希跳过已存在相同文件、失败重试、完成后校验；`files/save` 永不触碰。

### 0.4 改名与重签的技术链路（必须做实）

预编译 HAP 里的 `bundleName` 写在 `AppScope/app.json5`，不能在已签 HAP 上直接改字符串。改名链路为：

```text
解包内置 HAP -> 改 app.json5 的 bundleName -> app_packing_tool.jar 重打包
    -> 按新包名从 AGC 申请 profile -> hap-sign-tool.jar 重签 -> hdc install -r
```

因此「包名」必须在「签名材料」之前确定，签名材料依赖 **包名 + 设备 UDID**；换包名后本体与存档无法沿用同名沙箱。

### 0.5 与旧 nx2h 的复用边界

旧 `nx2h`（32 py / 467 KB）已跑通最难的两块：**AGC 网页登录自动签名**、**游戏格式识别与解包**。新玩家版以它为功能参照重写并精简：

- 复用思路/模块：`agc.py` 登录与材料申请、`scan.py` + `vendor/switchfs` 识别/解包、`device.py` 的 hdc 推送与跳过同文件；
- 不搬：winget 环境修复、mirrors 测速、多游戏库、eShop 图标、DevEco 自动签名引导工程、常驻 PySide6 GUI 的复杂面板；
- 与 v1 共用同一套 Python 底层（`hdc` / `signing` / `data` / `shell_proto`），玩家模式只是 UI 裁剪。

### 0.6 v2 待确认

1. 签名材料是否直接沿用旧 `agc.py` 的 AGC 网页登录自动申请（含设备 UDID 注册），还是提供「手动导入已有 `.p12/.cer/.p7b`」作为降级入口？
2. 首次分发是否内置华为 jar/JRE，还是按需下载（许可与包体积权衡）？
3. 「支持用户重新编译」是否仅通过开发者模式（远程 Windows 构建节点）提供，还是要在玩家版里也放一个「重新编译」按钮？

---

## 1. 现状与分层判断

| 能力 | 现有载体 | 平台依赖 | Python 跨平台可行性 |
|---|---|---|---|
| 设备控制 / 状态 / 输入 / 抓图 / 拉日志 / 存档点 | `nx2m.ps1`（364 行） | 仅 `hdc` + HTTP/文件通道，无 Windows 专用调用 | **完全可行** |
| HQF 打包与签名 / 推送 | `build_hqf.ps1` + `sign_hqf.py` | Java + `app_packing_tool.jar` / `hap-sign-tool.jar` + `llvm-strip` + `hdc`；现有脚本写死 `C:\Program Files\Huawei\DevEco Studio` 与 `.exe` | **可行**，路径全部配置化即可 |
| 配置解析 | `nx2m_config.ps1` | 纯 JSON + 环境变量 | **完全可行** |
| 整包 HAP 构建 | `build_hap.ps1` | PowerShell + `signing.apply/restore` 改工程 `build-profile.json5` + hvigor（Windows 工具链） | **不搬**；保留在 Windows 构建机 |
| runtime / gamelib / SDL3 / deps 构建 | `build_ohos_runtime.ps1`、`build_gamelib_ohos.ps1`、`build_sdl_ohos.ps1`、`fetch_ohos_deps.ps1` | PowerShell + Windows 路径 + OHOS NDK | **不搬**；由构建机承担或远程调用 |
| 游戏数据部署（14 GB） | 手工 / `nx2h` | `hdc file send`，支持跳过同文件 | **完全可行** |

**核心设计结论**：把电脑前端分成「**设备侧前端**（全平台 Python）」与「**构建侧后端**（Windows 构建节点）」。Mac 用户只需装 Python + hdc + Java，通过远程构建节点拿 `libmain.so` / `.hap`，其余安装、签名、推包、驱动、取证据全在本机完成。这样既满足「方便 Mac 等系统使用」，又不假装 Mac 能直接跑 Windows 专用构建脚本。

---

## 2. 安装步骤全清单（用户侧要做什么）

按角色分两种：改 C 代码的**开发者**，以及只跑测试/验收的**使用者**。共 8 步，其中 2–5 是装一次的基础设施，6–8 是每次换机/换包/换设备才需要重做。

| 步骤 | 内容 | 开发者（Win/Mac） | 使用者（Win/Mac） | 说明 |
|---|---|---|---|---|
| 0 | Python 3.10+ 与 `pip`/`uv` | 必需 | 必需 | 唯一强制运行时；建议虚拟环境或 `uv tool install` |
| 1 | 安装电脑前端包 | 必需 | 必需 | `pip install -e .`（仓库开发）或 `pip install nx2m`；只装纯 Python 依赖（标准库 + `cryptography` + `click`，GUI 为可选 extra） |
| 2 | 安装 `hdc` 工具链 | 必需 | 必需 | 从华为 HarmonyOS SDK command-line tools 获取对应平台版本；只需 `hdc` 可执行 |
| 3 | 准备 Java 17 + OHOS 打包/签名工具（可选） | 需要打 HQF/HAP 时必需 | 不需要（收现成包即可） | Windows：DevEco SDK 内 `jbr` + `toolchains/lib/*.jar`；Mac/Linux：系统 JDK + 从 SDK 取 jar + `llvm-strip`；路径由 `nx2m init` 配置 |
| 4 | 初始化配置 | 必需 | 必需 | `nx2m init` 生成 `nx2m.local.json`（gitignored）：device / hdcPort / bundleName / 工具路径 / 签名材料路径 / 数据目录 |
| 5 | 环境自检 | 必需 | 必需 | `nx2m doctor`：逐项检查 Python 依赖、hdc、设备连接、端口、包名、已装版本/patch code、签名材料有效期、数据根在位；给出逐条修复建议，不静默失败 |
| 6 | 导入调试签名材料（可选） | 打 HQF 时必需 | 不需要 | `nx2m keys import <dir>` 导入 `.p12/.cer/.p7b`（不进仓库）；或由 Windows 构建机代签后回传已签 HQF |
| 7 | 安装 HAP / 推送 HQF | 必需 | 必需 | `nx2m install`（完整 HAP，仅换壳/资源/新增 so 时）或 `nx2m push`（默认 HQF，只换 `libmain.so`）；装包无需逐次询问 |
| 8 | 部署游戏数据（约 14 GB，一次性） | 换包名/新机时必需 | 同左 | `nx2m data push <dir>`：按大小/哈希跳过已存在相同文件；`files/save` 永不被覆盖 |

> 额外一步（仅 Mac/Linux 开发者）：配置远程构建节点 `nx2m init --build-host <winbox>`，之后 `nx2m build runtime --remote` 在 Windows 上编译并把 `libmain.so` 拉回本机。

---

## 3. Python 包结构与命令设计

```
nx2m/                         # pyproject.toml，Python >= 3.10
  __main__.py                 # python -m nx2m
  cli.py                      # argparse 子命令 + --json 输出（脚本可消费）
  config.py                   # 配置优先级：CLI > env > nx2m.local.json > app.json5 占位
  doctor.py                   # 环境自检与修复建议
  backends/
    hdc.py                    # HdcClient：HDC_SERVER_PORT、-t <device>、shell/file/snapshot_display
    shell_proto.py            # --ps nx2m <base64(json)> 下发 + nx2m_status.json 轮询
    signing.py                # Java + hap-sign-tool.jar / app_packing_tool.jar，口令脱敏
    hqf.py                    # strip -> patch.json -> packing -> sign -> hdc send -> bm quickfix
    build.py                  # 本地 Windows 构建 / SSH 远程构建节点
    data.py                   # 游戏数据推送（跳过相同文件）、settings/ini 覆盖前备份
    platform.py               # Win / macOS / Linux 工具定位（无写死 .exe / C:\ 路径）
  commands/                   # 与 nx2m.ps1 对齐的子命令实现
```

**命令集**（保留 `nx2m.ps1` 现有语义，新增 `init / doctor / install / push / build / keys / data`）：

| 分组 | 命令 |
|---|---|
| 安装与自检 | `init`、`doctor`、`env`、`keys import/status`、`data push` |
| 构建与推送 | `build runtime\|gamelib\|hap\|hqf [--remote <host>]`、`install`（HAP）、`push`（HQF，默认） |
| 运行与驱动 | `launch`、`start -Backend nvn\|mln\|mln-vk [-EnvExtra ...]`、`run [-SavePoint ...]`、`input`、`wait`、`stop` |
| 观测与证据 | `status [--json]`、`shot <file>`、`log <file> [--since N]` |
| 存档点 | `saves`、`snap`、`pushpoint`、`restore`、`delpoint` |

`--json` 与事件流输出延续旧 nx2h「`--progress json`」思路，供脚本/自动化消费；判定不依赖截图。

---

## 4. 关键设计原则（对齐项目已定约定）

1. **路径全配置化**：`device`、`hdcPort`、`bundleName`、`devEcoRoot`、`java`、`llvmStrip`、`signingDir`、`dataDir` 一律走配置与环境变量，不写死 Windows 路径；解析优先级沿用 `nx2m_config.ps1`（CLI > `NX2M_*` env > `nx2m.local.json` > `app.json5` 占位）。
2. **不修改工程文件**：废弃 `signing.apply/restore` 写 `build-profile.json5` 的做法（H-8/P-5 教训）；HQF 签名直接调 jar，整包 HAP 构建留在 Windows 构建机。
3. **零系统级污染**：不写注册表、不改系统 PATH、不装驱动；Mac 上用 `pipx`/`uv tool` 隔离安装，密钥放 `~/.nx2m/keys/` 或用户指定路径。
4. **覆盖前备份**：`driver_env` 注入或模板重置 `settings.json` / 两个 ini 前，先备份到 `files/` 或 evidence 目录（补 H-9）；`files/save` 永不触碰。
5. **截图只作证据**：启动阶段、帧数、日志判定走 `nx2m_status.json` 与 `botwrecomp.log`；输入注入走 `LARECOMP_INPUT` 相对帧，不靠坐标点击。
6. **安全红线**：密钥、口令、Profile 不进 Git；输出日志对口令脱敏；结束只 `aa force-stop`，**绝不锁屏**；装 HAP / 推 HQF 无需逐次询问。
7. **后端取值对齐**：三档 `nvn` / `mln` / `mln-vk`（对应设计稿 NVN / MLN / MLN-Vulkan），启动前注入 `LARECOMP_BACKEND`（及 MLN 路径的 `LARECOMP_MLN_VK`）。

---

## 5. 远程构建节点（Mac 开发者的关键拼图）

```
macOS / Linux 本机                        Windows 构建节点
-----------------                        ----------------
nx2m build runtime --remote winbox  --->  SSH 执行 build_ohos_runtime.ps1
        <--- 回传 work/botwrecomp-ohos/libmain.so ---
nx2m push                                (本地 Java + jar 打 HQF 并签名)
        ---> hdc file send + bm quickfix -> 真机
nx2m run -Backend nvn                    (驱动、取证据全在本机)
```

- 配置：`nx2m.local.json` 增加 `build.host`、`build.user`、`build.remoteRoot`；无构建节点时 `build` 命令明确报「需在 Windows 上先产出 libmain.so」，不静默降级。
- 也可完全不用远程：构建机上跑 `build_hqf.ps1` 产出已签 `.hqf`，Mac 侧只 `nx2m install <hap>` / `nx2m push <hqf>`，纯测试角色零工具链负担。

---

## 6. 分阶段落地

| 阶段 | 内容 | 出口 |
|---|---|---|
| P0 | 平移 `nx2m.ps1` 全部命令到 Python（`hdc` / `shell_proto` / `commands`），Windows 上与 PS1 版对照验证 | `python -m nx2m status/run/input/shot/log/saves` 等价通过 |
| P1 | `config` / `doctor` / `init` / `keys` / 跨平台 `signing` + `hqf` + `data` | macOS 上可完成 init → doctor → push → run 全链路 |
| P2 | `build` 远程构建节点、`install` 完整 HAP 流程 | Mac 上一条命令完成 runtime 编译回传 + HQF 推送 |
| P3 | 可选 GUI（PySide6 extra，仅做状态/日志/一键跑轮，不承担核心逻辑） | 视需要启用 |

---

## 7. v1 开发者模式待确认的点（v2 修订后部分已由第 0 章覆盖）

1. **安装形态**：`pip install` / `uv tool install` 命令行工具为主，GUI 是否要做（P3 可选项）？
2. **配置存放**：继续用仓库根 `nx2m.local.json`（gitignored），还是 ~/.nx2m/config.toml，或两者兼容？
3. **Mac 开发者的构建方式**：接受「Windows 远程构建节点（SSH）」作为默认方案，还是只要求 Mac 能收现成 HQF/HAP 做测试？
4. **签名材料**：是否允许 `nx2m keys import` 把 debug 材料从 Windows 拷到 Mac（按 `doc/签名指南.md` 现有做法），还是统一由 Windows 侧签名？
5. **后端取值命名**：`nvn` / `mln` / `mln-vk` 是否作为 `-Backend` 的最终取值？
