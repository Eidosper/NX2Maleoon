# MLN 直通对接经验（b476–b478）

范围：MLN typed IR（`mln_lower.c`）直接 lower 到原生 Maleoon API（`libmaleoon.so`），替代 Vulkan 命令录制；b478 影子渲染器（离屏单帧重放 + RT 读回）作为画面验证手段，后续接 WSI/HDR present。
相关文件：`overlay\runtime\nvn\mln\mln_maleoon.cpp/.h`（SDK 侧渲染器）、`mln_direct_shadow.h`（纯 C ABI）、`mln_direct_shadow.c`（桥接 TU，include `mln_lower.h`/`mln_shader.h`）、`mln_vk.c`（调用点，不改 Vulkan 默认路径）。

## 成功经验（已真机验证）

1. **符号加载**：`libmaleoon.so` 只导出 `MlnGetDeviceProcAddr`，设备级函数通过 GPA 表解析（`MLVMlnSymbols.def` 展开到 `MlnDirectApi`）。`mln_maleoon.cpp` 不能 include `mln_obj.h`/`mln_lower.h`，否则 `MlnDevice/MlnProgram/MlnRenderTarget` 等 typedef 与 SDK 冲突；跨 TU 只用扁平 C 结构（`DShadow*`）。
2. **Program 契约**：`MlnGraphicsProgramState.programInterface` 必须经 `MlnProgramInterfaceDescriptor.bindingLayouts` 挂上 `MlnBindingLayout`，否则 `MlnCreateGraphicsObjectGroup` 在驱动内 SIGSEGV（访问 0x94）。稀疏 binding（0/32）可用；`dstBinding`/layout slot 用 shader 反射的原始绑定号（如 131/147/160），语义槽位取 `rb & 127`（翻译后的 FS 绑定在 `+128` 段）。
3. **阶段索引**：lower state 的 `uni[stage][slot]` / `ssbo` / `tex` 按**阶段**索引（0=VS，1=FS），不是按 descriptor set。用 `seti` 索引会让 FS 读到 VS 槽，表现为 alpha 全 0、整帧全黑。
4. **状态填充**：`MlnStateSetDescriptor` 恒传非空 `&kp->ss` 并填全 topology/primRestart/lineWidth/cull/frontFace/rasterDiscard/depthTest/depthWrite/depthCompare/stencilTest/blendConstants；`rsd.resourceProgramConstants=&kp->rpc`、`resourceIndexBuffer=&kp->rib` 恒非空；VB 按真实 stream index 绑定（未用 stream 填 dummy，`bindingCount=max_used+1`）；U8 索引扩展路径 `firstIndex` 置 0，其余保持 `d->first_index`。
5. **纹理存储是 Tegra block-linear**：用 `nvn_format_info()` + `tegra_layout_init/tegra_level/tegra_layer_size/tegra_deswizzle` 解 swizzle（`tl.width/height/depth/layers/levels/fmt`，`block_height_log2/block_depth_log2` 用 guest 值覆盖），再按格式 CPU 解码：RAW（R8/RG8/RGBA8/sRGB/RGB10A2/R16/RGBA16F/B10G11R11）、RGB8→RGBA8、BC1/BC3/BC4/BC5（BC4→R8，BC5→RG8）。`t->stride` 不是行 pitch，不能按行线性拷贝。
6. **纹理 component swizzle 必须实现**：R8/BC4 遮罩纹理常用 `(1,1,1,2)`（alpha 取 R 通道）、灰度 BC4 用 `(2,2,2,1)`。实现方式 `MlnImageViewDescriptor.components`（每张纹理按 swizzle 签名缓存 view）：NVN 编码 0=zero,1=one,2..5=rgba → Maleoon ZERO=1,ONE=2,R=3,G=4,B=5,A=6（+1）。优先级与 `mln_bind_swz_map` 一致：bound view（`view.setmask & 8`）> `tex_swz` > texture swizzle；未设置（全 0）按 identity；alpha 不存储格式（0x19/0x37/0x6D/0x71/0x76/0x98/0x9A/0x9B）选中 A 时映射为 ONE。
7. **真实 sampler**：NVN filter 是合并式 min filter（0/1 非 mip，2/3 nearest mip，4/5 linear mip）→ Vulkan/Maleoon minFilter+mipmapMode；wrap 0/7=CLAMP_TO_EDGE、1=REPEAT、2/3=MIRROR_CLAMP_TO_EDGE、4/5=CLAMP_TO_BORDER、6=MIRRORED_REPEAT；`lod_max>1000` 当 16，`min_filter<=1` 时 `maxLod=minLod+0.25`；当前只上传 level0，多级纹理（levels>1）把 lod 钳到 0。
8. **成功判据（b478 读档界面）**：25 张静态纹理全部上传（`tex_up=25 tex_skip=0 miss_tex=0`），1280x720 模糊背景 RT2 与实机截图一致（BC1/BC3 sRGB 解码、deswizzle、swizzle、sampler、program、UBO 链路全部打通）。
9. **可控抓帧**：固定 `LARECOMP_MLN_DIRECT_FRAME=N` 会因加载耗时波动落到不同界面（同 frame 4500 两次分别落在读档 UI 与 gameplay）。新增主机触发：ArkTS shell 增加 CLI 命令 `{"cmd":"capture"}` 写 `filesDir/direct_capture.req`，native 每帧检查 `LARECOMP_MLN_DIRECT_TRIGGER_FILE` 是否存在并 `unlink` 后捕获下一帧；配合 `aa start ... --ps nx2m <base64>` 可精确抓任意界面。

