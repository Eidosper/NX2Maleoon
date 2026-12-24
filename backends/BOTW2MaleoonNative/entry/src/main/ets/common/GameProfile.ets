// What differs between the games this shell runs: names, colours, where the game data lies and the on-screen keys.
// Everything else in ets/ is the same in every game's project.
import { KeySpec } from '../components/Controls/KeySpec';

export class GameProfile {
  static readonly title: string = '塞尔达传说 旷野之息';
  static readonly short: string = '旷野之息';
  static readonly version: string = '1.9.0';
  static readonly accent: string = '#43D3C3';
  static readonly accent2: string = '#E8C468';
  static readonly dataDir: string = 'game-botw';                        // files/<dataDir>/romfs.bin (legacy TOTKRFS1 mount)
  static readonly seed: string = 'android/shaders/botw/seed.vkpack';    // optional shader seed under files/
  static readonly firstBoot: string = '游戏数据已由 NX2Harmony 推送到手机时可直接启动；首次进入新区域会编译着色器。';
  // Saves (components/Saves): the botwrecomp runtime mounts files/save/save_0. Its slots are folders 0..5 (normal)
  // and 6..7 (Master Mode), each with game_data.sav, caption.sav, caption.jpg; option.sav and tracker/album/
  // pict_book/ sit beside them. saveSlot's one group is the slot number.
  static readonly saveSlot: string = '(\\d)/game_data\\.sav';
  static readonly saveMarkers: string[] = ['option.sav', 'caption.sav', 'caption.jpg'];
  static readonly saveExample: string = '0/game_data.sav';
  static readonly saveZip: string = 'BotW saves';
}

// The on-screen keys (custom layout): Switch button bits (nn::hid), place as fractions of the game area, size factor,
// ring colour. A mask of 0 marks an action that has no verified hook yet (shown dimmed).
export const ACTION_KEYS: KeySpec[] = [
  new KeySpec('盾牌', 'shield', 256, 0.30, 0.28, 1, '#5B8CFF'),
  new KeySpec('弓箭', 'bow', 512, 0.375, 0.28, 1, '#FFB443'),
  new KeySpec('能力', 'ability', 64, 0.45, 0.28, 1, '#9B7BFF'),
  new KeySpec('投掷', 'throw', 128, 0.525, 0.28, 1, '#FF9F43'),
  new KeySpec('蹲下', 'crouch', 16, 0.30, 0.46, 1, ''),
  new KeySpec('望远', 'scope', 32, 0.375, 0.46, 1, ''),
  // D-pad: same cross position and 0.9 size factor as the original NX2Harmony backend
  // (components/Controls/StandardKeys.ets), a clean cross above the left stick instead of overlapping the
  // action buttons in the middle of the screen.
  new KeySpec('上', 'dpad_up', 8192, 0.13, 0.30, 0.9, ''),
  new KeySpec('左', 'dpad_left', 4096, 0.06, 0.42, 0.9, ''),
  new KeySpec('右', 'dpad_right', 16384, 0.20, 0.42, 0.9, ''),
  new KeySpec('下', 'dpad_down', 32768, 0.13, 0.54, 0.9, ''),
  new KeySpec('地图', 'map', 2048, 0.40, 0.085, 0.75, '', 1.12),
  new KeySpec('菜单', 'menu', 1024, 0.60, 0.085, 0.75, '', 1.12),
  new KeySpec('确定', 'check', 1, 0.875, 0.28, 0.75, '#35D07F', 2.2),
  new KeySpec('跳跃', 'jump', 4, 0.945, 0.49, 1, '#35D07F'),
  new KeySpec('攻击', 'attack', 8, 0.78, 0.69, 1.32, '#FF5D6C'),
  new KeySpec('冲刺', 'dash', 2, 0.955, 0.65, 1, '#FFC53D'),
];

// Shown while the game loads, one at a time.
export const TIPS: string[] = [
  '游戏中点屏幕顶部中间的小标签（或用返回手势）打开游戏菜单：继续、设置、触屏按键、按键布局、视角操作',
  '连接手柄后触屏按键会自动隐藏；在游戏菜单里可以强制显示',
  '每次开始游戏前都会自动备份存档，在“存档”页可以恢复',
  '“设置”里的预设可以一键切换流畅、均衡、画质、高帧率',
  '划屏视角：在屏幕右侧滑动转动镜头；也可以在游戏菜单里改成双摇杆',
  '不习惯游戏定制的按键？在游戏菜单里把按键布局换成标准手柄',
];