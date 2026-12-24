# D2 构建记录（2026-12-20）：SDL3 OHOS 库 + G1 最小探针 HAP（Debug，已签名）

## 结论

- **SDL3（main `aaf6c03`）→ OHOS 交叉编译通过**：产出 `prepared/botwrecomp/sdl-ohos/lib/libSDL3.so`
  （AArch64，2.18 MB，SONAME `libSDL3.so`，带 `-DCMAKE_PLATFORM_NO_VERSIONED_SONAME=ON` 避免 `.so.0` 后缀导致 HAP 内找不到库），
  headers 在 `prepared/botwrecomp/sdl-ohos/include/SDL3/`（89 个头文件）。
  - 固化脚本：`backends/botwrecomp/scripts/build_sdl_ohos.ps1`；SDL 提交记在 `backends/botwrecomp/SDL_PIN`
    （`aaf6c03b93e4eb27ce8001e1e040bddecc43c241`，2026-12-20）。
  - 源码在 `work/botwrecomp-deps/SDL-main`（gitignore，不进后端目录）；首次运行脚本会自动生成 headers/lib 到 `prepared/`。
  - 构建时 Windows 无符号链接权限导致 cmake `cmake_symlink_library` 步骤报错，脚本已处理：取真实 ELF 直接命名 `libSDL3.so`。
- **G1 最小 XComponent 探针 HAP（Debug 构建）构建通过**：
  - 工程在 `work/botwrecomp-probe/`（gitignore，实验探针，不入后端目录）；
    bundleName 工程占位 `nx2h.botwrecomp.probe`；**构建签名时临时换成与旧后端相同的 `nx2h.<你的包名>.botw`**（用户 v8 拍板：
    Debug/开发期也用同一包名，换包名=换数据目录、旧 `files/` 用不上就得重推 14 GB），构建后还原，versionName `0.1.0`。
  - 页面：全屏 `XComponent({ type: XComponentType.SURFACE, id: 'probe_surface' })` + 一行文本显示 SDL 版本。
  - 原生：`entry/src/main/cpp/probe_napi.cpp` → `libbotwprobe.so`，链接预编译 `libSDL3.so`，NAPI 导出 `sdlVersion()`
    （SDL 3.5.x 的 `SDL_GetVersion()` 返回编码 int，用 `SDL_VERSIONNUM_MAJOR/MINOR/MICRO` 解出；并输出 `SDL_GetPlatform()` /
    `SDL_GetCurrentVideoDriver()` / `SDL_GetRevision()`）。
  - HAP：`work/botwrecomp-probe/entry/build/default/outputs/default/entry-default-unsigned.hap`（3.12 MB），含
    `libs/arm64-v8a/libbotwprobe.so`、`libs/arm64-v8a/libSDL3.so`、`libs/arm64-v8a/libc++_shared.so`、`ets/`、`module.json`、`resources`。
  - 链接检查：`libbotwprobe.so` NEEDED = `libSDL3.so`、`libace_napi.z.so`、`libc++_shared.so`、`libc.so`；`SDL_GetVersion` 符号在。
  - 首次以 unsigned 过构建；**已改用 nx2h 后台签名出正式签名包**：
    - 旧后端不是靠 DevEco 手动配 signingConfig，而是 **nx2h 后台签名**（`nx2h/agc.py` + `nx2h/signing.py`）：
      本机 `%USERPROFILE%\.nx2h\keys` 有 `nx2h.p12`/`nx2h.cer` 和 `profiles/<bundle>.p7b`（此前 `nx2h.<你的包名>.botw` /
      `nx2h.<你的包名>.totk`）；构建时 `signing.apply()` 临时把 signingConfigs 写进 `build-profile.json5`、包名换成目标
      bundle，hvigor `SignHap` 直接产出 `entry-default-signed.hap`，构建完 `signing.restore()` 还原。
    - 旧的 `botw`/`totk` 包离线即可签（不联网、不需重新登录）；新包名才需要账号在线申请 Profile
      （本次登录回调 2026-12-20 20:46:01 成功，顺手申请了 `nx2h.<你的包名>.botwdev` Profile，**按用户 v8 拍板不采用**）。
    - 探针包按**同包名 `nx2h.<你的包名>.botw`** 签名：`signing.apply` + hvigor `clean assembleHap` 成功（`SignHap` 通过），
      产物 `work/botwrecomp-probe/entry/build/default/outputs/default/entry-default-signed.hap`
      （3.2 MB），已核对包内 `module.json`：`bundleName=nx2h.<你的包名>.botw`、`versionName=0.1.0`、`debug=true`。
    - 注意：`agc.encrypt_password()` 需要 `cryptography`；如果 `PATH` 里的 `python` 没装，就换用已装它的 Python 3.13。`signing.apply/restore` 本身不联网。
  - **真机验证（G1，2026-12-20 20:53，设备 测试机 · OpenHarmony-7.0.0.130）**：
    - `hdc install -r entry-default-signed.hap` → `install bundle successfully`（覆盖/装到 `nx2h.<你的包名>.botw`）；
    - `aa start -b nx2h.<你的包名>.botw -a EntryAbility` → `start ability successfully`，进程存活；
    - hilog（`BOTWProbe`）：`probe: SDL 3.5.3 | platform OpenHarmony | video (not initialized) | rev SDL-3.5.3-release-3.4.16`
      → **`libSDL3.so` 成功加载，`SDL_GetVersion/SDL_GetPlatform/SDL_GetRevision` 正常**；
    - 截图 `work/botwrecomp-probe/probe-shot.jpeg`（3184×2232）：全屏黑底 + 一行 SDL 版本文字，ArkTS 页面正常；
      应用名暂为模板默认 `SDL App`（占位，后续壳工程改）。
    - 尚未做：`SDL_Init(SDL_INIT_VIDEO)` 真正创建 SDL 窗口 / 收触摸 / 建 Vulkan OHOS surface；G7 屏幕/HDR 参数预查。