## 失败/踩坑记录

1. **programInterface 未挂 bindingLayouts** → 驱动 SIGSEGV(0x94)。先按参考项目 `MaleoonVK\MaleoonVK\Graph\MLGGraph.cpp` 的字段用法核对 `MlnGraphicsProgramState`/`MlnProgramInterfaceDescriptor`。
2. **用 descriptor set 索引 stage 表** → FS 读 VS 槽，alpha 全 0、draw 全黑。曾用 `SIMPLE/POSVP/NOBLEND/COPYBLEND` 探针排查，只能出像素不能定位；真正修复是改成 `slot = stg ? 1 : 0`。注意 `mbind`/write 的 `dstBinding` 仍用原始 `rb`。
3. **线性上传纹理**（假定 row-major、`stride` 当 pitch）→ 第一版只偶然出灰白 UI 碎片，BC1/BC3/BC4 直接失败；guest 纹理是 Tegra block-linear，必须 deswizzle + CPU 解码。
4. **忽略 component swizzle** → R8 遮罩 alpha 恒 1（或采样到错误通道），UI 面板/文字/遮罩大面积错误；只修格式不修 swizzle 不够。
5. **忽略真实 sampler** → 全部 REPEAT + 默认 linear，UI 边缘 clamp/mip 结果不对；`wrap` 对 UI 多为 0/7（CLAMP_TO_EDGE）。
6. **整帧 gameplay 影子捕获不可靠**：单帧 3683 draws / 532 纹理，每个 scope `QueueSubmit + QueueWaitIdle`，其中单 scope 2312 个 object group 的提交出现 `scope submit fail wait=-4`（`MLN_STATUS_DEVICE_LOST`），且同配置另一次运行在驱动内 SIGSEGV（`libEGL_impl.so+0x56c134`，调用栈最后为 `nvnQueueSubmitCommands`，当时已上传 532 纹理/10s）。判断是超大单 pass 提交 + 数百次同步上传/资源创建触发驱动问题；影子模式只用于 UI 小帧（241 draws/25 纹理）验证，正式直通不能这样单帧同步重放。
7. **帧号触发不可靠**：见成功经验 9。
8. **读档界面 RT0 合成层全黑（b478 当前卡点，尚未定论）**：RT2 背景正确，但 1920x1080 合成目标 RT0 只有黑底和少量 UI 边线。日志出现 `tex#12 ptr=0x5eb1bb8c00 fmt=25 320x180 data=3cc883000` 与 `tex#3 ptr=0x5eb1bb8980 fmt=25 1280x720 data=3cc883000` 共享同一 `storage_addr` 但 ptr 不同；怀疑帧内 RT 被当作纹理采样时使用了不同的 MlnTexture/view 对象，`ds_find_img(ptr)` 未命中就退回上传 guest 内存（影子渲染未写回 guest，读到旧内容/黑）。已加 `rtimg/rtbind/rtalias/rtalias-dim` 日志与同尺寸 storage 别名匹配，待验证。
9. **3D 纹理/多层/多 mip**：`fmt=29 RGBA16F 256x32x16` 是 3D 噪声 LUT（data_size=1MB=256*32*16*8），当前按 2D level0/layer0 上传会采样错误；多 mip（lv=4/10）也只传 level0，后续需补 3D view、逐 mip/layer 上传与完整 sampler lod。
10. **纹理格式覆盖不全**：gameplay 帧日志还出现 fmt `0x2A/0x3F/0x4B/0x97..` 等未支持或只支持部分（当前 `tex_skip=1071`），需要按 `upstream\runtime\nvn\vulkan\textures.c` 的 `fmt_of()` 全表补齐（含 ASTC/BC7/BGRA/packed565 等）。

