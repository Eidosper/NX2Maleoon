// botwrecomp settings for the OHOS shell (NX2Harmony backend). Stored in files/settings.json and written out to the
// two files the native runtime reads from its data root (files/):
//   botwrecompandroid.ini   BOTWRecompAndroid's own settings (frame_rate, resolution, upscaler, effects, language...)
//   botwrecomp_launcher.ini OHOS launcher preferences (debug_mode, hardware_decoder, input/layout options)
// Every change applies at the next start unless the key is in RESTART_KEYS; hdr/hdr_white configure the runtime's
// 10-bit BT.2020/PQ HDR10/HDR Vivid output (requires restart); stage-two/three items (HarmonyOS upscaling/frame
// generation, ray tracing, LUT) remain placeholders where noted.
import { fileIo as fs } from '@kit.CoreFileKit';
import { deviceInfo } from '@kit.BasicServicesKit';
import { loadXegStats, xegSpatialReady, xegFrameGenReady, xegRayTracingReady } from '../../diagnostics/XegStats';

// Phones (including foldables such as the 3K+ tri-fold) only offer the meaningful output choices: full-screen auto
// (composed at the scene's maximum resolution and scaled to fit by the present pass), 1/2 native, and 4K under 画质预览. Fixed 540p–2K
// output scales stay available on HarmonyOS PC/2-in-1.
export function isPhoneDevice(): boolean {
  try {
    return deviceInfo.deviceType === 'phone';
  } catch (e) {
    return false;
  }
}

export function phoneOutputAllowed(value: string): boolean {
  return value === 'auto' || value === 'half' || value === '2160';
}

let gCapClampNotice = '';
export function capabilityClampNotice(): string { return gCapClampNotice; }

let gDisplayHdrMask = 0;
let gDisplayHdrNits = 0;
let gDisplayHdrKnown = false;
let gDisplayHdrSdrNits = 0;
let gDisplayHdrMaxHeadroom = 1;

// Filled by common/Device.ets from display.getDefaultDisplaySync().hdrFormats / getBrightnessInfo(); written to
// botwrecomp_launcher.ini so the runtime's performance overlay can show panel capabilities next to HDR status.
// known=false means the display API did not return hdrFormats (unknown capability: do NOT treat as "unsupported").
export function setDisplayHdrInfo(mask: number, nits: number, known: boolean = true, sdrNits: number = 0,
  maxHeadroom: number = 1): void {
  gDisplayHdrMask = mask;
  gDisplayHdrNits = nits;
  gDisplayHdrKnown = known;
  gDisplayHdrSdrNits = sdrNits;
  gDisplayHdrMaxHeadroom = maxHeadroom;
}
export function displayHdrMask(): number { return gDisplayHdrMask; }
export function displayHdrPeakNits(): number { return gDisplayHdrNits; }
export function displayHdrKnown(): boolean { return gDisplayHdrKnown; }
export function displayHdrSdrNits(): number { return gDisplayHdrSdrNits; }
export function displayHdrMaxHeadroom(): number { return gDisplayHdrMaxHeadroom; }

export class Choice {
  value: string;
  label: string;
  constructor(value: string, label: string) { this.value = value; this.label = label; }
}

export const V_ALL = 0;

export class SettingOption {
  key: string;
  group: string;
  title: string;
  fallback: string;
  choices: Choice[];
  note: string;
  versions: number;
  numeric: boolean = false;
  min: number = 0;
  max: number = 1;
  sliderMax: number = 1;
  unit: string = '×';
  constructor(key: string, group: string, title: string, fallback: string, choices: Choice[], note: string = '',
    versions: number = V_ALL) {
    this.key = key; this.group = group; this.title = title; this.fallback = fallback; this.choices = choices;
    this.note = note; this.versions = versions;
  }
  shownFor(_gameVersion: string): boolean { return true; }
}

export class NumberOption extends SettingOption {
  constructor(key: string, group: string, title: string, fallback: string, min: number, max: number, note: string = '',
    versions: number = V_ALL, sliderMax: number = 0, unit: string = '') {
    super(key, group, title, fallback, [], note, versions);
    this.numeric = true;
    this.min = min;
    this.max = max;
    this.sliderMax = sliderMax > 0 ? Math.min(sliderMax, max) : max;
    this.unit = unit;
  }
}

export function numberValue(o: SettingOption, text: string): string {
  const n = Number(text);
  const v = isNaN(n) || text.trim().length === 0 ? Number(o.fallback) : n;
  return Math.min(o.max, Math.max(o.min, v)).toFixed(2);
}

export const GROUPS: string[] = ['性能', '渲染', '画质', '画面', '操作', '作弊', '诊断'];

export function optionShown(o: SettingOption, _s: BotwSettings, _gameVersion: string): boolean {
  return o.shownFor(_gameVersion);
}

