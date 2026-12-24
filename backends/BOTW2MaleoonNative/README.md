# botwrecomp

《塞尔达传说 旷野之息》1.9.0 的独立鸿蒙后端（**不沿用 TOTK 后端**），基于上游
[BOTWRecompAndroid](https://github.com/mamcjr/BOTWRecompAndroid)（MIT）做 OHOS 平台层与
ArkTS 壳；最终目标：**2K 画布 / 30·60·120 档（可不满帧）/ HDR10 输出（BT.2020）**，
阶段三加鸿蒙原生超分/插帧与 HDR Vivid。

完整方案与可行性报告保存在开发机的 `doc-botw/` 笔记里，不在本仓库内。

## 当前状态

- **已接入 NX2Harmony PC 端并成为旷野之息默认后端**（`nx2h/backends/botwrecomp.py`，`games.tsv` 的 botw 行）：
  输入支持已解包 1.9.0 目录或本体容器（XCI/NSP/XCZ/NSZ）+ 1.9.0 更新容器（NSP/NSZ，NSZ/XCZ 自动解压，容器解包/合并见
  `native-harmonyos/tools/extract_botw.py`）；运行时 `scripts/build_ohos_runtime.ps1`、游戏代码库
  `scripts/build_gamelib_ohos.ps1`、签名 HAP `native-harmonyos/build_hap.ps1` 已串成一键构建。生成物全部在仓库根 `work/`
  （`work/botwrecomp-data`、`work/botwrecomp-ohos`、`work/botwrecomp-recomp`），本目录只留源码/脚本/文档。
  旧的 `botw_v1114112`（`backends/BOTW`）仅作实验性适配保留。
- **真机现状（2026-12-20/21）**：沿用旧后端包名（由 NX2Harmony 在本机构建时决定，仓库里只保留中性占位 `nx2h.u000000.botw`）复用旧数据/存档，已能进入游戏世界；读档慢的根因
  （核心轮转调度默认开启）已修，关闭后读档进世界约 19 秒；设置页/存档页/手柄/虚拟手柄/诊断包（含存档）等 ArkTS 壳已就位；
  UI 最新改动（直接进入游戏、存档修改占位、DLC 信息、光追/虚拟手柄占位）已编译进 HAP，待下次 debug 装机验证。
- **构建命令**：从 NX2Harmony PC 端一键构建（`python nx2h.py build <游戏文件夹> --game 01007EF00011E000`，会按你的机器生成包名并签名）；单独构建时为 `cd backends\botwrecomp; .\native-harmonyos\build_hap.ps1 -Tag dev -Bundle nx2h.<你的包名>.botw`。
- 历史阶段记录仍见 `docs/D1-ENV.md`、`docs/D2-BUILD.md`、`docs/D3-PORT.md`。

## 目录（约定的最终形态；阶段一/二逐步填）

```
backends/botwrecomp/
├── README.md / UPSTREAM_PIN / SDL_PIN / .gitignore / upstream.py   # 骨架
├── scripts/               # build_sdl_ohos.ps1、fetch_ohos_deps.ps1（已用）；后续 prepare_botwrecomp.py、build_ohos.py、build_hap.ps1、build_ffmpeg_ohos.sh
├── docs/                  # D1-ENV.md、D2-BUILD.md；后续 P0-REPORT.md、PERF.md、HDR.md、DEBUG-MODE.md
├── overlay/               # 对 upstream 的整文件覆盖 + 小补丁（OHOS 平台层、WSI 等）
├── entry/                 # ArkTS 壳（Launcher 启动页 + 调试模式开关、Game 页、游戏内菜单）—— 阶段一建
├── ohos/                  # OHOS 原生（ohos.c、engine NAPI、ohos_debug.h、hdr_ohos.c …）—— 阶段一建
└── upstream/              # 上游检出（pin；gitignore；随时可删重建）
```

## 规矩（红线）

- **本目录保持干净**：只放代码、脚本、文档。
  - **不放游戏文件**：exefs / romfs / `Movie/*.webm` / `botwgame.so` / nsp / xci / 存档 / 密钥一概不进。
    游戏数据只在 PC 的 dump 目录与手机 `files/`。
  - `upstream/`、`prepared/`、`artifacts/`、`work/`、签名与 HAP 都是本地产物，不进 Git、不进完整包；
    构建中间产物走仓库根 `prepared/`、`work/`（同样被前端 `.gitignore` 忽略）。
- **上游只读**：不直接改 `upstream/`；改动一律放 `overlay/`（整文件覆盖 + 最小 diff）；
  换基线 = 改 `UPSTREAM_PIN` 后重放 overlay。
- **不搬 TOTK 的东西**：`overlay/android/gfx`、`d2r_gfx`、TOTK guest 布局、`romfs_pack.py`、
  `movie_host.c` 都不出现在这里。
- **FFmpeg**：LGPL-only 动态链接（4 个 `.so`），阶段一带上；产物不进 Git。
- **包名统一 `nx2h.<pc>.botw`**：鸿蒙应用沙箱按包名隔离、应用间不能互读文件；换包名（如 `botwdev`）
  就是另一个沙箱，旧后端的 `game-botw/romfs.bin`/存档读不到、必须重推。所有构建（Debug/探针/Release）同包名覆盖安装。
- **Debug / Release**：探针两种构建都编入，由运行期 `rt_debug_mode()` 门控；启动页有“调试模式”
  开关（Debug 默认开、Release 默认关），开关经 `BOTWRECOMP_DEBUG=1` 传入 native；关 = 零探针零额外日志。

## 用法

```powershell
cd backends\botwrecomp
python upstream.py           # 拉取/核对 pin 上游到 upstream/（支持 BOTWRECOMP_UPSTREAM_SOURCE 本地镜像）
python upstream.py --check   # 0 = 在 pin
..\..\backends\botwrecomp\scripts\build_sdl_ohos.ps1   # SDL3 OHOS 库 → prepared/botwrecomp/sdl-ohos/
```

后续步骤按方案 §8.3 D1→D10（P0 八项 Gate）推进。