10. **image layout 统一用 `MLN_IMAGE_LAYOUT_GENERAL`（b478 后续修复）**：影子首版让 RT 附件用 `COLOR_ATTACHMENT_OPTIMAL`、采样用 `SHADER_READ_ONLY_OPTIMAL` 且 pass 间无 barrier，结果"写进 RT2 的图再被采样"读到全黑（读档界面 320x180/480x300 模糊链、UI 合成 RT0 全黑）。改成附件/采样/深度附件全部 `GENERAL`（与 Vulkan 后端一致）后，scope#40 立刻合出真实画面（RT0 extrema 0–255）。另外 `fill_rt` 必须把 `MlnTexture` 的 `storage_addr/storage_size/format/swizzle/stride/levels/...` 填进 `DShadowTex`（RT 元数据），否则 `rtimg` 日志 data=0，`rtalias` 永不相交。
11. **调试开关**：`LARECOMP_MLN_DIRECT_TRACE_BIG=1`（≥1280x720 目标 draw）、`LARECOMP_MLN_DIRECT_TRACE_ALL=1`（全量 draw+每个纹理绑定 `bigbind src=rt/guest/alias/guestfail`）、`LARECOMP_MLN_DIRECT_NOCULL=1`（强制 cull none，用于排除 winding/cull 问题）。当前读档界面：`draws=411180 ok=240 scopes=65 sub=64 prog_ok=18 tex_up=24/25 imgs=34`，RT2（1280x720 原画）与最终合成 RT0 均有内容；240/300 与 320x180 模糊链中间 RT 读回仍全黑，UI 文字/面板合成待查（下一步看 alpha/blend 与 R8 字形 RT 的 dump 通道）。

## 关键位置

- 直通渲染器：`backends\BOTW2MaleoonNative\overlay\runtime\nvn\mln\mln_maleoon.cpp`（顶部 Tegra/格式 ABI；`ds_get_tex`/`ds_tex_view_swz`/`ds_sampler_for`；`ds_get_pipe`；`ds_make_binding_set`；`ds_draw`；`ds_scope_submit`；`ds_readback_top`）。
- 桥接：`mln_direct_shadow.c`（`fill_tex_full` 负责 swizzle 优先级与完整 texture 字段）；ABI：`mln_direct_shadow.h`。
- Vulkan 对照：`overlay\runtime\nvn\mln\mln_vk.c`（`vk_tex_upload`、`mln_bc_decode`、`vk_desc_bind_inner`、`mln_bind_swz_map`）；格式表：`upstream\runtime\nvn\vulkan\textures.c`、`upstream\runtime\nvn\formats.c`；Tegra：`upstream\runtime\nvn\tegra.h/.c`。
- 日志/产物：`work\cli\perf\b478_*.log`、`work\cli\perf\direct\b478_*`；触发命令：`aa start -b nx2h.ujx94pc.botw -a EntryAbility --ps nx2m '<base64({"seq":ms,"cmd":"capture"})>'`。

## 补充（b491，2026-12-31）：字体 atlas 是 linear 动态纹理——不能一律 deswizzle

- **规则**：guest 纹理中 `(flags & 0x50) != 0 || target == 10` 的是 **linear（CPU 写入）** 纹理，按行 pitch 拷贝（`pitch = (flags & 0x10) && stride ? stride : w * bpb`，用 `data_size` 限制可读长度、越界行补零），**不能**套 Tegra block-linear deswizzle；其余纹理才走 `tegra_layout_init/tegra_level/tegra_deswizzle`。判定与 vk 上传器（`mln_vk.c` 的 `linear = ((t->flags & 0x50) != 0) || t->target == 10`）保持同一口径。`DShadowTex` 需带 `flags`（b491 新增，`fill_tex_full`/`fill_tex_obj` 都要填）。
- **动态刷新**：`flags & 0x10` 的 linear 纹理是 CPU 动态写入的（BOTW 字体 glyph cache：2048×4096 R8 flags=0x14 stride=2048；vk 的 b96 注释点名），快照上传后会过时。shadow 的 `ds_get_tex` 对这类纹理（`DTex.dyn`）每次命中缓存都重新解码、FNV 比对内容哈希，变了就 `ds_upload_image_data` 重传（日志 `shadow: texrefresh`）。
- **症状识别**：如果 deswizzle 用错在 linear 纹理上，转储的特点是非零像素总量不变、但只在 128 行块（block=16 GOB）内重排，字形被横向“涂抹/糊化”，按游戏 UV 去取是空的；采样时 FS 的 `tex.a <= 0 → discard` 让整层文字消失。看到“字形糊 + UV 区为空 + 总量对得上”就应先查 linear/deswizzle 判定而不是继续怀疑采样/视图层数。
- 附带结论（保留的探针）：`fs:28d0b545:{dbg,mask,uv,texprobe,texlod}` 这一套 GLSL 调试模式对“采样值/视图层数/UV 范围”定位仍然好用；单通道纹理展开 RGBA 时在 `ds_get_tex` 顺手转储 PGM（`mln_direct_atlas*`）可离线核对 UV。
- b491 clean 读档界面：`texup#8 flags=14 target=1 stride=2048 lin=1 dyn=1`，rt7 `alpha_nz=942/25200`（原 0），rt0 合成图文字、日期、地点、缩略图、“自动保存”、“取消 Ⓑ”全部正确；面板外模糊背景层仍黑（待后续）。