## G1 续（2026-12-20 21:00–21:06）：复用启动页 + 游戏名/icon + SDL 视频 / Vulkan surface 真机验证

- **启动页复用**（用户要求）：不再用黑底版本文字页，改成 nx2harmony 旧壳（`backends/BOTW`）的启动界面：
  复制 `common/Theme.ets`、`Widgets.ets`、`Icons.ets` 与全部 badges/ic_* SVG，`pages/Index.ets` 按旧
  `Launcher.ets` 的布局重写：全屏模糊游戏图 + 左 40% 主视觉（图标/`旷 野 之 息`/`塞尔达传说 旷野之息`/`v1.9.0`/
  `鸿蒙原生 · botwrecomp`）+ 三 chips（游戏数据 / 游戏代码 / 存档）+ 渐变“开始游戏”按钮 + 三页签（设置 / 存档 / 关于）。
  右页“设置”放了 **调试模式** 开关（Preferences `botw_launcher/debug_mode`，Debug 构建默认开），存档/关于为阶段一
  只读信息页（关于里显示 probe 的 SDL 版本、上游 pin）。
- **游戏名与 icon**：包名仍是 `nx2h.<你的包名>.botw`；AppScope `app_name` / EntryAbility label 改为 **`旷野之息`**；
  应用图标与启动页 `game_icon.png` 用 nx2h 提取的原图 `data/work/icons/01007EF00011E000.jpg`（95,626 字节）转 PNG
  （512×512 `app_icon.png` 在 AppScope；`game_icon.png` 512×512 在 entry；`startIcon.png` 288×288）。
- **真机启动页**（截图 `launcher-shot.jpeg`）：游戏数据显示 **14.1 GB**（同包名读到旧后端 `files/game-botw/romfs.bin`，
  没重推）、游戏代码“未推送”、存档“还没有”；标题/图标/渐变按钮/页签与旧壳一致。
- **G1 视频链**（用户点“开始游戏”→ `pages/Index` 切到 XComponent `libraryname='SDL3'`）：
  - `EntryAbility.onCreate` 调 `sdl.provideArkTSObjects(this, atManager, i18n.System, pointer.setPointerVisibleSync, inputMethod.getController())`，
    SDL 接管 UIAbility 生命周期并加载 `pages/Index`；XComponent surface created 后 `libSDL3.so` `dlopen("libmain.so")`
    并调用 `SDL_AppInit/Event/Iterate/Quit`（`entry/src/main/cpp/probe_main.c`，CMake target `main`，链接 `libSDL3.so` + `libvulkan.so`）。
  - hilog（`SDL/APP`，tag `[BOTWPROBE]`，设备 测试机 / OpenHarmony-7.0.0.130）：
    - `SDL_Init(VIDEO) OK driver=openharmony`；`displays=1`；`display[0] 2232x3184 @ 60.0 Hz`（默认模式；120Hz 需后续显式切刷新率）
    - `SDL_CreateWindow OK size=3184x2232`；
    - `SDL_Vulkan_GetInstanceExtensions count=2 last=VK_OHOS_surface` → `vkCreateInstance -> 0` → **`SDL_Vulkan_CreateSurface OK`**
    - `SDL_CreateRenderer OK name=opengles2`（SDL 默认挑到 opengles2，Vulkan renderer 未试）；
    - `iterate frames=... surface=1 renderer=1`：约 60 fps（114 帧/1.9 s、119 帧/2 s）；
    - 触摸：`uinput` 点击后 `MOUSE_BUTTON_DOWN x=1592.0 y=1000.0`、`FINGER_DOWN x=0.500 y=0.448`、`FINGER_UP` 均收到，清屏颜色随触摸次数切换。
  - 截图 `game-shot.jpeg`：3184×2232 蓝色清屏画面 + 顶部一行探针提示；**状态栏/导航条又出现**（SDL 窗口未加
    `SDL_WINDOW_FULLSCREEN`/未再隐藏系统栏，待后续处理）。
  - 已知小坑：`entry` 与 `AppScope` 不能同时放同名 `app_icon.png`（CompileResource 报 `undefined (reading 'getName')`），
    icon 只放 AppScope；`vkCreateInstance/vkDestroyInstance` 需链接 SDK sysroot 的 `libvulkan.so`。

