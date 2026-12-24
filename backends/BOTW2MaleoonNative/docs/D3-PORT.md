# D3 移植蓝图：上游 runtime → OHOS `libmain.so`（阶段一）

日期：2026-12-20。依据：`upstream/` @ `96db141` 源码通读（`android/botwrecompandroid/.../CMakeLists.txt`、
`android/gamelib/CMakeLists.txt`、`android/deps/build_deps.sh`、`runtime/platform.h`、`runtime/platform/android.c`、
`runtime/paths.c`、`runtime/nvn/vulkan/device.c`、`runtime/nvn/vulkan/vk.h`、`runtime/main.c`）。
这是**施工图**，只记录结论与待办，不改上游源码（改动一律进 `overlay/`）。

## 0. 结论（先说要点）

1. **上游的架构正好就是 OHOS 的 SDL3 装载模型**：`libmain.so`（runtime，C + SDL3 + Vulkan 1.3 + ImGui）
   = 本体；`botwgame.so`（gen.py 从玩家自己的 exefs 生成的游戏代码，运行时 `dlopen`）= 数据。
   G1 已验证 OHOS SDL3 main 会 `dlopen("libmain.so")` 并调用 `SDL_main`，而上游 `runtime/main.c` 用
   `#include <SDL3/SDL_main.h>` 把 `main()` 变成 `SDL_main` —— **入口不需要改**。
2. **不要定义 `__ANDROID__`**。`device.c` 的非 Android 路径本来就用通用 SDL3：
   `SDL_CreateWindow(...)` → `SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)`（device.c:2731），
   而 G1 已证明 OHOS SDL3 的 `SDL_Vulkan_CreateSurface` 走 `VK_OHOS_surface` 且成功。
   Android 专用块（adrenotools/Qualcomm 驱动、JNI 手柄、ADPF、预旋转、ANativeWindow 刷新率）在
   `#ifdef __ANDROID__` 里，OHOS 不编它们即可。
3. **真正要写的只有四块**：
   - 平台层：新增 `runtime/platform/openharmony.c`（照 `platform.h` 实现，从 `android.c` 抽通用部分，去掉 JNI/logcat）；
   - Vulkan 小补丁：`vk.h` 永远用 volk；OHOS 走 `vkInitialize`/`volkLoadInstance`（或直接链接 `libvulkan.so`）；
   - 数据根：`runtime/paths.c` 加 `__OHOS__` 分支，根 = 应用 `files/`（由 ArkTS 用 `LARECOMP_DATA_ROOT` 传入）；
   - 依赖：Vulkan-Headers/VMA/volk（轻）、shaderc（重，运行时编 GLSL）、FFmpeg（阶段一必带）、字体、可选 opus。
4. `third_party/imgui`、`third_party/lzma`、`third_party/smaa`、`third_party/fonts` 已在仓库里；只有
   `third_party/libadrenotools` 是空子模块（Android 专用，不采）。

## 1. 两个构建单元

| 产物 | 来源 | 说明 |
|---|---|---|
| `libmain.so` | 上游 runtime + 依赖，一份 CMake（新写 `ohos/CMakeLists.txt`，参照 Android 版） | SONAME `libmain.so`；由 `libSDL3.so` 的 OHOS main 装载；导出 `SDL_main` |
| `botwgame.so` + `botwgame.so.id` | `tools/gen.py sdk/main --simd asm --dyn-base` 生成 + `gamelib_entry.c`，链接 `libmain.so` 的符号 | 由玩家 1.9.0 exefs 生成；`GAMELIB_ID`（`android/gamelib_id.cmake` 的哈希，含 gen 工具/头/flags）必须与 `libmain.so` 编进的一致，否则 launcher 判“游戏缺失” |
| `libSDL3.so` | 已建（SDL main `aaf6c03`，`scripts/build_sdl_ohos.ps1`） | 上游 Android 钉 3.4.16 且有 aaudio 补丁；OHOS 用 main，若有 API 差异进 overlay 小补丁 |
| 4 个 FFmpeg `.so` | 需为 OHOS 交叉编译（`libavcodec/avformat/avutil/swscale`） | LGPL-only、动态链接；阶段一 `Movie/*.webm` + 标题画面背景必需；未就绪时先 `-DLARECOMP_NO_FFMPEG` |