## 补充（b492–b508，2026-12-31）：shadow 合成层“背景被抹黑”收尾——UpdateUniform 重放 + 跨帧 RT 内容（自适应唤醒）

- **经验 8 已结案（两个根因）**：
  1. **shadow op-walk 必须重放 `MLN_OP_UPDATE_UNIFORM`**：`g_bridge_hooks.update_uniform` 缺失时，64KB driver-const 窗口在每帧快照到的都是命令缓冲末次写入的内容，blur 等你以为“参数正常”的 pass 实际 uv 全错（采到贴图角）。修法 `b_update_uniform { memcpy((void*)dst, src, size); }`（`mln_direct_shadow.c`）。
  2. **跨帧常驻 RT 内容缺失**：读档界面 UI 合批里有一个全屏 quad（pair 0x5ff8984800，bl=(5,6,5,6,1,1)）采样 `320x180 fmt=3d(RGBA16F) data=0x3d32ac400`；该纹理是**进入读档界面转场帧**里作为 RT 渲出来的（b506 RT inventory 显示 frame≈3362 首次绑定，之后只读不写）。shadow 只在 trigger 的那一帧 active，转场帧没被它渲染过 → 没有 DImg → 绑定回退 `src=guest` → guest 内存全零（FNV64 == 全零哈希）→ 采到黑 alpha=1 → **整张 rt0 被抹成 (0,0,0,255)**（nonblack 从 8.23M 一步掉到 2073600=像素数）。
- **修法**：`LARECOMP_MLN_DIRECT_ADAPTIVE=1` 自适应唤醒——`ds_rt_note()` 每帧（inactive 也跑）记录 RT 身份（ptr/fmt/w/h），**见到从未见过的新 RT 身份就当场把 shadow 唤醒执行该帧，并 keep-alive 默认 8 帧**（env `..._ADAPTIVE_KEEP`）。这样跨帧 RT 内容像真后端一样被产生、留在 `g_ds.imgs` 里（含 data_addr → 后续帧 alias 命中 `src=rt`）；capture trigger 仍只 dump 目标帧。唤醒帧不 dump 不 trace（TRACE 输出用 `g_ds_capture_now` 门控，b507）。
- **调试方法经验**：
  - 逐 draw 二分：`PEEK=n`（该 draw 后提交+读回）只能单点；`PEEKRANGE=a:b` 每 draw 读回后要 (a) **把图像 layout 从 TRANSFER_SRC 还原回 GENERAL**，(b) 清 color_clear/depth_clear、has_draw=0、nogs=0 后 `sc_open=1` 重开同 scope，否则后续 draw 静默无效（hash 不变，很容易误判“这些 draw 没画东西”）。`PEEKONLYTOP=1` 只 dump 最大的 RT 提速。
  - 判断“整屏被某 draw 抹掉”的指纹：`nonblack` 恰好 = 像素数且 `alpha_nz`=像素数（每像素只剩 alpha 非零）→ 采样到 (0,0,0,1) 的黑 quad；再查该 draw 的 `bigbind ... src=` 是 rt/alias/guest，`texup#... hash=` 是否等于全零 FNV64（`1469598103934665603` 起 FNV-1a）。
  - `rtinv frame=N ...`（inactive 帧记录新 RT 身份）是判断“某块 RT 内容是哪一帧产生的”的低成本手段（不渲染不拖慢）。
  - 常驻模式性能：shadow 每 scope `QueueSubmit+QueueWaitIdle`，每帧几百 ms；`TRACE_ALL` 的 dlog 是最大拖累，必须只在 capture 帧开。
- **结果**：b508 触发帧 `bigbind ... 3d32ac400 src=rt`；rt0 `nonblack=8080276`（第二次 7943438），合成图=完整读档界面（模糊底+标题+5 槽+缩略图+自动保存+取消B+logo）。两次 run 底图底色略异（唤醒落点不同），UI 一致。
- **仍存差异（非合成层）**：真机 NVN 读档背景是“模糊的实机画面”，shadow 底图是“模糊 key art（带标题菜单残影）”——背景源图问题，待后续（跨帧/上屏画面在上屏路径未进 shadow）。
## 补充（b509–b519，2026-12-31）：direct-v2 CPU 路径与 plan cache 的成功/失败经验