export const OPTIONS: SettingOption[] = [
  // 性能
  new SettingOption('frame_rate', '性能', '帧率目标', '30',
    [new Choice('30', '30 fps'), new Choice('60', '60 fps'), new Choice('120', '120 fps')],
    '30：阶段一稳定运行档；60 / 120：阶段二高帧率目标（可不满帧）。90 档已确认不做'),
  new SettingOption('console_mode', '性能', '运行模式（主机 / 掌机）', 'docked',
    [new Choice('docked', '主机模式（底座，900p 基准）'), new Choice('handheld', '掌机模式（720p 基准）')],
    '主机模式（底座）向游戏报告底座状态，BOTW 原生按 1600×900 渲染；掌机模式报告掌机状态，原生按 1280×720 渲染，主要降低原生负载与功耗。游戏内容与特效一致，差异主要是原生分辨率、清晰度与耗电'),
  new SettingOption('resolution', '性能', '渲染最高分辨率', '900',
    [new Choice('720', '720p（1280×720）'), new Choice('900', '900p（1600×900，游戏原生）'),
      new Choice('1080', '1080p（1920×1080）'), new Choice('1440', '2K（2560×1440）'),
      new Choice('2160', '4K（3840×2160，仅画质预览）'),
      new Choice('half', '1/2 本机（按屏幕比例自适应）')],
    '3D 场景的最高渲染分辨率（单位是画面高度，界面/HUD 不受影响）；关闭动态分辨率时锁定此值，开启动态分辨率时以此为上限在 50%–100% 间自动升降（2K ≈ 1.4×1080p 宽 / 2×720p 宽）。「1/2 本机」按画面实际显示尺寸取线性分辨率一半：窄于 16:9 的折叠/三折叠按宽度一半算（如 3184 宽 → 约 1592×896），16:9 及更宽按高度一半算（16:9 即约 1600×900）。4K（2160 行，场景约 3840×2160，10:7 扩大视野时约 3840×2692）仅用于画质预览：默认灰置，开启「画质预览」后才能选；部分机型可能因显存/带宽出现极低帧率或闪退'),
  new SettingOption('dynamic_res', '性能', '动态分辨率', 'off',
    [new Choice('off', '关（锁定最高分辨率）'), new Choice('on', '开（最高值的 50%–100% 自动升降）')],
    '关：锁定上方「渲染最高分辨率」不动；开：以所选最高分辨率为上限，按帧时间与 GPU 负载在 50%–100% 间自动升降（如 2K 上限时在 720p–1440p 间变化）'),
  new SettingOption('output', '性能', '输出分辨率', 'auto',
    [new Choice('auto', '全屏（自动：跟随最高渲染分辨率）'), new Choice('half', '1/2 本机（半分辨率）'),
      new Choice('2160', '4K（3840×2160，仅画质预览）'),
      new Choice('1440', '2K（2560×1440，仅 PC）'), new Choice('1080', '1080p（1920×1080，仅 PC）'),
      new Choice('900', '900p（1600×900，仅 PC）'), new Choice('720', '720p（1280×720，仅 PC）'),
      new Choice('540', '540p（960×540，仅 PC）')],
    '最终上屏图像（场景 + HUD）的大小。自动档跟随「渲染最高分辨率」合成（例如最高 720p→720p、900p→900p、1080p→1080p、2K→2K；1/2 本机按实际半分辨率），再由上屏 pass 贴合窗口/屏幕放大；动态分辨率下降时合成与 HUD 保持在最高分辨率，不随动态抖动，也不会在 3K 三折叠上以原生 1791 行跑 FXAA/超分/调色等全屏 pass；手机/折叠屏只保留三个有意义的选项：全屏自动（跟随最高渲染分辨率）、1/2 本机（半分辨率）、4K（仅画质预览）；固定 540p–2K 窗口档位仅鸿蒙 PC/2-in-1 显示。3D 场景的渲染分辨率在「最高分辨率」里单独设置，与本项独立'),
  new SettingOption('core_turns', '性能', '核心轮转调度（实验）', 'off',
    [new Choice('on', '开'), new Choice('off', '关')],
    '模拟器核心 0–2 线程轮流执行的实验开关；默认关闭，开启会显著拖慢读档与场景加载，仅用于排查帧调度'),
  new SettingOption('cpu_affinity', '性能', 'CPU 绑核 / 调度实验档', 'off',
    [new Choice('off', '关（P0 基线）'), new Choice('qos', '仅 QoS 高优先级（P1）'),
      new Choice('render_prime', '渲染线程→超大核（P2）'), new Choice('critical_big', '渲染+主线程→大核（P3）'),
      new Choice('split', '分核：渲染→中/性能核，主线程→超大核（P4）'),
      new Choice('all_big', '全部运行时线程→大核（P5）'), new Choice('little', '仅小核（P6 负对照）'),
      new Choice('split_qos', '分核 + QoS（P7）')],
    '默认关（P0 基线，不改变系统调度）。各档位按本机实时 CPU 拓扑计算掩码（不写死核号），仅在启动时生效，修改后需完整重启游戏；若本机读不到多丛集拓扑则自动保持默认调度。P1/P7 通过 libqos.so 的 OH_QoS_SetThreadQoS 提示调度，库不可用时自动退化为仅绑核。仅实验用，诊断页可看到拓扑与是否生效'),
  new SettingOption('frame_gen', '性能', '鸿蒙超级插帧（实验）', 'off',
    [new Choice('off', '关（默认）'), new Choice('on', '开（实验，需要重启游戏）')],
    '实验性接入 HarmonyOS FrameGeneration（libframegeneration.so，HMS_FG_*_VK 插帧）：使用上一帧与当前帧的场景深度和相机矩阵生成 1 帧中间帧；需要重启游戏，开启后日志出现 [ohos-fg]，设备/驱动不支持或创建失败时自动回退为不插帧。首版为实验路径，画面质量与稳定性需真机验证'),
  new SettingOption('pipe_prewarm', '性能', '提前预编译管线（预热）', 'on',
    [new Choice('on', '开（推荐）'), new Choice('off', '关')],
    '记录游玩中用到的图形管线，下次启动在加载画面用后台线程提前编译、在标题/游玩时低优先级补编译，配合驱动管线缓存减少进世界时的着色器卡顿与角色隐身。首次开启需先正常游玩一次完成学习；修改后立即生效（预热从下一次启动/回到标题后的加载画面开始）'),
  new SettingOption('pipe_prewarm_max', '性能', '预热/收集管线上限', '18432',
    [new Choice('1536', '1536 条（约 1.1 MB）'), new Choice('6144', '6144 条（约 4.5 MB）'),
     new Choice('12288', '12288 条（约 9.0 MB）'), new Choice('18432', '18432 条（默认，约 13.5 MB）')],
    '「提前预编译管线」最多记录/预热多少条管线到 cache/pipeline-prewarm.bin（每条约 736 字节；越全越能覆盖偏远区域、天气、剧情效果，导出种子也越完整）。收集完整种子建议保持 18432；低内存机型可选 1536~6144。修改后需要重启游戏生效'),

  // 渲染（开关会直接写入 botwrecompandroid.ini）
  new SettingOption('shadows', '渲染', '阴影', 'on',
    [new Choice('on', '开'), new Choice('off', '关')], '关闭可降低 GPU 压力，画面中角色与物体不再投下实时阴影'),
  new SettingOption('bloom', '渲染', '泛光（Bloom）', 'on',
    [new Choice('on', '开'), new Choice('off', '关')], '高亮光源与天空的柔和溢光'),
  new SettingOption('depth_of_field', '渲染', '景深', 'on',
    [new Choice('on', '开'), new Choice('off', '关')], '过场与远处景物的虚化效果'),
  new SettingOption('ambient_occlusion', '渲染', '环境光遮蔽', 'on',
    [new Choice('on', '开'), new Choice('off', '关')], '物体接触处的柔和暗部；关闭可省一部分 GPU'),
  new SettingOption('local_lights', '渲染', '局部光源', 'on',
    [new Choice('on', '开'), new Choice('off', '关')], '火把、神庙机关等动态点光源'),
  new SettingOption('light_shafts', '渲染', '体积光', 'on',
    [new Choice('on', '开'), new Choice('off', '关')], '林间与云层的光束；关闭可降低渲染负担'),
  new SettingOption('scale_filter', '渲染', '画面缩放滤镜', 'bilinear',
    [new Choice('bilinear', '双线性'), new Choice('bicubic', '双三次'), new Choice('fsr1', 'FSR1'),
      new Choice('nearest', '最近邻')],
    '最终画面放大到屏幕时使用的采样滤镜'),
  new SettingOption('shader_int32', '渲染', '整数着色优化', 'on',
    [new Choice('on', '开'), new Choice('off', '关')],
    '着色器 32 位整数路径优化；若遇到花屏或着色异常可关闭排查'),

  // 画质
  new SettingOption('supersample', '画质', '超采样（渲染倍率）', '100',
    [new Choice('100', '100%（关）'), new Choice('125', '125%（SSAA 1.25×）'), new Choice('150', '150%（SSAA 1.5×）'),
      new Choice('200', '200%（SSAA 2×，4K 时为 8K 内部分辨率）')],
    '等价 Savage「Render scale >100%」：在所选渲染分辨率基础上再按线性倍率提高 3D 场景渲染像素，再由输出分辨率/屏幕缩小显示，显著改善边缘与高频细节但成倍增加 GPU 负载。例：4K 基准（3840×2160）+ 150% = 5760×3240 场景；200% = 7680×4320 场景（10:7 扩大视野更高），显存与带宽需求极大。默认灰置，需先在右侧顶栏开启「画质预览」；修改后应用（无需重启）生效（重分配渲染目标会短暂卡顿）'),
  new SettingOption('anisotropy', '画质', '各向异性过滤（Savage 参考）', 'off',
    [new Choice('off', '关（游戏原生）'), new Choice('2', '2x'), new Choice('4', '4x'), new Choice('8', '8x'),
      new Choice('16', '16x')],
    '等价 Savage「Anisotropic filtering」：对带 mipmap 的普通纹理采样器强制启用 2x–16x 各向异性过滤（深度比较/单级纹理与强制最近邻除外），远近地面、道路、建筑贴图更清晰，硬件不支持时自动忽略。默认灰置，需先在右侧顶栏开启「画质预览」；采样器在启动时缓存，修改后需重启游戏'),
  new SettingOption('texture_lod', '画质', '纹理锐度（Savage 参考）', 'default',
    [new Choice('default', '默认（0.0）'), new Choice('sharp', '锐利（-0.5）'),
      new Choice('sharper', '更锐利（-1.0）'), new Choice('ultra', '极致（-1.5）')],
    '等价 Savage「Texture sharpness」：对带 mipmap 的普通纹理采样器施加负 LOD 偏移，采样更高清 mip（默认 0 / 锐利 -0.5 / 更锐利 -1.0 / 极致 -1.5），细节更清楚但可能增加闪烁、摩尔纹与远景噪点；按 Savage 的保护规则，与各向异性 >2x 同时开启时会限制负偏移（4x 最低 -1.0，8x/16x 最低 -0.5）避免斜视角颗粒噪点。默认灰置，需先在右侧顶栏开启「画质预览」；修改后需重启游戏'),
  new SettingOption('upscaler', '画质', '超分辨率', 'sgsr1',
    [new Choice('bilinear', '关（双线性）'), new Choice('fsr1', 'FSR 1'), new Choice('sgsr1', 'SGSR 1'),
      new Choice('harmony', '鸿蒙空域超分（XEngine）')],
    '把渲染画面放大到输出分辨率。鸿蒙空域超分通过 XEngine Kit 在场景合成时放大 3D 场景；设备不支持或创建失败时自动回退 SGSR 1'),
  new SettingOption('antialias', '画质', '抗锯齿', 'smaa',
    [new Choice('smaa', 'SMAA'), new Choice('fxaa', 'FXAA'), new Choice('off', '关')],
    'SMAA 边缘更干净；FXAA 更省；关闭最省但闪烁更明显'),
  new SettingOption('vrs', '画质', '可变着色率（VRS）', 'off',
    [new Choice('off', '关（默认）'), new Choice('2x2', '2×2（仅主场景 G-buffer，需重启）')],
    '仅作用于主场景 G-buffer 的片段着色：2×2 按 1/4 像素率着色（1080p 下等效 540p），可把 GPU 压制约 1–2ms；输出、UI 与后处理不受影响。默认关；修改后需重启游戏。旧 4×4 / 1×2 / 2×1 档位已移除'),
  new SettingOption('raytracing', '画质', '光线追踪（实验 · RTAO + 阴影）', 'off',
    [new Choice('off', '关（默认）'), new Choice('on', '开（实验 RTAO + RT 阴影，需重启游戏）')],
    '默认关。可在右侧顶栏「RayTrace」快捷开关直接切换：关掉会立即停用当前运行的 RT（下一帧生效，性能浮窗同步显示 OFF），重新开启则统一走「应用并重启游戏」以重建 RT 管线与 RT 种子命名空间。开启后运行时在场景 G-buffer 阶段捕获网格并每帧重建 BLAS/TLAS，调用 XEngine 光追 VisibleMask 生成 RTAO 与 RT 阴影，再合成回 3D 场景；设备不支持 Vulkan 光追或 XEG_rt_shadow_ao 时保持关闭；实验性，帧率可能明显下降'),
  new SettingOption('rt_ao_strength', '画质', 'RT AO 强度（需重启游戏）', '50',
    [new Choice('0', '0（关）'), new Choice('30', '30（轻）'), new Choice('50', '50（默认）'),
      new Choice('70', '70（中）'), new Choice('100', '100（重）')],
    '光线追踪开启时 RTAO 在合成阶段的强度，默认 50。全帧聚合几何后遮罩会比早期局部 pass 覆盖更完整，过高会让草地/暗部发闷；建议 30–50。修改后需重启游戏'),
  new SettingOption('rt_shadow_strength', '画质', 'RT 阴影强度（需重启游戏）', '20',
    [new Choice('0', '0（仅 RTAO）'), new Choice('20', '20（默认）'), new Choice('40', '40（中）'),
      new Choice('60', '60（重）'), new Choice('100', '100（很重）')],
    '光线追踪开启时 RT 阴影在合成阶段的强度，默认 20；0 会关闭 XEG 阴影通道只保留 RTAO，便于隔离对照。强度只影响画面混合，不改变射线开销；100 对未收敛噪点很敏感且画面明显偏暗，手机端建议 20。修改后需重启游戏'),
  new SettingOption('rt_reflection_strength', '画质', 'RT 水面反射（实验 · 需重启游戏）', '0',
    [new Choice('0', '0（关，默认）'), new Choice('40', '40（低）'), new Choice('60', '60（中）'), new Choice('80', '80（高）')],
    '实验性原型：按 G-buffer 材质 ID（默认 22=水体）标记水面像素，1/4 内部分辨率生成反射射线并调用 XEngine RTReflection，再把命中点投回当前场景颜色做屏幕空间解析与混合。默认关闭；需要 Vulkan 光追 + XEG_rt_reflection，且材质目标探测失败时会自动跳过。修改后需重启游戏'),
  new NumberOption('rt_wetness', '画质', '雨天湿地面反射强度（需重启游戏）', '35', 0, 100,
    '与 RT 水面反射配合：下方列出的湿地面材质 ID 按此比例混合反射（水面材质始终 100%）。雨天湿地面/积水材质 ID 尚未在真机日志中确认，默认全为 -1 = 不启用，避免误反射草地与岩面；填入候选 ID 后重启游戏测试，日志会显示 wet_ids 数量与 wetness 比例',
    V_ALL, 100, '%'),
  new NumberOption('rt_wet_mat1', '画质', '湿地面材质 ID #1（-1=关，需重启游戏）', '-1', -1, 255,
    '填入 G-buffer 材质 ID（0–255）作为雨天湿地面/积水反射候选；-1 关闭。与下面两个 ID 去重后一起写入 rt_wet_materials（逗号分隔）', V_ALL, 255, ''),
  new NumberOption('rt_wet_mat2', '画质', '湿地面材质 ID #2（-1=关，需重启游戏）', '-1', -1, 255,
    '第二个湿地面材质 ID 候选；-1 关闭', V_ALL, 255, ''),
  new NumberOption('rt_wet_mat3', '画质', '湿地面材质 ID #3（-1=关，需重启游戏）', '-1', -1, 255,
    '第三个湿地面材质 ID 候选；-1 关闭。确认材质前建议一次只开一个 ID 并观察画面与日志', V_ALL, 255, ''),
  new SettingOption('sharpness', '画质', '锐化', '20',
    [new Choice('0', '0'), new Choice('20', '20'), new Choice('40', '40'), new Choice('60', '60'),
      new Choice('80', '80'), new Choice('100', '100')],
    '超分后的锐化强度（FSR 1 RCAS / 鸿蒙空域超分有效，0–100 映射 0.0–1.0）'),

  // 画面
  new SettingOption('aspect', '画面', '画面比例', 'original',
    [new Choice('original', '16:9 原始（保留黑边）'), new Choice('expand', '扩大视野（无黑边）')],
    '扩大视野：先按不扩大时的 16:9 基准尺寸渲染画面，再按黑边方向扩展视野——左右黑边（屏幕比 16:9 宽）扩展水平 FOV，上下黑边（屏幕比 16:9 窄）扩展垂直 FOV，不拉伸、不裁切，消除黑边，需重启游戏'),
  new SettingOption('movie_decoder', '画面', '过场视频解码', 'auto',
    [new Choice('auto', '系统解码器（硬件优先）'), new Choice('libvpx', '内置 libvpx 软件解码')],
    '默认开启硬件解码器：硬件 VP9 不可用时自动回退到鸿蒙系统软件 VP9，再回退内置 libvpx；对应启动页「使用硬件解码器」开关'),
  new SettingOption('cutscenes_60', '画面', '过场 60 帧', 'off',
    [new Choice('off', '关'), new Choice('on', '开')],
    '解除过场动画的 30 帧限制（阶段二高帧率联动，先占位）'),
  new SettingOption('hdr', '画面', 'HDR 输出', 'off',
    [new Choice('off', '关（SDR）'), new Choice('hdr10', 'HDR10（BT.2020 + PQ）'),
      new Choice('vivid', 'HDR Vivid（鸿蒙原生）')],
    '接入 10-bit 输出交换链 + BT.2020/PQ 转换，并提交 HDR10 静态元数据或 HDR Vivid 元数据；设备/驱动不支持时自动回退 SDR。改动需重启游戏；亮度曲线（自然 / 鲜明 / 标准参考 / 自定义）在「HDR 亮度调校」中设置并可即时应用。是否真正生效会显示在性能浮窗与日志中'),
  new NumberOption('hdr_white', '画面', 'HDR 参考白亮度', '203', 100, 600,
    '把 SDR 的白色映射到 HDR 输出的绝对亮度（nit）：数值越高整体画面越亮。默认 203 nit（BT.2408 参考白）。应用“无需重启”后即时生效（逐帧送入 HDR 曲线，并重发静态元数据）；可在画面页底部「HDR 亮度调校」中直观调节',
    V_ALL, 600, ' nit'),
  new NumberOption('hdr_peak', '画面', 'HDR 峰值亮度', '1000', 100, 10000,
    'HDR 元数据与画面峰值上限（nit），默认 1000，范围 100–10000（PQ 理论上限 10000）。鸿蒙手机 10% 小窗口峰值可达 8000 nit，可在「HDR 亮度调校」里选 8000 预设或按检测值/屏幕规格手动设置。实际内容高光 = min(峰值上限, 参考白 × 高光扩展)，默认自然曲线约 467 nit；要真正用上高峰值需同时提高“高光扩展上限”。应用“无需重启”后即时生效（重发 maxLuminance / MaxCLL 静态元数据）',
    V_ALL, 10000, ' nit'),
  new NumberOption('color_saturation', '画面', '色彩饱和度', '1.00', 0.50, 1.50,
    '横条调节整幅画面的饱和度（运行时支持 0.50–1.50，默认 1.00）'),
  new NumberOption('color_contrast', '画面', '对比度', '1.00', 0.80, 1.30,
    '横条调节整幅画面的对比度（运行时支持 0.80–1.30，默认 1.00）'),
  new NumberOption('color_brightness', '画面', '亮度', '1.00', 0.80, 1.20,
    '横条调节整幅画面的亮度（运行时支持 0.80–1.20，默认 1.00）'),
  new SettingOption('lut', '画面', '3D LUT 调色', 'off',
    [new Choice('off', '关'), new Choice('on', '开（读取 lut.cube）')],
    '开启后运行时在最终后处理里加载 files/lut.cube（标准 Adobe .cube 3D LUT，建议 17/33/65 网格）并调色；可先点下方「导入 .cube LUT」选择文件。修改后点“应用（无需重启）”即时生效'),
  new NumberOption('lut_strength', '画面', '3D LUT 混合强度', '1.00', 0.00, 1.00,
    '0.00 = 原图（不混合），0.50 = 原图与 LUT 各半，1.00 = 完全使用 LUT；只有 3D LUT 开启时生效，即时生效'),

  // 操作
  new SettingOption('touch_mode', '操作', '始终显示虚拟手柄', 'off',
    [new Choice('off', '关（连实体手柄时自动隐藏）'), new Choice('on', '开（始终显示）')],
    '开：即使连接了实体手柄也始终显示屏幕虚拟手柄；关（默认）：连接实体手柄时自动隐藏，断开后恢复'),
  new SettingOption('touch_layout', '操作', '触屏按键布局', 'custom',
    [new Choice('custom', '游戏定制'), new Choice('standard', '标准手柄')],
    '游戏定制：按《旷野之息》动作标注；标准手柄：Switch 原样的 A/B/X/Y、十字键、肩键与 +/−'),
  new SettingOption('pad_layout', '操作', '虚拟手柄布局', 'auto',
    [new Choice('auto', '按屏幕自适应（默认位置）'), new Choice('custom', '自定义位置（游戏内拖动）')],
    '自定义位置：在游戏菜单点「按键位置」进入拖动编辑，逐键拖动虚拟按键并点「完成」保存（仅保存按键位置，方向键与摇杆默认位置仍可用「恢复默认」还原）；修改即时生效'),
  new SettingOption('pad_size', '操作', '虚拟按键大小', '100',
    [new Choice('80', '80%'), new Choice('90', '90%'), new Choice('100', '100%'), new Choice('110', '110%'),
      new Choice('120', '120%'), new Choice('130', '130%')],
    '按比例缩放屏幕虚拟手柄的圆形按键、方向键与左右摇杆（默认 100%）；修改后点“应用（无需重启）”立即生效'),
  new SettingOption('look_mode', '操作', '视角操作', 'swipe',
    [new Choice('swipe', '划屏视角'), new Choice('dualstick', '双摇杆（右摇杆视角）')],
    '划屏视角：右侧空白区域拖动跟随手指；双摇杆：屏幕右下出现视角摇杆'),
  new SettingOption('face_buttons', '操作', '手柄按键布局', 'label',
    [new Choice('label', '按标签（任天堂）'), new Choice('position', '按位置（Xbox）')],
    '按标签：手柄上印着 A 的键就是游戏里的 A；按位置：适合 Xbox 布局手柄'),
  new SettingOption('look_speed', '操作', '划屏视角速度', '1.2',
    [new Choice('0.8', '慢'), new Choice('1.2', '中'), new Choice('1.8', '快'), new Choice('2.6', '很快')],
    '划屏视角的灵敏度（写入 BOTW_LOOK_SPEED）'),
  new SettingOption('rumble', '操作', '震动', '60',
    [new Choice('0', '关'), new Choice('30', '弱'), new Choice('60', '中'), new Choice('100', '强')],
    '游戏震动强度（运行时 vibration）'),
  new SettingOption('vibration_phone', '操作', '手机震动', 'on',
    [new Choice('on', '开'), new Choice('off', '关')],
    '没有外接马达时使用手机振动马达；关闭可省电'),
  new SettingOption('gyro', '操作', '体感瞄准', 'off',
    [new Choice('on', '开'), new Choice('off', '关')],
    '使用设备陀螺仪辅助瞄准（阶段二完善，先保存偏好）'),
  new SettingOption('stick_deadzone', '操作', '摇杆死区', '0.12',
    [new Choice('0.08', '小'), new Choice('0.12', '标准'), new Choice('0.16', '大'), new Choice('0.24', '很大')],
    '物理手柄与屏幕摇杆的径向死区'),
  new SettingOption('volume', '操作', '音量', '0.85',
    [new Choice('0.50', '50%'), new Choice('0.70', '70%'), new Choice('0.85', '85%'), new Choice('1.00', '100%')],
    '游戏主音量'),
  new SettingOption('language', '操作', '游戏语言', 'auto',
    [new Choice('auto', '跟随系统'), new Choice('zh-Hans', '简体中文'), new Choice('zh-Hant', '繁體中文'),
      new Choice('en-US', 'English'), new Choice('ja', '日本語')],
    '过场字幕与游戏内文本语言'),
  new SettingOption('cheats', '操作', '开启作弊', 'off',
    [new Choice('off', '关'), new Choice('on', '开')],
    '开启后「操作」后面会多出「作弊」卡片页，并在游戏内下拉菜单第三排中间、视角操作后出现「作弊器」快捷按钮；关闭则隐藏。具体作弊项阶段三实现，当前先留白'),

  // 诊断
  new SettingOption('show_fps', '诊断', '性能浮窗', 'off',
    [new Choice('off', '关'), new Choice('on', '开')],
    '在游戏画面顶部显示运行时性能信息（帧率、帧时间、曲线、温度与 HDR 状态，横向置顶）；修改后点“应用（无需重启）”立即生效'),
  new SettingOption('overlay', '诊断', '浮窗模式', 'full',
    [new Choice('full', '完全'), new Choice('compact', '简洁')],
    '性能浮窗的显示模式：完全 = 横向置顶仪表条（帧率 + 迷你曲线 + 系统状态 + HDR）；简洁 = 顶部单行（帧率 / 帧时间 / 内存 / 温度 / HDR）；修改后立即生效'),
  new SettingOption('overlay_auto_transparent', '诊断', '浮窗自动透明', 'on',
    [new Choice('on', '开（平时 70% 透明）'), new Choice('off', '关（保持原不透明度）')],
    '开启后性能浮窗平时为 70% 透明度（约 30% 不透明度），轻点浮窗立即变为完全不透明，约 4 秒后自动恢复透明；关闭则保持原有固定不透明度。修改后立即生效'),
  new SettingOption('debug_mode', '诊断', '调试模式', 'on',
    [new Choice('on', '开'), new Choice('off', '关')],
    'Debug 模式：保留探针、输入与性能诊断日志；Release 模式：精简日志与诊断开销。开源版本默认开放，可随时在启动页关闭'),
  new SettingOption('diag_log', '诊断', '诊断日志', 'off',
    [new Choice('off', '关'), new Choice('light', '轻量'), new Choice('full', '完整')],
    '轻量：仅记录关键计数；完整：记录帧耗时与卡顿现场。诊断包统一存放在 files/diagnostics/'),
  new SettingOption('diag_keep', '诊断', '日志大小上限', '64',
    [new Choice('16', '16 MB'), new Choice('64', '64 MB'), new Choice('256', '256 MB')],
    '滚动日志大小上限，超出后从头覆盖'),
  new SettingOption('diag_package', '诊断', '诊断包内容', 'with_save',
    [new Choice('with_save', '日志 + 存档（诊断包含存档）')],
    '一键导出诊断包时会包含 files/save 下的全部存档，界面与导出提示都会明确告知「诊断包含存档」'),
  new SettingOption('perf_profile', '诊断', '性能分段统计', 'off',
    [new Choice('off', '关'), new Choice('on', '开（[vk] 行追加分段耗时）')],
    '诊断性能优化用：开启后 [vk] 2 秒统计行追加 gpu / cpu exec / draw(pre/key/dyn/sets/tex/vtx) / submit 分段耗时，并记录 >50ms 帧的 [hitch] 现场（LARECOMP_VK_PROF=1）；日志量适中，下次启动游戏生效'),
  new SettingOption('perf_pace', '诊断', '逐帧帧调度日志', 'off',
    [new Choice('off', '关'), new Choice('on', '开（每帧一行 [pace]）')],
    '诊断性能优化用：每帧输出 [pace] 行（period / blocked / busy / exec / tex / interval / slow / game / render / gpu），用于拆分 vsync 阻塞、游戏线程与渲染线程；日志量很大，测完请关闭；下次启动游戏生效'),
];