`libmain.so` 源码清单（取自 Android CMake，OHOS 去掉的项已标注）：
- `runtime/*.c`、`runtime/hle/*.c`、`runtime/services/*.c`、`runtime/nvn/*.c`、`runtime/nvn/maxwell/*.c`
- `runtime/nvn/vulkan/*.c *.cpp`（`vma.cpp`、`imgui_glue.cpp`；`BOTW_LSFG=OFF` → 用 `nvn/vulkan/nolsfg/lsfg_stub.c`；LSFG 是 GPL-3.0，阶段三改用鸿蒙原生插帧）
- `runtime/ui/*.mm` 以 C++ 编译（`-xc++`，共 12 个 `.mm` + 头文件）
- `third_party/imgui` 五个源文件（`imgui*.cpp` + `imgui_impl_sdl3.cpp` + `imgui_impl_vulkan.cpp`）
- `third_party/lzma` 7z 解码源 + `third_party/smaa` 纹理
- `platform/openharmony.c`（新）、`volk.c`、`android/common/guest_window.c`（纯 POSIX：读 `/proc/self/maps` + `mmap`，可复用，不依赖 Android 头）
- 去掉：`platform/android_voice_opus.c`（通话语音，阶段一不做）、`platform/android.c`、`android_driver.c`（adrenotools）、`adreno_binder_compat.c`、`coop_opus`
- 编译选项：`-O2 -g -fno-strict-aliasing -Wall -fno-strict-aliasing`，C++ 部分 `-std=c++17`，链接 `-Wl,-z,nostart-stop-gc`，`GAMELIB_ID` 宏、`GAMELIB_FLAGS` 与 gamelib 一致（`-O2 -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden -fPIC`）。

## 2. 平台层：`runtime/platform/openharmony.c`（工作量最大）

`platform.h` 的接口按类对应 OHOS 实现（通用 POSIX/linux 逻辑可直接从 `android.c` 抽，去掉 JNI/logcat）：

| 类别 | 函数 | OHOS 方案 |
|---|---|---|
| guest 地址空间 | `plat_reserve_guest/reset_guest/commit/written_pages/write_tracking_enable/write_prepare/protect` | 与 Android 相同的 `mmap`+`mprotect` 写跟踪（SIGSEGV handler + 位图），纯 POSIX；需真机确认 OHOS 允许固定地址大块 `mmap`（BOTW guest 窗口，见风险 R3） |
| 时间 | `plat_now_ns/sleep_until_ns/thread_realtime` | `clock_gettime(CLOCK_MONOTONIC)`、`clock_nanosleep`、`pthread_setschedparam` |
| 进程 | `plat_init/exe_path/exec/terminate/spawn/proc_wait/proc_kill/remove_tree` | `exe_path` 读 `/proc/self/exe`（失败则返回 false）；`exec`（仅 `LARECOMP_REEXEC` 用）在沙箱里大概率不可用 → 返回失败并打日志；`spawn`（手机端跑 gen/解包，阶段一 PC 端做、不做设备端生成）返回 0（失败）+ 明确日志；`remove_tree` 用 `nftw` 实现 |
| 诊断 | `plat_symbol/print_backtrace/fatal_notice/crash_handler_install` + `rt_fault_*` | 信号栈 + `backtrace()`/`dladdr`；`fatal_notice` → hilog + 可选 ArkTS 回调 |
| 日志 | 内部 `log_line/log_file_*` | hilog（`OH_LOG_Print`，tag `BOTWRecomp`/`BOTW`），文件日志逻辑照搬（写数据根 `logs/`） |
| 声明在别处、Android 块外的 | `plat_vibrate/game_running/multicast_lock/wifi_lock/max_refresh_hz` | 空实现（震动阶段二再说；`max_refresh_hz` 用 ArkTS `display` 注入或返回 0 表示未知） |
| 仅 Android 的 | `PlatDeviceStats`/`plat_device_stats`/ADPF/`plat_thread_unpin` | 不实现（`#ifdef __ANDROID__` 已排除；性能浮窗与 ADPF 阶段二/三需要时再给 OHOS 版） |
| 输入 | 上游 `hle/input.c` 的 SDL 事件 + Android JNI 手柄（`nativePad*`） | 触摸走 SDL 事件（G1 已收到 FINGER_DOWN/UP）；手柄先依赖 SDL3 gamepad（OHOS backend 是否有 hid 支持待查），Android JNI 手柄代码不编 |