- **成功：动态 CPU 写纹理用 OS 页写跟踪门控刷新**。`vk_pages_changed(addr,len,since,&now)`（exec.c）返回 0=未变 / >0=变了(now 更新) / <0=不可跟踪；`ds_get_tex` 新建 dyn 纹理时武装 `wgen`，`ds_refresh_tex` 先查它，未变直接返回。否则 2048×4096 字体 atlas 每 bind 解码 + 哈希就是 1452ms/帧。注意 `vk_pages_changed` 是 C 符号，必须写在匿名 namespace 之外显式 `extern "C"` 声明。
- **数据：Maleoon API 原语成本**（b515 ds_apibench）：CreateGraphicsObjectGroup 37µs / Destroy 11.6µs / **UpdateGraphicsObjectGroup 0.28µs** / CreateBindingSet 4.3µs / MakeBindingSet 3µs。→ 持久 OG + modifiers 更新是对的路线；要省的是「创建」与「每 draw 填 binding set」。
- **成功：plan cache（b516–b518）**：DPlan 以 (pipe, state 静态字段, indexed) 哈希；每个 (plan, 帧内 use 序号) 一个 DPlanInst 持有自己的 binding sets 和持久 OG；每帧只需 fill + `ds_og_update`（modifiers：BINDING_SETS、VERTEX_BUFFERS、INDEX_BUFFER、COMMAND、VIEWPORT、SCISSOR、BLEND_CONSTANTS）。必须把 `DS_PLAN_MAX_INST` 开到 96，否则单 plan 每帧用 >24 次会回退旧路径、每帧重建 62 个 OG（og_ms 0.6–0.7ms）。
- **失败/踩坑**：
  1. **OG 不能同 plan 单份复用**：UpdateGraphicsObjectGroup 的效果是在提交执行时读取，同帧多次 update 同一 OG，所有 draw 看到的是最后一次 update 的内容（rt0 大面积错）。必须每 (plan, use-index) 独立 OG。
  2. **plan key 必须含 indexed 标志**：COMMAND modifier 不改变创建时的命令类型（DRAW vs DRAW_INDEXED），混用后 rt3/rt4/rt7 全异常。
  3. **跨 run 的 dump 数值（nonblack/asum）不能直接当对错判据**：读档界面有淡入动画，抓帧相位不同数值差很多（b517 三次 run 数值都不一样但图都对）。判定要么同 run A/B（env 切换）要么看图。
  4. concurrency 语义：ICD 从不调 UpdateGraphicsObjectGroup（驱动契约 MLN-CONTRACT-012），in-flight 合法性未验证；目前靠每帧一次 QueueWaitIdle 保证安全。以后若做双缓冲/延迟 wait 需注意。
- **现行性能画像（b519，读档界面 133 draws/frame）**：draw_ms/f 2.6–3.5 = bsfill 1.7–2.3（含 snap 0.62–0.74ms，1238 次/f 2.7MB/f）+ bsupd 0.3–0.5 + rest 0.45 + keep 0.1 + pipe/gmem 0.1；scope 0.2；QS 2.0–2.5；wt 7.3–9.4 为 GPU 执行；ds 0.2。总 direct CPU ≈ 5–6ms/frame。
- **外推结论**：每 draw fill ≈13µs（snap 5µs + UpdateBindingSets/构建 8µs），3850 draws/frame 的 gameplay 线性外推 ≈50ms/frame，远超 45fps 的 22.2ms 预算。下一阶段必须：① binding 描述符缓存（同值跳过 UpdateBindingSets 或持久 UBO/SSBO 用页写跟踪增量更新，避免每 draw memcpy 快照）；② 降低每 draw 的 modifier 数与 update 开销；③ 接 direct present（Maleoon WSI）后测 gameplay 真实整帧成本。
## 补充（b520–b524，2026-12-31）：把 direct 影子带进 gameplay 时踩的坑