// Options that cannot be changed in a running game: they are read once while the runtime/game initializes.
// Every other option is applied immediately by SettingsPanel's "应用（无需重启）" (ArkTS-only controls update the
// game page state; runtime options go through botw.hotApplySettings -> hotapply.c).
const RESTART_KEYS: Set<string> = new Set<string>([
  'console_mode',       // LARECOMP_HANDHELD read/cached by services/am.c at boot
  'aspect',             // the layout camera takes its aspect once at boot (widescreen.c g_boot_aspect); restart required
  'core_turns',         // thread locks set during core init
  'cpu_affinity',       // affinity/QoS profile is applied when host threads start; restart required
  'frame_gen',          // HarmonyOS frame generation pipeline is attached at startup (stage two)
  'vrs',                // VK_KHR_fragment_shading_rate enable + static rate read once at device/pass creation; restart required
  'shader_int32',       // shader translation flag; pipelines already compiled with the old value
  'anisotropy',         // Vulkan samplers are created lazily and cached; the override applies to samplers made after a restart
  'texture_lod',        // sampler mipLodBias is baked into the cached VkSampler at creation; restart required
  'pipe_prewarm_max',   // prewarm list capacity is chosen when the list is loaded at startup
  'hdr',                // 10-bit swapchain/color-space/device extensions are created at startup; only the mode switch needs a restart
  // hdr_white / hdr_peak / hdr_curve / hdr_gamma / hdr_highlight are live-applied: the present shader reads
  // white_nits every frame and ohos_hdr_poll_live_metadata() re-sends the static metadata on the render thread.
  'raytracing',         // on needs a restart (RT pipeline/seed namespace); off is live-disabled by hotapply.c -> ohos_rt_set_requested(false)
  'rt_ao_strength',     // RT VisibleMask create/composite config is read once at startup; restart required
  'rt_shadow_strength', // RT VisibleMask create/composite config is read once at startup; restart required
  'rt_reflection_strength', // RT RTReflection compute pipelines/config read once at startup; restart required
  'rt_wetness',             // wet-ground reflection blend scale read once at startup; restart required
  'rt_wet_mat1', 'rt_wet_mat2', 'rt_wet_mat3', // wet-ground material IDs -> rt_wet_materials; restart required
  'movie_decoder',      // movie decoder env/launcher setting read when the movie path initializes
    'face_buttons',       // physical controller mapping cached by ohos_pad.c
  'look_speed',         // swipe camera speed cached by ohos_pad.c
  'language',           // game text language served at boot
  'debug_mode',         // runtime log_file / probe switches bind at startup
  'diag_log',
  'diag_keep',
  'perf_profile',       // LARECOMP_VK_PROF read once in vk_exec_init (before the XComponent loads libmain)
  'perf_pace',          // LARECOMP_LOG_PACE read once in vk_exec_init
]);