## 3. Vulkan / WSI 差异（device.c）

- **函数加载**：`vk.h` 无条件 `#include <volk.h>`；Android 用 `VK_NO_PROTOTYPES` + `vk_android_load()`（adrenotools 里拿到驱动的 `vkGetInstanceProcAddr`）。
  OHOS 方案（overlay 小补丁，约 6 行）：保留 `VK_NO_PROTOTYPES` + `volk.c`，`create_instance()` 开头 `volkInitialize()`，
  `vkCreateInstance` 成功后 `volkLoadInstance(g_vk.inst)`（不用 adrenotools；volk 自己 `dlopen("libvulkan.so")`，系统驱动）。
- **surface**：走非 Android 分支 `SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)`（device.c:2731）。
- **全屏**：device.c 仅 `__ANDROID__` 给窗口加 `SDL_WINDOW_FULLSCREEN` 并 `SDL_SetWindowFullscreen(window,true)`（2695–2712）。
  补丁：`__OHOS__` 同样处理（与探针 G1 最新改动一致；探针的 `SDL_WINDOW_FULLSCREEN` 改动已构建、待连机验证）。
- **后台/前台 surface 重建**：Android 的 `android_surface_ready()` 用 `ANativeWindow*` 指针变化判断并重建 surface/swapchain（device.c:1586）。
  OHOS 的 XComponent surface 生命周期由 ArkTS 管：需 D3 真机验证退后台再回来是否 `VK_ERROR_SURFACE_LOST_KHR`；
  预案：OHOS 版 `surface_ready` 监听 SDL 窗口事件/`VK_ERROR_SURFACE_LOST_KHR`，重建 `SDL_Vulkan_CreateSurface` + swapchain。
- **刷新率请求**：Android 用 `ANativeWindow_setFrameRate*` + `vk_between_*`（40/45 插值帧率，属于 Android 块，不编）。
  OHOS 阶段一用系统默认 VSync；阶段二 120Hz 需另找 OHOS API（ArkTS `displaySync`/`OH_NativeVSync` 或窗口属性，见方案 §11 待确认/研究）。
- **Vulkan 版本/扩展**：Android 有完整的 <1.3 兼容层（`COMPAT_EXT`/`compat_aliases`，device.c:110 起，仅 `__ANDROID__` 编译）。
  测试机 的 Vulkan 驱动版本与扩展必须先量出来（G7+ 探针加 `vkEnumerateInstanceVersion` + `vkGetPhysicalDeviceProperties/Features` 打印）；
  若 < 1.3，需要把这套 compat 层扩到 `__OHOS__`（风险 R2）。
- **shader 编译**：`runtime/nvn/vulkan/shaders.c` 用 `shaderc_compile_into_spv` 运行时编 GLSL → 需要 OHOS 的 `libshaderc_shared.so`。
- **不做**：预旋转（Android 面板竖装）、`swap_lines/out_display` 输出缩放（Android 块；阶段二 2K 时再评估）、Turnip/Adreno 专属调试（`TU_DEBUG`/`IR3_SHADER_DEBUG`）。

## 4. 数据根与资源（paths.c / launcher）

- `rt_paths_init()`（paths.c:175）：优先 `getenv("LARECOMP_DATA_ROOT")`，否则非 Android/Linux 分支会落 `$HOME/...`；OHOS 必须加分支：
  ```c
  #elif defined(__OHOS__)
      snprintf(root, sizeof root, "%s", g_ohos_files_dir);   // 或直接由 LARECOMP_DATA_ROOT 给
  ```
  由 ArkTS/NAPI 在 `SDL_main` 之前 `setenv("LARECOMP_DATA_ROOT", <app files 绝对路径>, 1)`（用 OHOS `OH_Environment_GetUserDownloadDir` 不对——用 UIAbilityContext.filesDir 的 C 等价值：`/data/storage/el2/base/haps/entry/files` 由 `napi_get_...` 或 ArkTS 传给 NAPI；与旧后端 `files/` 同一沙箱根，兼容旧数据）。
- 根目录下布局（与方案 v8 一致）：`extracted/`（含 `botwgame.so`、`botwgame.so.id`、`romfs.link` → `../game-botw/romfs.bin`）、
  `Movie/`（首次启动由 App 从 romfs 抽到 `extracted/romfs/Movie/`，+1.11GB）、`save/`、`cache/`、`logs/`、`settings`；
  游戏数据本体仍在 `files/game-botw/romfs.bin` 与 `files/extracted/`，不重推。
