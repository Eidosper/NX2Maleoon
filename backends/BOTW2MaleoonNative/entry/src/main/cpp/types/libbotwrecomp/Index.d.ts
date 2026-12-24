// libbotwrecomp.so: the botwrecomp OHOS native bridge. The game runtime (libmain.so) is loaded by SDL3 when the
// game page's XComponent surface is created; these calls return safe defaults until then.
export const sdlVersion: () => string;
export const movieSelfTest: (path: string, maxPackets?: number, disableHardware?: boolean) => string;
export const codecCaps: () => string;
export const setEnv: (key: string, value: string) => string;
// Sets the runtime data root (filesDir) and disables the upstream start screen; returns a status line.
export const start: (filesDir: string) => string;
// The panel's fastest refresh rate, from ArkTS display.supportedRefreshRates (120 on this phone); framepace uses it.
export const setDisplayMaxHz: (hz: number) => boolean;
// Applies runtime video/render/audio settings from the saved ini files without restarting the game.
export const hotApplySettings: (filesDir: string) => string;
// Arms the runtime frame-time sampler for the in-game load test (10..300 s, 3 s warm-up discarded).
// Returns false when the runtime is not running (e.g. on the launcher page).
export const startLoadTest: (seconds: number) => boolean;
export const loadTestRunning: () => boolean;
export const isStarted: () => boolean;
// The game version this runtime targets: '1.9.0'.
export const gameVersion: () => string;
// On-screen controller (components/Controls, nx2harmony PhoneControls contract): per-finger Switch button masks,
// sticks and swipe camera, guarded by the touch session epoch. The runtime merges them with GameControllerKit pads.
export const getTouchInputEpoch: () => number;
export const setTouchButton: (pointerId: number, mask: number, down: boolean, epoch: number) => boolean;
export const setTouchStick: (pointerId: number, side: number, x: number, y: number, epoch: number) => boolean;
export const addTouchLook: (pointerId: number, dx: number, dy: number, epoch: number) => boolean;
export const releaseTouchPointer: (pointerId: number, epoch: number) => boolean;
export const cancelTouchPointer: (pointerId: number, epoch: number) => boolean;
// A key the game page receives itself (Select/View as Switch Minus, bit 11).
export const setPadKey: (bit: number, down: boolean) => void;
export interface GamepadStatus {
  count: number;
  name: string;
}
export const gamepadStatus: () => GamepadStatus;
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
export const setForeground: (on: boolean) => void;
export interface TextRequest {
  serial: number;
  prompt: string;
  initial: string;
  maxLength: number;
  minLength: number;
  digitsOnly: boolean;
  secure: boolean;
}
export const onTextInput: (callback: (request: TextRequest) => void) => boolean;
export const textInputDone: (serial: number, text: string | null) => boolean;
// Built-in 1.9.0 cheats (runtime/cheats.h + coop_cheats.inc); toggles are runtime-only (off each start).
export interface CheatItem {
  id: number;
  name: string;
  help: string;
  section: string;
  available: boolean;
  on: boolean;
}
export interface CheatListResult {
  available: boolean;
  cheats: CheatItem[];
}
export const cheatList: () => CheatListResult;
export const cheatSet: (id: number, on: boolean) => boolean;
// Direct modifiers (SavageWindRecomp-style): item catalog built from the game's own files, queued actions run on the
// game thread. cheatAction what: 1 set rupees (arg 0..999999), 2 max hearts (1..30), 3 hour (0..23), 4 weather
// (0..8, -1 natural), 5 blood moon.
export interface CheatCatalogItem {
  actor: string;
  name: string;
  cat: number;  // 0 weapon, 1 bow, 2 shield, 3 armour, 4 material, 5 arrow
}
export interface CheatCatalogResult {
  ready: boolean;
  items: CheatCatalogItem[];
}
export const cheatCatalog: () => CheatCatalogResult;
export const cheatAction: (what: number, arg: number) => boolean;
export const cheatGive: (actor: string, count: number) => boolean;
// Atmosphere cheat file support (runtime/cheatvm.h): <data root>/cheats/<buildId>.txt.
export interface CheatVmEntry {
  index: number;
  name: string;
  usable: boolean;
  why: string;
  on: boolean;
}
export interface CheatVmStatusResult {
  loaded: boolean;
  file: string;
  folder: string;
  buildId: string;
  movedFrom: string;
  count: number;
  entries: CheatVmEntry[];
}
export const cheatVmStatus: () => CheatVmStatusResult;
export const cheatVmSet: (index: number, on: boolean) => boolean;
export const cheatVmReload: () => boolean;
// OHOS in-process memory scanner (runtime/ohos_memscan.c; solo world only).
export interface MemScanStatusResult {
  scanning: boolean;
  count: number;
  pct: number;
  message: string;
}
export interface MemScanHit {
  index: number;
  addr: number;
  value: number;
  type: number;
  frozen: boolean;
}
export const memScanStart: (type: number, mode: number, v1: number, v2: number) => boolean;
export const memScanNext: (mode: number, v1: number, v2: number) => boolean;
export const memScanStatus: () => MemScanStatusResult;
export const memScanGet: (index: number) => MemScanHit;
export const memScanList: (limit: number) => MemScanHit[];
export const memScanSet: (index: number, value: number, mode: number) => boolean;  // mode: 0 write once, 1 freeze, 2 unfreeze
export const memScanClear: () => boolean;