export function settingNeedsRestart(key: string): boolean {
  return RESTART_KEYS.has(key);
}

// 「画质预览」is a one-click "all features" showcase mode in the top bar (not a normal option card). Before enabling
// it snapshots the user's own values for every key it overwrites into settings.json so leaving the mode restores
// their previous profile exactly; without a snapshot it falls back to the old safe profile.
const QP_BACKUP_KEY: string = '_qp_backup';
const QP_BACKUP_KEYS: string[] = [
  'resolution', 'dynamic_res', 'output', 'supersample', 'anisotropy', 'texture_lod', 'antialias', 'vrs',
  'shadows', 'bloom', 'depth_of_field', 'ambient_occlusion', 'local_lights', 'light_shafts',
  'sharpness', 'upscaler', 'raytracing', 'frame_gen', 'hdr',
];

export class Preset {
  name: string;
  caption: string;
  keys: string[];
  values: string[];
  constructor(name: string, caption: string, keys: string[], values: string[]) {
    this.name = name; this.caption = caption; this.keys = keys; this.values = values;
  }
}

const PRESET_KEYS: string[] = ['frame_rate', 'resolution', 'dynamic_res', 'output', 'upscaler', 'antialias', 'shadows', 'aspect'];
export const PRESETS: Preset[] = [
  new Preset('流畅', '30 fps · 720p 渲染 · SGSR 1 · FXAA · 全屏自动输出', PRESET_KEYS,
    ['30', '720', 'off', 'auto', 'sgsr1', 'fxaa', 'off', 'original']),
  new Preset('均衡', '30 fps · 900p 固定 · SGSR 1 · SMAA · 全屏自动输出', PRESET_KEYS,
    ['30', '900', 'off', 'auto', 'sgsr1', 'smaa', 'on', 'original']),
  new Preset('画质', '30 fps · 2K（1440p）渲染 · FSR 1 · SMAA · 全屏自动输出', PRESET_KEYS,
    ['30', '1440', 'off', 'auto', 'fsr1', 'smaa', 'on', 'original']),
  new Preset('高帧率', '120 fps 目标 · 动态最高 2K（1440p）渲染 · SGSR 1 · 全屏自动输出', PRESET_KEYS,
    ['120', '1440', 'on', 'auto', 'sgsr1', 'fxaa', 'off', 'original']),
];

