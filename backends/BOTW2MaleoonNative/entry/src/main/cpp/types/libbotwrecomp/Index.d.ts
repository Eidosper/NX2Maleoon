// libbotwrecomp.so: NX2Maleoon's minimal native bridge. The runtime (libmain.so) is loaded by SDL3 when the game
// page's XComponent surface is created; these calls return safe defaults until then.
export const setEnv: (key: string, value: string) => string;
// Sets the runtime data root (filesDir) and disables the upstream start screen; returns a status line.
export const start: (filesDir: string) => string;
// The panel's fastest refresh rate, from ArkTS display.supportedRefreshRates (120 on this phone); framepace uses it.
export const setDisplayMaxHz: (hz: number) => boolean;
// Applies runtime settings from the saved ini files without restarting the game.
export const hotApplySettings: (filesDir: string) => string;
export const isStarted: () => boolean;
// The game version this runtime targets: '1.9.0'.
export const gameVersion: () => string;
export interface BootStatus {
  stage: string;
  detail: string;
  done: number;
  total: number;
  items: boolean;
  frames: number;
  elapsed: number;
}
export const bootStatus: () => BootStatus;