- **崩溃定位技巧（成功）**：崩溃报告里的 `last vkdbg:` 来自 mln_vk.c 的 `t_last_vdbg`。给 mln_vk.c 加 `mlnVkSetLastDbg()`，并在 direct 影子的每个驱动调用前用 `DS_STEP(...)` 写入上下文（含关键参数），crash 时就能直接看到"最后一步是什么、参数是什么"。例：`fill.UBS set=0 nw=4 | b160 t1 img=0xfffffffffffff000` 一眼看出 view 指针是垃圾值。
- **失败根因（已修）**：`DImg` 在 `ds_rt_ensure` 里逐字段赋值，**漏了新加的 `view_arr`** → 采样 RT 数组时 `ds_img_array_view()` 把未初始化内存当 `MlnResourceView` 传给 `UpdateBindingSets` → libEGL_impl SIGSEGV。教训：C++ 结构体数组手工逐字段初始化新增字段必漏，加字段要么 memset 整条要么用初始化列表。
- **失败根因（未修，重要）**：`MlnUpdateGraphicsObjectGroup` 在 gameplay 的加载段**必崩**（libEGL_impl 写地址 0），与具体 modifier 无关：PLANMODS 取 15/7/1（只留 BINDING_SETS）都崩，崩溃前 `OGUpdate ... nm=1 idx=1 nvb=1 bs=1/有效指针`。该 API 在 ICD 里从未使用（CONTRACT-012：更新语义从未验证）。读档 UI 能跑只是侥幸；**plan cache（PLANCACHE=1）不能用于 gameplay**，当前用 `PLANCACHE=0` 旧路径进游戏验证画面。
- **容量上限（已修）**：`DD_MAX_PIPES=1024` 对 gameplay 远远不够（full 后 `ds_get_pipe` 返回 null → `prog_fail` 88 万次 → 游戏内只画 HUD）。改 8192；且 `ds_get_pipe` 原来线性扫 pipes 数组（1024 条 × 每 draw），加 `DD_PIPE_HT 16384` 开放寻址哈希后 pipe_ms 从 11.6ms/f 降下来。`DD_MAX_IMGS 768→2048`。`g_plan_ogs` 只增不删，plan 表也放大到 16384/32768/262144 并加"plan og table full!"告警（表满会导致 OG 误销毁→悬垂指针）。
- **gameplay 画面结论（两组存档一致）**：2D HUD 图层正确（心/耐力/小地图/指南针），但 1920x1080 合成层里 3D 场景是一张很糊的黄绿背景（不是真 3D）；`ds_readback_top` 按面积取全历史 top8 RT 且每个 RT 只 dump 一次（`im->dumped`），游戏内 1600x900 6 色 G-buffer 的 RT 并没有被完整 dump，无法判定主场景是否画对。要对比 gameplay 画面，先要把 dump 改成"按 capture 帧 scope 的 RT 定向取"。
- **gameplay CPU 现状（PLANCACHE=0，ALWAYS）**：5–6.7 fps；draw_ms/f 83.97（bs 42.6 + rest 40.7），og_ms 32.5（3882/f）、snap 12.0（32193/f 105MB/f）。每 draw 重建 OG/绑定集是绝对大头 → 不修好 plan cache 谈不上 45fps。
## 补充（b525–b655，2026-12-31 ~ 2027-01-01）：直通上屏、暂停菜单/读档界面收尾、HDR 量化与 gameplay 调试经验

### 一、架构节点
- **b541/b542 直通上屏**：`mlnVkPresent` → `mlnDirectPresentTexture`（`mln_maleoon.cpp`：持久 host-visible TRANSFER_DST buffer 回读被呈现的 guest window texture 的直通 RT，CPU 转 RGBA8）→ `vk_mln_present_rgba`（device.c：RGBA8 UNORM up_img → present shader → 10-bit 中间图 → HDR swapchain）。`g_ds_always` 缺省取 present 模式（每帧都渲）。**PLANCACHE 默认 0**：b523 `MlnUpdateGraphicsObjectGroup` 在 loading 段写地址 0 崩溃未修，gameplay 不能开 PLAN CACHE。
- **b640/b641 `LARECOMP_MLN_DIRECT_ONLY`（跳过 Vulkan lowering）证伪**：Vulkan lowering 的 writeback 副作用（swizzle 写回 guest heap）不能跳过，草地/植被依赖它；开关保留可 A/B。
- 桥接（`mln_direct_shadow.c` `fill_tex_full/fill_tex_obj/fill_view/fill_rt`）给直通的 view 字段：`view_mask`（bit0=mip、bit1=layer、bit2=format 覆盖、bit3=swizzle 分量）、`view_format`、`view_level_min/max`、`view_layer_min/max`。