- 字体：`third_party/fonts` 与 `runtime/hle/pl.c` 的系统替代字体 DejaVuSans → 随包放数据根/资源（具体查找路径看 `rt_resource`，D3 编译时确认）。
- launcher / 菜单 / 标题画面走 SDL 窗口 + ImGui（`runtime/ui/*.mm`），不再用旧 ArkTS 启动页的页面元素，但外层 ArkTS 启动页（“开始游戏/调试模式/存档/关于”）复用旧壳不变。

## 5. 依赖构建（OHOS）

| 依赖 | 上游 pin | OHOS 做法 | 阶段 |
|---|---|---|---|
| SDL3 | main `aaf6c03`（已建） | `prepared/botwrecomp/sdl-ohos/` | 完成 |
| Vulkan-Headers | 1.4.350.1 | 解包 `include/vulkan`（don't use SDK 的旧头；SDL 的 `VK_OHOS_surface` 由 libSDL3 内部处理，runtime 不直接用） | D3a |
| VMA | 3.3.0 | 头文件 `vma/vk_mem_alloc.h` | D3a |
| volk | 1.4.350.1 | `volk.c/volk.h` 编进 `libmain.so` | D3a |
| shaderc | 2026.3（glslang/SPIRV-Tools 由 `utils/git-sync-deps` 拉） | OHOS clang + Ninja 交叉编 `libshaderc_shared.so`（只编 shared；测试/示例关） | D3a/D3c |
| FFmpeg | `android/deps/build_ffmpeg.sh`（LGPL-only，4 个 `.so`） | 新写 `scripts/build_ffmpeg_ohos.sh`（照 upstream 开关，OHOS clang）；放 `prepared/botwrecomp/ohos-deps/lib/` 并打进 HAP `libs/arm64-v8a/` | 阶段一（D3e） |
| opus | 1.6.1 | **不做**（语音通话 Android 专用；`android_voice_opus.c` 不入编） | — |
| DejaVuSans.ttf | 2.37（upstream `android/deps` 下载） | 随包/数据根 | D3d |
| libadrenotools | 子模块（空） | **不采**（Qualcomm 驱动加载 Android 专用） | — |
| 证书/许可 | — | FFmpeg LGPL 动态链接、NOTICE 写入 | 阶段一 |

## 6. 施工顺序（D3a → D3f，每步有验收）

- **D3a 依赖 + 设备能力**：① 手机重连后装最新 G1 HAP 验证 `BOTWG7` 的 `display` 能力日志与全屏；
  ② 探针加 Vulkan 能力打印（instance version、physical device API/name/驱动、extensions 默认/保留）；
  ③ 解包 Vulkan-Headers/VMA/volk，编 shaderc OHOS。
  - 进度（2026-12-20 晚）：② 已加入 `probe_main.c`（`log_vulkan_caps()`：instance 版本、physical device api/driver/vendor/name、
    16 个关键扩展；instance 先请求 1.3、失败回退 1.0）并已重签构建 HAP；③ 的 Vulkan-Headers 1.4.350.1 / VMA 3.3.0 / volk 1.4.350.1
    已由 `scripts/fetch_ohos_deps.ps1` 解到 `prepared/botwrecomp/ohos-deps/{include,volk}`（sha256 与上游一致）；shaderc 未开始。
    手机仍断开（`hdc list targets` 为 `[Empty]`），① ② 待连机。
- **D3b 平台层**：写 `overlay/runtime/platform/openharmony.c`（从 `android.c` 抽通用；guest 窗口/写跟踪/时间/日志/崩溃），先在宿主机/OHOS 编译过。
- **D3c `libmain.so` 首编**：写 `backends/botwrecomp/ohos/CMakeLists.txt`（参照 Android 版，`BOTW_LSFG=OFF`，先 `LARECOMP_NO_FFMPEG`），
  编到 0 error；产物 `prepared/botwrecomp/ohos/libmain.so`，`llvm-readelf` 检查导出 `SDL_main`、SONAME、依赖（`libSDL3.so`、`libvulkan.so`、`libshaderc_shared.so`）。
