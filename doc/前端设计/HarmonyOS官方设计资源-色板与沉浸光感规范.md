# HarmonyOS 官方设计资源：色板与沉浸光感规范

**日期**：2026-12-30  
**来源**：`installation/design/` 下的华为官网下载资源（两份 Sketch 库 + 鸿蒙黑体 + 676 个 SVG 图标）  
**用途**：PC release 安装器 GUI 主题、手机前端 v1.4 版式规范

---

## 1. 资源清单与可用性

| 资源 | 数量 / 体积 | 解析方式 | 用途 |
|---|---|---|---|
| `HarmonyOS-Sans/` | 8 字族 × 6 字重，76 MB | TTF 直接加载 | PC GUI 已通过 `AddFontResourceExW(FR_PRIVATE)` 进程内加载 `HarmonyOS_Sans_SC_{Regular,Medium,Bold}.ttf` |
| `HarmonyOS_Icons/` | 676 个 SVG（560 个带 `<title>`） | 文件名是 UUID，靠 `<title>` 建立索引 | PC GUI 已内置 `icons.py` 解析渲染；手机端可直接用 SVG |
| `HarmonyOS 2 Service Widget library.sketch` | 13 MB，2 页 / 58 个 symbolMaster | zip + JSON（`document.json`、`pages/*.json`、`previews/preview.png`） | 沉浸光感卡片色板、渐变、圆角、模糊半径 |
| `HarmonyOS Phone&Tablet Library.sketch` | 722 KB，1 页 / 353 个 symbolMaster | 同上 | 手机端标题栏/列表/弹窗组件命名与尺寸规范 |
| `svg/svg/logo-svg/` | `logo-白.svg` / `logo-红.svg` | SVG | 华为品牌商标（红花瓣 + HUAWEI），**不建议**作本项目应用图标 |

Sketch 文件是标准 zip 包，可用 Python 标准库 `zipfile` + `json` 无损提取：色值、渐变色标、圆角、模糊半径、symbol 名称、字体清单、预览 PNG。它不是运行时资源，需把 token 翻译成 Tk / ArkTS / CSS。

---

## 2. 官方色板（从 Sketch 图层提取）

### 2.1 品牌蓝与主渐变

| 用途 | 色值 / 渐变 | 来源样式 |
|---|---|---|
| 主色（HarmonyOS Blue） | `#007DFF` | 矩形渐变起点 |
| 亮蓝 → 主蓝 | `#479FFE → #0D80FF` | `矩形备份 28` |
| 天蓝 → 主蓝 | `#6CC2FF → #1D7EFF` | `矩形` |
| 淡蓝 → 亮蓝 | `#9ACBFF → #408CFF` | `矩形备份 28` |
| 浅蓝 → 深蓝 | `#B2D6FF → #62ACF5` | `Combined Shape` |
| 高饱和蓝（旧库） | `#4FB4E3` | `High saturation/blue` |
| 青蓝渐变 | `#41FFF8 → #2AAFEE` / `#7EF2D8 → #4BA6FF` | 圆形光晕 |

### 2.2 玻璃 / 卡片 / 柔光层

| 用途 | 参数 | 来源样式 |
|---|---|---|
| 磨砂背景 | `#FFFFFF` alpha `0.20` + 模糊半径 `30` | `#03 Blur/Background #03` |
| 卡片（浅色） | `#FFFFFF` alpha `0.90` + 边框 `#000000` alpha `0.03` | `card` |
| 卡片（纯白） | `#FFFFFF` alpha `1.0` + 模糊 `10` + 3% 黑边 | `card` |
| 浅蓝雾面 | `#DDEBF0 → #F5FCFF` | `Rectangle 2375 Copy` |
| 蓝白光晕 | `#CCE4FF → #F5FCFF → #B8DFFF` | `椭圆形` |
| 淡紫粉光晕（多色蒙版） | `#0BBCFD → #AF51BF → #FE0189` | `蒙版` |

### 2.3 高频圆角与间距

- Sketch 中点值高频出现 `5.14 / 12.92 / 14.77 / 28`（对应卡片大圆角约 `12–28`、控件小圆角约 `5–6`）。
- PC GUI 建议换算：卡片 `12 px`、按钮 `8 px`、chip `6 px`；手机端按官方 `24dp / 30fp` 标题栏与间距体系。
- 字体清单（官方）：`HarmonyOS_Sans_SC`、`HarmonyOS_Sans_SC_Medium`、`HarmonyHeiTi-Medium`、`DINCondensed-Bold`。

---

## 3. PC 安装器主题落地映射

`installation/src/nx2m_installer/theme.py` 采用上述官方 token 的静态近似（Tk 无实时亚克力模糊，外部壳用 WebView 时可直接上 `backdrop-filter: blur(30px)`）：

| 设计项 | 官方 token | theme.py 变量 |
|---|---|---|
| 页面底色 | `#F5FCFF` / `#F3F6FC` | `BG = #F1F6FE` |
| 强调蓝 | `#007DFF` | `ACCENT = #007DFF` |
| 按钮渐变 | `#479FFE → #0D80FF` | `glow_banner` / 主按钮 |
| 柔光蓝 | `#CCE4FF` / `#9ACBFF` | `GLOW_BLUE` |
| 柔光紫 | `#AF51BF` 淡化 | `GLOW_VIOLET` |
| 卡片白 + 3% 黑边 | `#FFFFFF` 90% / `#000000` 3% | `CARD` / `BORDER` |
| 圆角 | 12 / 28 | `card()` 圆角 Canvas |

---

## 4. 手机端组件命名参考（Phone&Tablet Library）

353 个 symbolMaster 说明了官方命名与尺寸体系，可用于 v1.4 设计稿对齐：

- `TitleBar/Item/Title/24dp/title only`、`.../title+subtab/basic`、`.../title+subtab/slide`
- `TitleBar/Item/Title/30dp/title only`、`.../title+subtitle`
- `TitleBar/Item/action area/ic_3`、`TitleBar/two lines/title+3ic`

服务卡片库 58 个 symbolMaster 示例：`font/20fp/left`、`font/30fp/mid`、`font/38fp/right`、`1*2 card + image`、`List/two line/text only`。