## 怎么构建

```powershell
# 1) SDL3 OHOS 库（源码要先在 work/botwrecomp-deps/SDL-main，at SDL_PIN）
backends\botwrecomp\scripts\build_sdl_ohos.ps1

# 2) G1 探针 HAP（work/botwrecomp-probe，需要先把 libSDL3.so 拷进 entry/libs/arm64-v8a）
#    见 work\botwrecomp-probe\build.log；用 DevEco 的 node + hvigorw：
#    ohpm install → hvigorw --no-daemon assembleHap --mode module -p module=entry@default -p product=default -p buildMode=debug
```

## 环境小记（供后续脚本用）

- `hvigor-config.json5` 的 `modelVersion` 必须与 `oh-package.json5` 一致（均为 `26.0.0`）。
- 用 DevEco 自带 node（`tools\node\node.exe`）、hvigor（`tools\hvigor\bin\hvigorw.js`）、ohpm（`tools\ohpm\bin\pm-cli.js`）与 JBR（`jbr\bin`）；设置 `DEVECO_SDK_HOME`、`NODE_HOME`、`JAVA_HOME`。
- 旧 BOTW 后端的 local `build-profile.json5` 里 signingConfigs 为空是正常的：nx2h 每次构建时由 `signing.apply()` 从
  `~/.nx2h/keys` 临时写入（后台 AGC 签名，不靠 DevEco 手动配置），构建完还原；探针 HAP 已走同一套签名链。
- 构建产物和打包后的桌面端在仓库外；改代码只在 nxnative 源码仓库里做，签名密钥/Profile 共用 `~/.nx2h`。

## G1 收尾状态（2026-12-20 晚）

- 探针再增：`probe_main.c` `log_vulkan_caps()` —— instance 版本（先请求 1.3，失败回退 1.0）、physical device 的 api/driver/vendor/name、
  以及 16 个关键 device 扩展（dynamic_rendering / synchronization2 / EDS / maintenance5 / 8bit_storage 等）的 `has:` 行。
- **上述三处改动（BOTWG7、全屏、Vulkan 能力）均已构建成功（hvigor exit 0，产物同路径，5,251,335 字节），
  但手机已断开（`hdc list targets` → `[Empty]`），尚未装机看日志/截图。**
- **已装机验证（2026-12-20 21:34，手机重连）**：`hdc install -r` 覆盖安装成功，启动页显示正常（window 2442x1140，截图 `g7-launcher.jpeg`）；
  点“开始游戏”后 hilog：
  - `BOTWG7: display: 2442x1140 px refresh=90 supportedRefreshRates=[30,36,40,45,60,72,90,120] hdrFormats=[1,2,3] colorSpaces=[0,9,10] densityDPI=480`
    （`densityPixels` 字段格式化串有误，打成 `}f`，小问题后面修）；
  - `[BOTWPROBE] vkCreateInstance(1.3) -> 0`、`vk instance version 1.4.309`、`vk dev[0] api=1.4.309 driver=896.657.630 vendor=0x19e5 device=0x20031000 type=1 name=Maleoon 955`；
    `has:` 有 swapchain/dynamic_rendering/synchronization2/EDS/EDS2/maintenance5/fragment_shading_rate/hdr_metadata/imageless_framebuffer/create_renderpass2/8bit_storage/16bit_storage/buffer_device_address；
  - `SDL_Vulkan_CreateSurface OK`、约 60fps。
- **全屏 flag 未生效**：`g7-game.jpeg` 里状态栏与底部导航条仍在（SDL_WINDOW_FULLSCREEN 在 OHOS 后端不隐藏系统栏）；
  需 ArkTS 侧 `setWindowSystemBarEnable([])`/`setWindowLayoutFullScreen(true)` 并保持到 SDL 页，D3d 接壳处理。
- 下一步：进入 D3（见 `docs/D3-PORT.md` §8/§9：Vulkan 能力已确认，D3b 平台层/overlay 已单文件编过，正在做移动 guard 迁移与 shaderc）。

- **测试完锁屏**（省电）：`hdc shell "power-shell suspend"`；锁屏后不要再发电源键/uinput 把它唤醒。