- **D3d 接壳**：正式 `entry/` 工程（或先 probe 工程）装入 `libmain.so`+`libSDL3.so`+`libshaderc_shared.so`；启动后应出现
  SDL 窗口 + Vulkan 初始化日志 + ImGui 标题/启动画面；触摸与“调试模式”开关（`BOTWRECOMP_DEBUG`）。
- **D3e 数据**：PC 端用 1.9.0 exefs 跑 `gen.py --dyn-base` → 用 OHOS 工具链编 `botwgame.so`（链接 `libmain.so` 符号；
  `GAMELIB_ID` 必须等于 libmain 里的）→ 推手机 `files/extracted/`；`extracted/romfs.link` 指向旧 `game-botw/romfs.bin`；
  首次启动抽 Movie；跑到标题画面 → 新游戏 → 存档落 `files/save/save_*`。
- **D3f 阶段一收尾**：FFmpeg 电影链路（`Movie/*.webm` + 标题背景）、Debug/Release 门控（探针全编入、运行期开关）、
  诊断包（含 `files/save/` 全部 `save_0…` + 强制提示“诊断包含存档”）、清理与文档；回填方案 §11 的 7 项待确认。

## 7. 风险与待验证（按影响排序）

- **R1 OHOS 后台/前台 surface**：退后台后 XComponent surface 重建路径未知，需真机；预案见 §3。
- **R2 手机 GPU Vulkan 版本/扩展**：测试机（OpenHarmony-7.0.0.130）的实际驱动版本、是否支持 dynamic rendering / sync2 / EDS、
  内存上限未知 → D3a 探针先量；<1.3 需移植 Android compat 层（工作量大）。
- **R3 地址空间/内存**：BOTW guest 窗口固定地址 `mmap` + 写跟踪 `mprotect` 在 OHOS 沙箱是否允许、`mmap` 上限、总内存
  （旧 BOTW 后端在此机跑过 TOTK 方案，说明 guest 窗口可行；但 botwrecomp 的布局/占用需实测）。
- **R4 shaderc 构建代价**：glslang+SPIRV-Tools 交叉编译较重；若耗时长或体积大，评估预编译 `.spv` 缓存/裁剪。
- **R5 SDL3 版本差**：上游 Android 钉 3.4.16，OHOS 用 main `aaf6c03`（3.5.3）；若 runtime 用到处在 main 已删改的 API，
  用 `overlay/` 最小补丁（或评估回移 OHOS 后端到 3.4.x，不优先）。
- **R6 120Hz/刷新率**：OHOS 无公开 native `setRefreshRate`（`oh_display_info.h` 只读），阶段二用 ArkTS `displaySync`/窗口能力实现，阶段一不管。
- **R7 `plat_exec`/`plat_spawn`**：设备端 re-exec/子进程在 OHOS 沙箱不可用 → 阶段一只做 PC 端生成与推送，相关入口在 OHOS 走失败提示。
## 8. 真机实测（2026-12-20 21:34，测试机 / OpenHarmony-7.0.0.130）

装最新探针 HAP（同包名 `nx2h.<你的包名>.botw` 覆盖）点“开始游戏”后 hilog / 截图：

- **屏幕/显示**（`BOTWG7`）：当前窗口 `2442x1140 px`，默认 `refresh=90`，`supportedRefreshRates=[30,36,40,45,60,72,90,120]`，
  `hdrFormats=[1,2,3]`，`colorSpaces=[0,9,10]`，`densityDPI=480`。**120Hz 档存在；HDR 格式/色域已上报**（具体含义阶段二对照
  `@ohos.display` 枚举确认）。SDL 看到的桌面模式是 `1140x2442 @ 60.0 Hz`（竖屏尺寸、默认 60Hz，要 120 得阶段二显式切）。
- **GPU / Vulkan**（`[BOTWPROBE]`）：`vk instance version 1.4.309`；`vkCreateInstance(1.3) -> 0`（不需要回退 1.0）；
  1 块物理设备 **`Maleoon 955`**（vendor `0x19e5`、device `0x20031000`、type=1 集成、driver `896.657.630`、api `1.4.309`）；
  关键 device 扩展**全部有**：`swapchain`、`dynamic_rendering`、`synchronization2`、`extended_dynamic_state`、
  `extended_dynamic_state2`、`maintenance5`、`fragment_shading_rate`、`hdr_metadata`、`imageless_framebuffer`、
  `create_renderpass2`、`8bit_storage`、`16bit_storage`、`buffer_device_address`；缺 `presentation_2_ext`、`shader_object`、
  `shared_presentable_image`（阶段一/二都不依赖）。与根目录 `vk测试/麒麟9050_Vulkan特性报告.md` 一致（麒麟 9050 / Maleoon 955 /
  Vulkan 1.4.309，123/149 特性、Vulkan 1.3 15/15，129 个设备扩展，含硬件光追）。
  → **R2 解除**：≥1.3，不用移植 Android 的 `<1.3` compat 层（Android 那段 `#ifdef __ANDROID__` 特性探测块在 OHOS 仍需
  以 `__OHOS__` 打开，走 1.3 直通路径即可）。