export class BotwSettings {
  values: Map<string, string> = new Map<string, string>();

  static dir(filesDir: string): string { return filesDir; }

  static load(filesDir: string): BotwSettings {
    const s = new BotwSettings();
    for (const o of OPTIONS) s.values.set(o.key, o.fallback);
    s.values.set('quality_preview', 'off');
    s.values.set('output_scaling', 'gpu');   // gpu (present pass) / display (swapchain smaller, OS compositor scales)
    s.values.set('driver_env', '');          // optional runtime LARECOMP_* overrides for A/B diagnostics
    s.values.set('direct_start', 'auto');   // auto: unchecked on first launch / debug mode, checked from second launch
    s.values.set('launch_count', '0');
    s.values.set('pad_layout_custom', '');  // mask:x:y;... positions saved by the in-game pad layout editor
    // HDR SDR->HDR brightness curve (live-applied through hotapply.c; hdr_curve=reference keeps the old linear mapping).
    s.values.set('hdr_curve', 'natural');
    s.values.set('hdr_gamma', '1.10');
    s.values.set('hdr_highlight', '2.30');
    try {
      const path = BotwSettings.dir(filesDir) + '/settings.json';
      if (fs.accessSync(path)) {
        const stored = JSON.parse(fs.readTextSync(path)) as Record<string, string>;
        for (const o of OPTIONS) {
          const v = stored[o.key];
          if (typeof v !== 'string') continue;
          if (o.numeric) {
            if (v.trim().length > 0 && !isNaN(Number(v))) s.values.set(o.key, numberValue(o, v));
            continue;
          }
          if (o.choices.some((c: Choice) => c.value === v)) s.values.set(o.key, v);
        }
        // Migration: the earlier default turned on the experimental core-turn locks, which made save loading
        // take minutes. Force it off once for existing installs; users can still opt in from settings.
        if (stored['core_turns_migrated'] !== '1') s.values.set('core_turns', 'off');
        // Migration: the earlier default cap (1536) was for warming only; raise existing installs once so seed
        // collection is not silently capped at 1536. The player can still pick a smaller cap in settings.
        if (stored['pipe_seed_migrated'] !== '1') s.values.set('pipe_prewarm_max', '18432');
        const direct = stored['direct_start'];
        if (direct === 'auto' || direct === 'on' || direct === 'off') s.values.set('direct_start', direct);
        const qp = stored['quality_preview'];
        if (qp === 'on' || qp === 'off') s.values.set('quality_preview', qp);
        const osc = stored['output_scaling'];
        if (osc === 'display' || osc === 'gpu') s.values.set('output_scaling', osc);
        const de = stored['driver_env'];
        if (typeof de === 'string' && de.length <= 512) s.values.set('driver_env', de);
        const qpBackup = stored[QP_BACKUP_KEY];
        if (typeof qpBackup === 'string' && qpBackup.length > 0 && qpBackup.length <= 4096) {
          s.values.set(QP_BACKUP_KEY, qpBackup);
        }
        const hdrCurve = stored['hdr_curve'];
        if (hdrCurve === 'natural' || hdrCurve === 'vivid' || hdrCurve === 'reference' || hdrCurve === 'custom') {
          s.values.set('hdr_curve', hdrCurve);
        }
        const hdrGamma = Number(stored['hdr_gamma']);
        if (typeof stored['hdr_gamma'] === 'string' && stored['hdr_gamma'].trim().length > 0 && !isNaN(hdrGamma)) {
          s.values.set('hdr_gamma', Math.min(1.30, Math.max(0.85, hdrGamma)).toFixed(2));
        }
        const hdrHighlight = Number(stored['hdr_highlight']);
        if (typeof stored['hdr_highlight'] === 'string' && stored['hdr_highlight'].trim().length > 0 && !isNaN(hdrHighlight)) {
          s.values.set('hdr_highlight', Math.min(40.00, Math.max(1.00, hdrHighlight)).toFixed(2));
        }
        const padCustom = stored['pad_layout_custom'];
        if (typeof padCustom === 'string' && padCustom.length <= 4096) s.values.set('pad_layout_custom', padCustom);
        // Migration: the old "铺满屏幕（宽屏）" value unlocked is now "扩大视野" (expand); runtime accepts both.
        if (stored['aspect'] === 'unlocked' || stored['aspect'] === 'expand') s.values.set('aspect', 'expand');
        const launches = stored['launch_count'];
        if (typeof launches === 'string' && launches.trim().length > 0 && !isNaN(Number(launches)) && Number(launches) >= 0) {
          s.values.set('launch_count', String(Math.floor(Number(launches))));
        }
      }
    } catch (e) {
      // unreadable settings: keep the defaults
    }
    s.values.set('core_turns_migrated', '1');
    s.values.set('pipe_seed_migrated', '1');
    // Safety: 4K / supersampling / texture enhancements are only valid while 画质预览 is on.
    if (s.get('quality_preview') !== 'on') s.disableQualityPreview();
    // Phones only expose全屏(auto) / 1/2 本机(half) / 4K画质预览(2160); migrate old fixed output scales to auto.
    s.normalizePhoneOutput();
    return s;
  }

