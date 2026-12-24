# D1 执行记录：骨架 + 上游 pin + 环境清点（2026-12-20）

## 已做

1. 建 `backends/botwrecomp/` 骨架：`README.md`、`UPSTREAM_PIN`、`.gitignore`、`upstream.py`、`docs/`。
   - `upstream/`、`tools/venv/` 均被 git 忽略（`git check-ignore` 已核）；`git status` 只多出 `backends/botwrecomp/`。
   - 未改 `nx2h/`、未动 `games.tsv`、未建 `nx2h/backends/botwrecomp.py`。
2. `python upstream.py` 从 GitHub 克隆 `https://github.com/mamcjr/BOTWRecompAndroid.git` 到
   `backends/botwrecomp/upstream/`，检出 pin `96db1410d74f4b2245b047468c3db985a90182d5`
   （2026-12-18，`Merge pull request #808 from mamcjr/fix/coop-key-echo`）；`python upstream.py --check` → 0。
   子模块 `third_party/libadrenotools`（Android 专用）未拉，OHOS 不需要。
3. `tools/venv`（Python 3.13.16）：装好 `unicorn 2.1.4`、`capstone 5.0.7`、`lz4`（`lz4.block` 可导入）——
   `tools/gen.py` 的依赖齐（`gen.py` import unicorn/capstone/lz4，`nso.py` import lz4.block）。

## 本机环境清点

| 项 | 结果 |
|---|---|
| Git | 2.45.1.windows.1 |
| Python | 3.13.16；`tools/venv` 新建，unicorn 2.1.4 / capstone 5.0.7 / lz4 ok |
| DevEco SDK | `C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony`，API 26 / platform 26.0.0（`native/oh-uni-package.json`） |
| SDK CMake / Ninja | CMake 3.28.2、Ninja 1.13.2（均 `native/build-tools/cmake/bin/`，不在 PATH，走全路径或脚本注入） |
| OHOS clang | `native/llvm/bin/`（`clang.exe --version` → OHOS (dev) clang 15.0.4；工具链 `build/cmake/ohos.toolchain.cmake` 在位） |
| hdc | DevEco / HapKit 工具链自带的 `hdc`；`hdc list targets` → `[Empty]`（当前没连手机；手机系统版本号、真机 G7 数据待连机补） |
| WSL | 已装 `Ubuntu`、`docker-desktop` 两个发行版 |
| Docker | 29.9.3（FFmpeg/容器构建可用） |
| 签名 profile | 未查（本机真实签名在 `%USERPROFILE%\.nx2h`，按仓库规矩不打印） |

## D2（G1）提前摸到的关键事实：SDL3 的 OHOS 后端只在 main 上

- 上游 `android/deps/build_deps.sh` 钉的 **SDL 3.4.16 没有 OHOS 后端**（源码里 `OHOS/OpenHarmony/__OHOS__/harmony` 零命中，
  `src/video` 只有 android/wayland 等）。
- 逐个查了最新 release tag：`release-3.4.18 / 3.4.20 / 3.4.22` 仍**没有** OHOS 后端。
- **SDL `main` 有完整 OHOS 后端**：
  - 首次加入：`a24429c192cfee5ae92697f12f219cad27635fb4`（2026-06-09，“harmonyos: Port SDL3 to HarmonyOS/OpenHarmony.”）；
  - 最新一次 OHOS 相关修改：`ee98eae2f54864855d6eecde846e7720953a13cb`（2026-12-10，display scale 修复）；
  - 本次验证用的 main 提交：`aaf6c03b93e4eb27ce8001e1e040bddecc43c241`（2026-12-20）。
  - 覆盖：`src/video/openharmony`（video/window/vulkan/opengl/events/keyboard/mouse/clipboard）、
    `src/core/openharmony`、`src/filesystem/openharmony`、`src/main/openharmony`；
    CMake 配置显示启用的后端：**Video: openharmony**、**Audio: ohaudio**、**Camera: openharmony**、Render: gpu/ogl_es2/vulkan、GPU: vulkan。
- **首次交叉编译成功**（在忽略目录 `work/botwrecomp-deps/` 做验证，未进后端目录）：
  - SDK CMake + `ohos.toolchain.cmake`、`OHOS_ARCH=arm64-v8a`、Release、`SDL_SHARED=ON` 配置通过；
  - 产出 `libSDL3.so.0.5.3`：**AArch64、2,287,912 字节（2.2 MB）**；`SONAME` 为 `libSDL3.so.0`；
    NEEDED 含 `libace_napi.z.so`、`libace_ndk.z.so`、`libdeviceinfo_ndk.z.so`、`librawfile.z.so`、
    `libhilog_ndk.z.so`、`libohcommonevent.so`、`libability_runtime.so`、`libohbattery_info.so`、
    `libohcamera.so`、`libohimage.so`、`libimage_receiver.so`、`libnative_image.so`、`libnative_buffer.so`、
    `libnative_display_manager.so` 等。
  - Windows 小坑：CMake 安装步骤在无符号链接权限时创建 `libSDL3.so.0` 符号链接报错（ninja 末尾非零退出，但 ELF 本体已生成）；
    后续 `scripts/build_deps_ohos` 里可改成只取实体 `.so` 并复制改名 `libSDL3.so`，或在有 Developer Mode 的机器上装。
- 影响：G1 的“拉 SDL3 3.4.16 确认含 OHOS 后端”结论是**不含**；默认方案改为 **pin SDL main 提交 aaf6c03（或后续选定提交）
  编 OHOS 后端**（上游 `runtime/` 未直接调用 `SDL_Android*` API，只经 `platform/*.c` 与 WSI，切 SDL 主体风险可控）。
  该决策记入方案 §11 仍需确认（第 7 项），不阻塞后续 D2 继续编 SDL 与最小 HAP。

## 下一步（D2 剩余）

1. 固化 SDL 基线：在 `backends/botwrecomp/` 记录 SDL pin（如 `SDL_PIN`）并把 G1 的 SDL 构建脚本落成 `scripts/`（输出到仓库 `prepared/` 或 `work/`，不进后端目录）。
2. XComponent 最小 HAP（Debug 构建，与旧后端同包名 `nx2h.<pc>.botw`）载入 `libSDL3.so`，创建窗口 / 收触摸 / 建 Vulkan OHOS surface。
3. 连机后补：手机系统版本、`hdc shell` 设备信息、G7 预查。