- **surface**：`SDL_Vulkan_CreateSurface OK`；opengles2 renderer 正常清屏 60fps。
- **全屏**：加 `SDL_WINDOW_FULLSCREEN` 后截图（`work/botwrecomp-probe/g7-game.jpeg`）**状态栏和底部导航条仍在**——
  SDL 的该 flag 在 OHOS 后端不隐藏系统栏；需要 ArkTS 侧 `setWindowSystemBarEnable([])` / `setWindowLayoutFullScreen(true)`
  并在进入游戏页时保持（G1 启动页曾设过，进 SDL 页后失效）。列进 D3d 接入壳时一并处理。

## 9. D3b 已开工与关键发现（2026-12-20 晚）

已写/已验证（都在 gitignored 的 `work/botwrecomp-ohos/` 暂存树里试编，不进仓库）：

- `overlay/runtime/platform/openharmony.c`（新平台层，~500 行）：从 `android.c` 抽通用 POSIX 部分——stdio→hilog
  pipe pump（tag `BOTWRecomp`）、guest 窗口（`guest_window.c`）、mprotect/SIGSEGV 页写跟踪、时间、崩溃处理/回溯/null-read 兜底、
  posix_spawn/remove_tree；Android JNI 钩子（vibrate/keep-alive/wifi lock/ADPF/driver dialog）全部 no-op 或删除。
  **已用 OHOS clang 单文件编译通过**（`--target=aarch64-linux-ohos`）。
- `overlay/runtime/platform.h`：`linux_compat.h` 的 glibc 分支加 `!defined(__OHOS__)`（OHOS musl 自带 strlcpy/arc4random）。
- `overlay/runtime/paths.c`：`__OHOS__` 分支数据根 fallback `/data/storage/el2/base/haps/entry/files`（首选仍是 `LARECOMP_DATA_ROOT`）。
- `overlay/runtime/nvn/vulkan/{vk.h,device.c}`：OHOS 也用 `volk.h`；`create_instance` 加 `volkInitialize()` + `volkLoadInstance()`；
  窗口 flags/全屏按 Android 同样处理。**均由 OHOS clang 编译通过**。
- `paths.c`、`guest_window.c` 也单文件编译通过。
- **全量扫编译（-O0，78 个 runtime `.c`，排除 android.c/android_driver.c/android_voice_opus.c/shaders.c/lsfg）：70 通过、8 失败**：
  - `hle/movie.c`：缺 FFmpeg 头（预期，先 `LARECOMP_NO_FFMPEG` 不编）；
  - `hle/benchmark.c`：`#include <sys/system_properties.h>`（Android 属性，需 overlay 去掉/改 `#ifdef`）；
  - `hle/benchmark_trace.c`：`BP_COUNT` 未定义（`benchmark_perf.h` 里该枚举大概在 `__ANDROID__` 块）；
  - `hle/framepace.c`（`fps_mode`、`thermal_cap`）、`hle/input.c`（`stick_deadzone` 等）、`nvn/vulkan/textures.c`
    （`depth16`、`VkG.api`）、`nvn/vulkan/device.c`（1.3 特性探测块里的 `h12`）、`nvn/vulkan/exec.c`（`frame_draws`、
    `renderer_present_count` 冲突）。