  private normalizePhoneOutput(): void {
    if (isPhoneDevice() && !phoneOutputAllowed(this.get('output'))) this.values.set('output', 'auto');
  }

  get(key: string): string { return this.values.get(key) ?? ''; }

  set(key: string, value: string): void { this.values.set(key, value); }

  qualityPreviewOn(): boolean { return this.get('quality_preview') === 'on'; }

  private savePreviewBackup(): void {
    const obj: Record<string, string> = {};
    for (const k of QP_BACKUP_KEYS) obj[k] = this.get(k);
    this.values.set(QP_BACKUP_KEY, JSON.stringify(obj));
  }

  private restorePreviewBackup(): boolean {
    const raw = this.get(QP_BACKUP_KEY);
    if (raw.length === 0 || raw.length > 4096) return false;
    try {
      const obj = JSON.parse(raw) as Record<string, string>;
      for (const k of QP_BACKUP_KEYS) {
        const v = obj[k];
        if (typeof v !== 'string') continue;
        const o = OPTIONS.find((x: SettingOption) => x.key === k);
        if (o === undefined) continue;
        if (o.numeric) {
          if (v.trim().length > 0 && !isNaN(Number(v))) this.values.set(k, numberValue(o, v));
        } else if (o.choices.some((c: Choice) => c.value === v)) {
          this.values.set(k, v);
        }
      }
      this.values.delete(QP_BACKUP_KEY);
      this.normalizePhoneOutput();
      return true;
    } catch (e) {
      this.values.delete(QP_BACKUP_KEY);
      return false;
    }
  }

