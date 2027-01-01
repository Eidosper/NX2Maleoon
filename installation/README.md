# installation — Release 专用安装器目录

> 安装器本体（`src/`、`docs/`、`design/`、启动脚本等）随仓库开源；本地配置、游戏库、缓存、构建/解包产物与随包二进制见根 `.gitignore`，不进 Git。
> 玩家流程：**游戏库自动扫描入库 → 选游戏进入安装流程 → 登录华为网页获取签名材料（或导入本地材料）→ 定包名（含随机名称）→ 检测手机状态 → 分别推送 HAP / 游戏本体 / DLC → 启动游戏。**
> 所有详细文档已整理到 [`docs/`](docs/README.md)。

## 快速开始

- Windows：双击 `启动安装器.cmd`（优先 `pythonw.exe` 无黑窗启动）。
- 命令行：`python installation/src/run_gui.py`
- 模块启动 / 自测：

```bash
PYTHONPATH=installation/src python -m nx2m_installer
PYTHONPATH=installation/src python -m nx2m_installer --selftest
```

外部壳调用接口（保持不变）：

```python
from nx2m_installer import launch
launch(config_path="/path/to/config.json")
```

## 目录说明

| 路径 | 内容 |
|---|---|
| `docs/` | **完整文档**：玩家指南、游戏识别与图标提取、签名与推送、本地构建、界面规范、架构、开发发布、安全红线、设计资料 |
| `src/nx2m_installer/` | 安装器源码（Tkinter 鸿蒙风格 GUI + `hdc.py` / `signing.py` / `agc.py` / `deploy.py` 等真实底层） |
| `src/run_gui.py` | GUI 启动脚本 / PyInstaller、Nuitka 打包入口 |
| `design/` | 鸿蒙官方设计资源（字体、官方 SVG 图标、Sketch 控件库）；GUI 运行时读取字体与图标 |
| `hap/` | 可选：内置已编译 release HAP 模板（缺省回退 `cfg.hap_path` 或 `backends/*/artifacts/release/*/*.hap`） |
| `tools/` | 可选：集成的跨平台工具（`hdc`、Java 运行时、`hap-sign-tool.jar`）；缺省从 PATH / DevEco / HapKit 查找 |
| `icons/` | 自动从玩家游戏文件提取的封面缓存（运行时生成） |
| `build/hap/` | HAP 改名重签缓存（运行时生成） |
| `work/` | 压缩包解包与图标提取临时目录（运行时生成） |
| `config.json` | 本地配置（运行时生成）：包名、`bundles`、hdc、游戏目录、`prod.keys`、源 HAP、日志开关、`deveco_root`、`build_and_push` |
| `library.json` | 游戏库清单（运行时生成）：来源、titleID、状态（含「暂不支持」）、图标路径 |
| `启动安装器.cmd` | Windows 双击入口（纯 ASCII 无编码问题） |

## 文档索引

完整列表与阅读顺序见 [`docs/README.md`](docs/README.md)：

- [玩家使用指南](docs/玩家使用指南.md)
- [游戏识别与图标提取](docs/游戏识别与图标提取.md)
- [签名与推送](docs/签名与推送.md)
- [本地构建 HAP](docs/本地构建.md)
- [界面与视觉规范](docs/界面与视觉规范.md)
- [架构与模块](docs/架构与模块.md)
- [开发与发布](docs/开发与发布.md)
- [安全红线](docs/安全红线.md)
- 设计资料：[电脑前端 Python 跨平台方案](docs/设计资料/电脑前端Python跨平台方案.md)、[HarmonyOS 官方设计资源规范](docs/设计资料/HarmonyOS官方设计资源-色板与沉浸光感规范.md)

## 界面速览

- HarmonyOS Sketch 视觉：官方胶囊按钮（`#0A59F7` / `#007DFF` 与浅灰胶囊蓝字）、官方 SVG 图标、Pillow 超采样抗锯齿圆角；Windows 进程内加载鸿蒙黑体。
- 游戏库行优先网格（每行最多 3 张，随宽度自适应 3/2/1 列），右侧滚动条隐藏；卡片显示从游戏文件本地提取的封面；支持暂不支持的游戏自动入库（标记「暂不支持」，详情页禁用推送与构建）。
- 安装页左右分栏（设备连接 / 应用命名 / 签名材料 · 安装部署 / 安装摘要），本地构建入口仅进入具体游戏后可见。
- 本地构建页：左侧工具链 10 项体检与当前游戏材料，右侧构建范围、包名签名、执行与「构建并推送」复选框（当前版本如实提示执行器待接入）。

## 红线摘要

- 签名材料、`prod.keys`、游戏文件与解包产物只放本机，不进 Git、不外传；日志不打印密码/token。
- 推送绝不触碰 `files/save`；HAP 改名只在缓存中改写 `bundleName`，不修改工程配置。
- 完整规则见 [安全红线](docs/安全红线.md)。

## 许可提示

`design/` 下 HarmonyOS 字体可免费商用但不得单独分发或修改，随包需保留协议与版权声明；官方图标按华为设计资源许可用于界面；华为品牌红花瓣 logo 不建议作为应用图标。详见 [界面与视觉规范](docs/界面与视觉规范.md)。