- **关键发现**：上游这份仓库实际是 Android-only 的「移动分支」——大量**移动特性**（fps_mode/30·60·120/20·45、thermal_cap、
  触摸设置、overlay、depth16、Vulkan 1.3 探测、输出缩放、texture 格式、`VkG.api` 等）都写在 `#ifdef __ANDROID__` 里，
  非 Android 路径编不过。OHOS 不能直接 `-D__ANDROID__`（会拉进 JNI 的 launcher.mm/motion.c/coop_menu.mm、ANativeWindow、
  adrenotools、`__system_property_get` 等）。**策略：不定义 `__ANDROID__`；把「通用移动特性」的 `#ifdef __ANDROID__`
  逐文件扩成 `#if defined(__ANDROID__) || defined(__OHOS__)`（overlay 整文件或 patch），纯 Android 平台块保持仅 Android。**
  优先文件：`settings.h/settings.c`（整块移动设置字段与读写）、`hle/framepace.c`、`hle/input.c`、`nvn/vulkan/{vk.h,device.c,exec.c,textures.c}`、
  `hle/benchmark*.c`、`kernel.c/dispatch.c/nvn/objects.c/gamebuild.c/motion.c/coop_net.c/gamelib.c`，最后是 `ui/*.mm`（菜单/launcher 移动 UI）。
- 待做仍按 §6：shaderc OHOS → 完成移动 guard 迁移并全量编过（`libmain.so`）→ 接壳 → 数据/`botwgame.so`（OHOS 工具链）→ FFmpeg → 收尾。

## 10. D3c/D3d 实测：runtime 117/117 编译、libmain.so 链接、真机首屏（2026-12-20 夜）

### 10.1 已完成（可复现）

- **staging 固化**：新增 `scripts/stage_ohos_runtime.py`，从 `upstream/` 取 `runtime/`、`third_party/`、`tools/android/common`、
  `android/common` 到 `work/botwrecomp-ohos/src/`，套 `overlay/`，再对 runtime 里 42 个文件做
  `#ifdef __ANDROID__` → `#if defined(__ANDROID__) || defined(__OHOS__)`、`#ifndef __ANDROID__` → `#if !defined(__ANDROID__) && !defined(__OHOS__)` 宽化
  （支持行尾注释）；排除 Android-only/JNI 源（`android.c/android_driver.c/android_voice_opus.c/lsfg` 等）。
  特殊项：`ui/touch_controls.mm`、`ui/perf_overlay.mm` 也宽化；`ui/menu.mm` 的 `menu_request_close` 独立 guard 单独补；
  `touch_controls.mm` 在 `__OHOS__` 下用 `typedef _Atomic bool atomic_bool;` 规避 clang15 libc++ 与 `<stdatomic.h>` 冲突。