  // 「画质预览」top-bar showcase mode: turns on every quality capability at once (4K render + 4K output, 200%
  // supersampling, 16x anisotropy, ultra texture sharpness, SMAA, every post effect, sharpening 100, HarmonyOS
  // XEngine upscaling, Vulkan ray tracing, HMS frame generation and HDR Vivid) and turns dynamic resolution off.
  // Unsupported capabilities are still clamped by clampToDeviceCaps()/runtime; restart-only ones are listed in-game.
  enableQualityPreview(): void {
    if (this.get('quality_preview') !== 'on') this.savePreviewBackup();
    this.values.set('quality_preview', 'on');
    this.values.set('resolution', '2160');
    this.values.set('dynamic_res', 'off');
    this.values.set('output', '2160');
    this.values.set('supersample', '200');
    this.values.set('anisotropy', '16');
    this.values.set('texture_lod', 'ultra');
    this.values.set('antialias', 'smaa');
    this.values.set('shadows', 'on');
    this.values.set('bloom', 'on');
    this.values.set('depth_of_field', 'on');
    this.values.set('ambient_occlusion', 'on');
    this.values.set('local_lights', 'on');
    this.values.set('light_shafts', 'on');
    this.values.set('sharpness', '100');
    this.values.set('upscaler', 'harmony');
    this.values.set('raytracing', 'on');
    this.values.set('frame_gen', 'on');
    this.values.set('hdr', 'vivid');
  }

  // Sanitizer used on load/save when preview is off: preview-gated options can never stay above the safe profile.
  sanitizeQualityPreview(): void {
    this.values.set('quality_preview', 'off');
    if (this.get('resolution') === '2160') this.values.set('resolution', '1440');
    if (this.get('output') === '2160') this.values.set('output', 'auto');
    if (this.get('supersample') !== '100') this.values.set('supersample', '100');
    this.values.set('anisotropy', 'off');
    this.values.set('texture_lod', 'default');
    this.normalizePhoneOutput();
  }

  // Leaving preview restores the snapshot taken on entry (or clamps to the safe profile for legacy configs without a
  // snapshot), then always runs the gated-field sanitizer as a final guard.
  disableQualityPreview(): void {
    this.restorePreviewBackup();
    this.values.set('quality_preview', 'off');
    this.sanitizeQualityPreview();
  }

  applyPreset(p: Preset): void {
    if (this.get('quality_preview') === 'on') this.disableQualityPreview();
    for (let i = 0; i < p.keys.length; i++) this.values.set(p.keys[i], p.values[i]);
  }

  matchingPreset(gameVersion: string): string {
    if (this.get('quality_preview') === 'on') return '';
    for (const p of PRESETS) {
      let all = true;
      for (let i = 0; i < p.keys.length && all; i++) {
        const o = OPTIONS.find((x: SettingOption) => x.key === p.keys[i]);
        if (o !== undefined && o.shownFor(gameVersion) && this.get(p.keys[i]) !== p.values[i]) all = false;
      }
      if (all) return p.name;
    }
    return '';
  }

  private yn(key: string): string { return this.get(key) === 'on' ? '1' : '0'; }

  // BOTWRecompAndroid's settings file (botwrecompandroid.ini). touch_controls is forced to 0: the ArkTS PhoneControls
  // (old nx2harmony on-screen pad) own all touch input and feed the runtime through ohos_pad.c.
  runtimeIni(): string[] {
    const up = this.get('upscaler');
    // output_scale.c (overlay) reads render_max_height / resolution_dynamic / output_height from the launcher ini.
    // Keep the upstream runtime keys in their own supported vocabulary so other consumers stay happy.
    const out = this.get('output');
    // Auto stays upstream Auto: the OHOS output_scale path and display-scaled swapchain both follow the launcher's
    // render_max_height ("跟随渲染最高分辨率", 720p/900p/1080p/2K/4K preview). 1440/2160/half are sized by the same path.
    const outRuntime = out === 'auto' || out === '1440' || out === '2160' || out === 'half' ? 'auto' : out;
    return [
      'frame_rate = ' + this.get('frame_rate'),
      // Debug mode turns on the runtime file log (botwrecomp.log at the data root); release keeps logging off.
      'log_file = ' + this.yn('debug_mode'),
      'resolution = 1',
      'output = ' + outRuntime,
      'output_scaling = ' + (this.get('output_scaling') === 'display' ? 'display' : 'gpu'),
      'driver_env = ' + this.get('driver_env'),
      'upscaler = ' + up,
      'sharpness = ' + (Number(this.get('sharpness')) / 100).toFixed(2),
      'antialias = ' + this.get('antialias'),
      'scaling_filter = ' + this.get('scale_filter'),
      'shadows = ' + this.yn('shadows'),
      'bloom = ' + this.yn('bloom'),
      'depth_of_field = ' + this.yn('depth_of_field'),
      'ambient_occlusion = ' + this.yn('ambient_occlusion'),
      'local_lights = ' + this.yn('local_lights'),
      'light_shafts = ' + this.yn('light_shafts'),
      'quality_preview = ' + this.yn('quality_preview'),
      'anisotropy = ' + this.get('anisotropy'),
      'texture_lod = ' + this.get('texture_lod'),
      'shader_int32 = ' + this.yn('shader_int32'),
      'core_turns = ' + this.yn('core_turns'),
      'aspect = ' + this.get('aspect'),
      'cutscenes_60 = ' + this.yn('cutscenes_60'),
      'lut = ' + this.yn('lut'),
      'lut_strength = ' + this.get('lut_strength'),
      'show_fps = ' + this.yn('show_fps'),
      'overlay = ' + this.get('overlay'),
      'overlay_auto_transparent = ' + this.yn('overlay_auto_transparent'),
      'frame_generation = ' + this.yn('frame_gen'),
      'frame_generation_mult = 2',
      'pipe_prewarm = ' + this.yn('pipe_prewarm'),
      'pipe_prewarm_max = ' + this.get('pipe_prewarm_max'),
      'color_saturation = ' + this.get('color_saturation'),
      'color_contrast = ' + this.get('color_contrast'),
      'color_brightness = ' + this.get('color_brightness'),
      'language = ' + this.get('language'),
      'vibration = ' + this.get('rumble'),
      'vibration_phone = ' + this.yn('vibration_phone'),
      'motion = ' + this.yn('gyro'),
      'stick_deadzone = ' + this.get('stick_deadzone'),
      'volume = ' + this.get('volume'),
      'movie_audio = 1',
      'touch_controls = 0',
    ];
  }