### 二、guest view 的 setmask 4 位必须逐位实现（direct 影子最容易漏的地方）
| setmask 位 | 语义 | direct 实现（mln_maleoon.cpp） |
|---|---|---|
| bit0 mip | 绑到 RT 的某 mip 级（暂停菜单 480/240/120/60/30 模糊金字塔写 mip1..4） | DImg 带 `levels` 多 mip 图（b548）；附件用 `ds_img_slice_view(im, lv, ly)`（baseMipLevel=lv、levelCount=1）；采样 `ds_img_mips_view`（b587 全覆盖 mip 视图） |
| bit1 layer | 数组纹理第 ly 层（1024x1024x8 R16 地形高度图） | DImg 带 `layers`（b576）；附件 slice view baseArrayLayer=ly；采样用 full 2D_ARRAY 视图（全 layer+全 mip——b576 修过 layerCount=1 导致 layer>0 采不到的 bug） |
| bit2 format | **sRGB twin view**（UNORM 图上以 SRGB 格式绑定/采样） | `ds_img_fmt_view(im, lv, ly, fmt)`：RT 图创建带 `MUTABLE_FORMAT`，另建 covering view 缓存在 `DImg.view_alt`；`ds_begin_render` 把 `s->cf[i]` 换成覆盖格式（管线按 SRGB 建）；present 对 `srgb_rt` 图不再 CPU 编码（b655） |
| bit3 swizzle | 视图分量重排（alpha→ONE 等） | 采样 RT 时 `ds_rt_swz_view()` 按 `tb->swz` 建带 components 的 image view（b647/b648）；guest 纹理走 `ds_tex_view_swz` |
- **NVN target 2 = 3D 体积 RT**（读档/暂停菜单 8x8x8 调色 LUT，一笔 8-MRT 逐 slice 烘焙）：`MLN_IMAGE_TYPE_3D + MLN_IMAGE_DESCRIPTOR_2D_ARRAY_COMPATIBLE_BIT`；每个附件用 `baseArrayLayer=ly` 的 2D slice view（**ly=0 也必须新建**，3D 基视图不能当附件）；采样绑 3D 视图（`ds_rt_swz_view` viewType 随 `is3d`）。若按 2D layers=1 建 → 8 个附件全钳到 slice 0 → LUT 采样全是垃圾 → 背景偏色/暗蓝平底（b654）。

### 三、读档界面模糊背景（P0）完整链路与 4 个修复
- 链路（b653 `TRACE_F64=1` 抓到；fmt64 烘焙只在「按 A 打开列表」那一瞬间发生，稳态帧只读不写）：上一帧标题 key art D0(1920x1080 fmt64) → 1280x720 D35 → 320x180 D36 → 水平/垂直 3-tap 乒乓 ×12 → 8-MRT 8x8x8 LUT D38 → FS `7dec6d7d` 3D LUT 调色（`rgb=fma(c,0.875,0.0625); out=texture(sampler3D, rgb)`）→ D39(320x180 fmt64，常驻) → 每帧 UI scope 的 `d4fa32da`（×0.70588 全屏）盖到 D0。
- 修过的 4 件事：
  1. **b646 批量提交不可靠**：batch=1（一帧所有 pass 合成一个 scheduling graph 单次 submit、depResourceCount=0）时 RT 依赖随调度漂移（同一份代码 plan/pool 开关不同结果不同）→ 默认 per-scope submit（`LARECOMP_MLN_DIRECT_BATCH=1` 可开回）。
  2. **b648 RT 采样没套 guest view swizzle**：320x180 0x3d 快照 alpha 只有 170（2-bit）→ 覆盖只有 2/3 不透明 → 右侧菜单残影透出 → `ds_rt_swz_view()`。
  3. **b654 3D RT/LUT 当 2D 建**（见上）。
  4. **b655 sRGB twin view 被忽略**（见下）。
- 验收口径：与 VK 现场**同入口**对比（标题→A→列表）；`ref_vk\list_s1/s2.jpg` 是「游戏内暂停→读档」入口（背景=模糊实机画面），不能和标题入口直接比。b654 与 VK 现场背景掩膜 **MAE 0.70 灰度级（修前 19.77）**。
- 「只发生一次的转场/烘焙」抓取法：不要靠 capture 帧碰运气，加按目标格式/尺寸门控的 trace（`LARECOMP_MLN_DIRECT_TRACE_F64=1` → `cf[0]==64 && w<1920` 的 scope 强制 trace），一次 run 就能抓全链。