- **全量扫编译**：新增 `scripts/sweep_ohos_runtime.ps1`，117 个源（runtime/*.c、hle/*.c 除 movie.c、services/*.c、nvn/*.c、
  nvn/maxwell/*.c、nvn/vulkan/*.c 除 android_driver.c/shaders.c、nolsfg/lsfg_stub.c、platform/openharmony.c、third_party/lzma、
  android/common/guest_window.c、vulkan/*.cpp、ui/*.mm + ui/*.cpp、imgui 核心 + imgui_impl_sdl3/vulkan）→ **OK=117 FAIL=0**；
  必须 `-fPIC`。生成头 `work/botwrecomp-ohos/gen/benchmark/benchmark_commit.h`。
- **新增/修改 overlay**：
  - `overlay/compat/sys/system_properties.h`（`PROP_VALUE_MAX 92`、`__system_property_get` shim）；
  - `overlay/runtime/platform.h` 移动块扩到 OHOS；
  - `overlay/runtime/platform/openharmony.c` 追加桩：`__system_property_get`、`plat_vibrate`、`plat_device_stats/plat_frame_work/plat_frame_work_gpu/plat_render_work/plat_adpf_stats/plat_gpu_clock_mhz`、
    `vk_android_load/vk_driver_rejected/vk_driver_custom`、`launcher_app_version`（env `BOTWRECOMP_VERSION` 或 `"0.1.0-ohos"`）；
  - `overlay/runtime/nvn/vulkan/vk.h` 移动块扩到 OHOS（`g_vk.api/is_turnip/...`）；
  - `overlay/runtime/nvn/vulkan/device.c`（`scripts/patch_device_ohos.py` 一次性补丁）：OHOS 走 `volkInitialize()` + `volkLoadInstance()`，
    Android WSI 块保留 Android-only，新增 `#elif defined(__OHOS__)` 的 `android_surface_ready/vk_between_fps/vk_display_hz/vk_between_target` 精简版
    （surface 由 `SDL_Vulkan_CreateSurface` 建；后台重建/帧率设置暂 no-op）；补 `VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME` fallback；
  - `overlay/runtime/ui/ohos_ui_shims.cpp`：co-op 语音 3 个 UI 函数空桩（`coop_voice_touch_state=0` 等）。
- **链接 `libmain.so`**（`work/botwrecomp-ohos/`，gitignored）：118 个 .o + 临时 `stubs/shaders_stub.c`（非正式！）+
  `-shared -fuse-ld=lld -Wl,-z,nostart-stop-gc -Wl,--no-undefined -lSDL3 -lhilog_ndk.z -lc++ -lc++abi -ldl -lm`；
  导出的符号是 `SDL_main`（runtime main.c 的 `main` 被 `SDL_main.h` rename）。6,723,440 字节；NEEDED 仅 `libSDL3.so/libhilog_ndk.z.so/libc++_shared.so/libc.so`。
- **探针集成**：`work/botwrecomp-probe/entry/src/main/cpp/CMakeLists.txt` 的 target `main` POST_BUILD 用 `copy_if_different`
  把 `work/botwrecomp-ohos/libmain.so` 覆盖进 HAP（cache 变量 `BOTWRECOMP_RUNTIME_LIB`）。hvigor 构建后会 strip 到 ~5.8 MB，属正常。

### 10.2 真机冒烟（测试机 / Maleoon 955 / 2442×1140，22:20 hilog）

- 点“开始游戏”后：`SDL/STARTUP: Calling SDL_main!`；`BOTWRecomp: [paths] data: /data/storage/el2/base/haps/entry/files (game version 100)`；
  `[vk] gpu 0: Maleoon 955 (api 1.4.309)` → `using Maleoon 955 (Vulkan 1.3)`；
  `no dynamic rendering (automatic: Huawei Maleoon, #240): classic render passes`；
  `[vk-cap] maintenance5 on / vertex bindings 32 without gaps / no shaderInt64 / pipeline cache control off`；
  `swapchain: surface 2442x1140 transform 0x2, window 2442x1140, present mode 1, images 3-64`；
  `render passes (no dynamic rendering): 1 → 2`；`pipelines kept 1500 / programs kept 1000`；后台拉 banner 失败正常（无 manifest）。
- **UI 渲染成功**：先显示上游 runtime 自带 “Files / Manage the game installation / GAME VERSION 1.0.0、1.6.0…” 页面，
  点击左下 Back 后回到主启动页 `PLAY / SETTINGS / SET UP GAME FILES / QUIT` + `No game files` + `Version alpha_8`
  （截图 `work/botwrecomp-probe/d3-run.jpeg`、`d3-run2.jpeg`）。说明 ImGui 的 Vulkan 后端用内置 SPIR-V 渲染、不依赖
  `shaders.c`；触摸注入 → ImGui 点击链路正常（`uinput` 点击坐标需按 2442×1140 物理像素）。
- 进程 44910 存活；测试后 `aa force-stop` + `power-shell suspend` 已锁屏。

### 10.3 本轮暴露、留到 D3d/D3e 的实事

1. **字体/DPI**：UI 字极小——上游 Android 把 `assets/res/`（字体、触摸图）打进 APK，OHOS 壳还没打包这些 assets，
   ImGui 退回默认 13px 字体且未见 UI 缩放；D3d 壳要带 `assets/res`（含 fonts/artwork）并按 density 设 UI scale。
2. **系统栏**：状态栏/导航条仍压在 UI 上（探针 ArkTS 层旧问题）；D3d 壳 `setWindowSystemBarEnable([])` + `setWindowLayoutFullScreen(true)`，G1 横幅移除。
3. **stub → 真 shader**：`shaders_stub.c` 只让链接过、Launcher 能跑；真正进游戏需要 `nvn/vulkan/shaders.c`（shaderc v2026.3 OHOS 构建）。
4. **数据根**：当前 `[paths] game version 100`，找的是 `files/extracted` 那套布局；需按上游 `paths.c`/`launcher` 读清 1.9.0 对应目录
   （`v190/extracted/botwgame.so` 等），再决定 `romfs.link` 指向旧 `game-botw/romfs.bin` 的桥接与首启抽 Movie。
5. **FFmpeg**：`hle/movie.c` 被排除、`LARECOMP_NO_FFMPEG`；按计划阶段一带上 4 个 LGPL `.so`。