  // OHOS launcher preferences (botwrecomp_launcher.ini), read by the movie decoder, ohos_pad.c and the game page.
  private wetMaterialList(): string {
    const keys: string[] = ['rt_wet_mat1', 'rt_wet_mat2', 'rt_wet_mat3'];
    const ids: string[] = [];
    for (let i = 0; i < keys.length; i++) {
      const n = Math.round(Number(this.get(keys[i])));
      if (isNaN(n) || n < 0 || n > 255) continue;
      const s = String(n);
      if (ids.indexOf(s) < 0) ids.push(s);
    }
    return ids.join(',');
  }

  launcherIni(): string[] {
    const res = this.get('resolution');
    const out = this.get('output');
    return [
      'debug_mode = ' + this.yn('debug_mode'),
      'frame_rate = ' + this.get('frame_rate'),
      'console_mode = ' + this.get('console_mode'),
      'hardware_decoder = ' + (this.get('movie_decoder') === 'libvpx' ? '0' : '1'),
      'face_buttons = ' + this.get('face_buttons'),
      'look_speed = ' + this.get('look_speed'),
      'touch_mode = ' + this.get('touch_mode'),
      'hdr = ' + this.get('hdr'),
      'hdr_white = ' + this.get('hdr_white'),
      'hdr_peak = ' + this.get('hdr_peak'),
      'hdr_curve = ' + this.get('hdr_curve'),
      'hdr_gamma = ' + this.get('hdr_gamma'),
      'hdr_highlight = ' + this.get('hdr_highlight'),
      'display_hdr_mask = ' + String(gDisplayHdrMask),
      'display_hdr_nits = ' + String(gDisplayHdrNits),
      'render_max_height = ' + (res === 'half' ? '-1' : res),
      'resolution_dynamic = ' + this.yn('dynamic_res'),
      'output_height = ' + (out === 'auto' ? '0' : out === 'half' ? '-1' : out),
      'quality_preview = ' + this.yn('quality_preview'),
      'vrs = ' + this.get('vrs'),
      'supersample = ' + this.get('supersample'),
      'touch_layout = ' + this.get('touch_layout'),
      'look_mode = ' + this.get('look_mode'),
      'diag_log = ' + this.get('diag_log'),
      'diag_keep_mb = ' + this.get('diag_keep'),
      'diag_package = ' + this.get('diag_package'),
      'raytracing = ' + this.yn('raytracing'),
      'rt_ao_strength = ' + this.get('rt_ao_strength'),
      'rt_shadow_strength = ' + this.get('rt_shadow_strength'),
      'rt_reflection_strength = ' + this.get('rt_reflection_strength'),
      'rt_wetness = ' + this.get('rt_wetness'),
      'rt_wet_materials = ' + this.wetMaterialList(),
      'cpu_affinity = ' + this.get('cpu_affinity'),
      'game_version = 1.9.0',
    ];
  }

  static saveIfNoEnv(filesDir: string, screenWidth: number, screenHeight: number): boolean {
    return BotwSettings.saveIfAbsent(filesDir, screenWidth, screenHeight);
  }

  static saveIfAbsent(filesDir: string, screenWidth: number, screenHeight: number): boolean {
    if (fs.accessSync(BotwSettings.dir(filesDir) + '/settings.json')) return false;
    BotwSettings.load(filesDir).save(filesDir, screenWidth, screenHeight);
    return true;
  }

  // Cross-device / stale-config clamp: unsupported features are forced to their documented fallback before writing.
  // When the probe file is absent (first launch before any in-game probe) only the always-available display HDR
  // capability is enforced; runtime options stay as chosen and the runtime itself also force-falls-back.
  private clampToDeviceCaps(dir: string): string {
    const msgs: string[] = [];
    if (this.get('vrs') !== 'off' && this.get('vrs') !== '2x2') this.set('vrs', 'off');
    if (this.get('quality_preview') !== 'on') {
      const hadHigh = this.get('resolution') === '2160' || this.get('output') === '2160' ||
        this.get('supersample') !== '100' || this.get('anisotropy') !== 'off' || this.get('texture_lod') !== 'default';
      this.disableQualityPreview();
      if (hadHigh) msgs.push('画质预览未开启 → 4K 渲染/输出、超采样与纹理增强已回退为安全档');
    }
    if (gDisplayHdrKnown) {
      const mask = gDisplayHdrMask;
      let h = this.get('hdr');
      if (h === 'vivid' && (mask & 2) === 0) h = (mask & 1) !== 0 ? 'hdr10' : 'off';
      if (h === 'hdr10' && (mask & 1) === 0) h = 'off';
      if (h !== this.get('hdr')) {
        this.set('hdr', h);
        msgs.push('HDR 已回退为 ' + h + '（本机屏幕 HDR 格式不支持所选模式）');
      }
    }
    const xeg = loadXegStats(dir);
    if (xeg.present) {
      if (this.get('upscaler') === 'harmony' && !xegSpatialReady(xeg)) {
        this.set('upscaler', 'sgsr1');
        msgs.push('鸿蒙空域超分不可用 → 已回退 SGSR 1');
      }
      if (this.get('frame_gen') === 'on' && !xegFrameGenReady(xeg)) {
        this.set('frame_gen', 'off');
        msgs.push('HMS 超级插帧不可用 → 已关闭');
      }
      if (this.get('raytracing') === 'on' && !xegRayTracingReady(xeg)) {
        this.set('raytracing', 'off');
        msgs.push('硬件 Vulkan 光追不可用 → 已关闭');
      }
    }
    this.normalizePhoneOutput();
    return msgs.join('；');
  }

  save(filesDir: string, _screenWidth: number, _screenHeight: number = 0): void {
    const dir = BotwSettings.dir(filesDir);
    if (!fs.accessSync(dir)) fs.mkdirSync(dir);
    gCapClampNotice = this.clampToDeviceCaps(dir);
    const obj: Record<string, string> = {};
    this.values.forEach((v: string, k: string) => { obj[k] = v; });
    BotwSettings.writeText(dir + '/settings.json', JSON.stringify(obj, null, 1) + '\n');
    BotwSettings.writeText(dir + '/botwrecompandroid.ini', this.runtimeIni().join('\n') + '\n');
    BotwSettings.writeText(dir + '/botwrecomp_launcher.ini', this.launcherIni().join('\n') + '\n');
  }

  private static writeText(path: string, text: string): void {
    const f = fs.openSync(path, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
    fs.writeSync(f.fd, text);
    fs.closeSync(f);
  }
}