### 四、HDR 与量化：用户说「截图看着对、真机屏上不对」时先查这里
- 真机 HDR 链路（`vulkan/device.c`）：direct 呈现 RGBA8 → 10-bit `A2B10G10R10` 中间图 → present.frag（SDR sRGB/BT.709 → BT.2020/PQ）→ `HDR10_PQ` swapchain；日志 `[hdr] selected 10-bit surface ... cs=HDR10_PQ`、`[hdr] compose pass ... intermediate`、`[hdr] swapchain ... active=VIVID white=203 peak=1000`。**截图只反映 SDR 路径**，HDR 才看得出的问题只能用真机目视验收。
- **规则：暗部色带/断层、发灰、过曝，且 SDR 截图复现不了 → 先查 8-bit 量化发生在哪一步**（UNORM 图 vs SRGB 管线、RT 视图格式覆盖、present 的 CPU gamma 编码多了/少了）。
- b655 根因：direct 忽略 RT 的 sRGB view（`view_mask&4`，NVN view 0x38 → VK 43）→ 线性值写进 8-bit UNORM（dump 暗背景只有 20 个线性码 R 26..45）→ present 阶段 CPU sRGB 编码步长 1.5–2.5 码 → 被 HDR PQ 放大成可见色带（**HDR 是放大器不是根因**；VK 同样走 HDR 没断层）。修后 dump 同块 63 个 sRGB 码（R 53..115，步长 1 码）。判据日志：`rtfmtview ... mask=4 vf=38 imfmt=37 -> cf=43`、`rtfview D1 1920x1080 fmt 37 -> 43`、`present: direct 1920x1080 fmt=37 pg=0 srgb_rt=1 ok=.. fail=0`。

### 五、调试工具与方法
- 探针家族（全部 opt-in env，`LARECOMP_MLN_DIRECT_` 前缀）：`TRACE_ALL/TRACE_BIG`、`PEEK/PEEKRANGE/PEEKPRE/PEEKSCOPE/PEEK_FILTER=WxH:fmt/PEEKONLYTOP`、`SKIP_DRAW="rel:ord"`、`BIGUB=f<fs>,v<vs>`、`TRACE_F64=1`、`DUMPTEX=1`、`RTVIEW=<fs8>:<mode>`、`PRESENT_GAMMA`、`B10BLEND`、`BIASDYN`、`TSZFIX`、`BATCH`、`PLANCACHE`、`BSPOOL`。
- 逐 draw PEEK（`PEEKRANGE`）读回后要把 layout 还原 GENERAL、清 clear 标志、重开 scope，否则后续 draw 静默无效（b525 经验）；「整屏被某笔抹掉」的指纹：`nonblack == 像素数 && alpha_nz == 像素数` → 某个 quad 采到 (0,0,0,1)。
- **动态状态回归（b602→b639）**：`ds_dyn_state()` 给所有 program 声明了 `DEPTH_BIAS/DEPTH_BIAS_ENABLE` 却从不写值 → 驱动读未初始化垃圾 → 深度预通道被垃圾偏置打乱 → alpha-tested 植被塌成锯齿块+米白孔洞、**每次 run 斑块位置都变**（不是时序，是内存布局随机）。定位法：历史截图按 build 号排开看同一 crop，找「从哪个 build 起坏」→ 看该区间代码注释。修法：动态状态只声明真正会写的（VIEWPORT/SCISSOR/BLEND_CONSTANTS），把 BIAS 改 opt-in `LARECOMP_MLN_DIRECT_BIASDYN=1`。
- **Maleoon VS 的 `textureSize()`/`textureQueryLevels()` 返回占位 (1,1)**（b619）：全屏 VS 用 textureSize 派生屏幕 uv 的地方整体错位（山脊白帽、雾 LUT 横移、深度线性化错位）。修法：`mln_shader.c` 把 VS 的 `ivec3 tsizeN(int l){return ivec3(textureSize(tN,l),1);}` 改写成读 `layout(std140,set=0,binding=100) uniform DsTexSz {uvec4 texsz[16];}`，direct `ds_fill_binding_set` 每 draw 填真实尺寸（`TSZFIX`；改写失败回退原 GLSL）。
- **对比纪律**：key art 每次启动随机、读档界面淡入相位不同、旋转角度有几度误差 → 跨 run 不能直接比绝对色/数值；要同入口、同 art，或 art 无关量（白字峰值、暗角、边缘能量），或者同 run A/B / 直接看图。
- 真机纪律：每次 run 前清空 `botwrecomp.log`（无轮转，`nx2m log` 拉整文件会卡死）；测试结束只 `nx2m stop`/`aa force-stop`，绝不 `power-shell suspend` 锁屏。

### 六、关键文件
- 计划与记录：`doc\画面修复计划-20270101.md`（P0/P1/P2 + 执行日志）、`doc\实验记录.md`（0330–0342）、`work\cli\perf\regress\回归参考集.md`。
- 抓图：`work\cli\perf\direct\p0_list_cap.ps1`（读档列表，direct，带 DLC 页 B 返回）、`work\cli\perf\regress\capture_parity_vk.py`（vulkan）、`work\cli\b277\capture_parity.py`（mln）。
- 参考图：`work\cli\perf\regress\ref_vk`（Vulkan group2 s1–s3 四角度 + list）、`ref_b642_mln` / `ref_b643_mln` / `ref_b644_mln`。
