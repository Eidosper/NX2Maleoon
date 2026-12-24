import { ControlButton } from './ControlButton';
import { TouchStick } from './TouchStick';
import { SwipeLook } from './SwipeLook';
import { KeySpec } from './KeySpec';
import { ACTION_KEYS } from '../../common/GameProfile';
import { STANDARD_KEYS } from './StandardKeys';

class PadPoint {
  x: number;
  y: number;
  constructor(x: number, y: number) { this.x = x; this.y = y; }
}

// The on-screen controller: the game's keys (common/GameProfile.ets ACTION_KEYS: standard nn::hid button bits, so
// independent of the game version), the left stick, and the camera as a swipe area or a right stick. Actions with
// no verified game-state hook stay dimmed. The menu button and the camera switch are in the game menu.
// Custom layout (pad_layout=custom): customPositions is "mask:x:y;..." with normalized key centres; in editMode a
// PanGesture on every key reports the new positions through onCustomMove (the game page persists them in settings).
@Component
export struct PhoneControls {
  @Prop areaWidth: number = 0;
  @Prop areaHeight: number = 0;
  @Prop controlEnabled: boolean = true;
  @Prop resetVersion: number = 0;
  @Prop dualStick: boolean = false;
  @Prop standard: boolean = false;   // the Switch's own layout (StandardKeys.ets) instead of the game's
  @Prop padScale: number = 1.0;      // 按键大小设置（pad_size 80–130%），作用于所有按键与摇杆
  @Prop @Watch('syncCustom') customPositions: string = '';
  @Prop editMode: boolean = false;
  @State private customLocal: string = '';
  onCustomMove: (data: string) => void = () => {};
  onSelectKey: (mask: number, label: string) => void = () => {};
  private dragMask: number = 0;
  private dragStartX: number = 0;
  private dragStartY: number = 0;
  private dragBase: Map<number, PadPoint> = new Map<number, PadPoint>();
  private dragMasks: number[] = [];

  aboutToAppear(): void { this.customLocal = this.customPositions; }
  private syncCustom(): void { this.customLocal = this.customPositions; }

  private padFactor(): number { return Math.max(0.7, Math.min(1.4, this.padScale > 0 ? this.padScale : 1.0)); }
  private keySize(): number { return Math.max(42, Math.min(54, this.areaHeight * 0.137)) * this.padFactor(); }
  private stickSize(): number { return Math.max(100, Math.min(128, this.areaHeight * 0.33)) * this.padFactor(); }
  private keyW(k: KeySpec): number { return this.keySize() * (k.pill > 0 ? k.pill : k.factor); }
  private keyH(k: KeySpec): number { return this.keySize() * k.factor; }
  private x(fraction: number, width: number): number {
    return Math.max(width * 0.08 + 4, Math.min(this.areaWidth - width * 1.08 - 4,
      this.areaWidth * fraction - width / 2));
  }
  private y(fraction: number, height: number): number {
    return Math.max(height * 0.08 + 4, Math.min(this.areaHeight - height * 1.08 - 4,
      this.areaHeight * fraction - height / 2));
  }

  private parsePositions(s: string): Map<number, PadPoint> {
    const out: Map<number, PadPoint> = new Map<number, PadPoint>();
    if (s.length === 0) return out;
    const segs: string[] = s.split(';');
    for (let i = 0; i < segs.length; i++) {
      const parts: string[] = segs[i].split(':');
      if (parts.length !== 3) continue;
      const mask = Number(parts[0]);
      const x = Number(parts[1]);
      const y = Number(parts[2]);
      if (Number.isFinite(mask) && Number.isFinite(x) && Number.isFinite(y)) {
        out.set(mask, new PadPoint(Math.max(0, Math.min(1, x)), Math.max(0, Math.min(1, y))));
      }
    }
    return out;
  }

  private keyFraction(k: KeySpec): PadPoint {
    if (this.editMode || this.customLocal.length > 0) {
      const p = this.parsePositions(this.customLocal).get(k.mask);
      if (p !== undefined) return p;
    }
    return new PadPoint(k.x, k.y);
  }

  private keyX(k: KeySpec): number { return this.x(this.keyFraction(k).x, this.keyW(k)); }
  private keyY(k: KeySpec): number { return this.y(this.keyFraction(k).y, this.keyH(k)); }

  private serializePositions(map: Map<number, PadPoint>): string {
    const keys: KeySpec[] = this.standard ? STANDARD_KEYS : ACTION_KEYS;
    const parts: string[] = [];
    for (let i = 0; i < keys.length; i++) {
      const p = map.get(keys[i].mask);
      if (p === undefined) continue;
      parts.push(keys[i].mask + ':' + p.x.toFixed(4) + ':' + p.y.toFixed(4));
    }
    return parts.join(';');
  }

  private withPosition(k: KeySpec, fx: number, fy: number): string {
    const map = this.parsePositions(this.customLocal);
    map.set(k.mask, new PadPoint(Math.max(0, Math.min(1, fx)), Math.max(0, Math.min(1, fy))));
    return this.serializePositions(map);
  }

  private isDpadMask(mask: number): boolean {
    return mask === 8192 || mask === 4096 || mask === 16384 || mask === 32768;
  }

  private panStart(k: KeySpec): void {
    this.dragMask = k.mask;
    this.dragStartX = this.keyX(k);
    this.dragStartY = this.keyY(k);
    this.dragBase = new Map<number, PadPoint>();
    this.dragMasks = [];
    // The four D-pad directions move as one cross; every other key moves alone.
    const keys: KeySpec[] = this.standard ? STANDARD_KEYS : ACTION_KEYS;
    const group = this.isDpadMask(k.mask);
    const parsed = this.parsePositions(this.customLocal);
    for (let i = 0; i < keys.length; i++) {
      const kk = keys[i];
      if (group ? this.isDpadMask(kk.mask) : kk.mask === k.mask) {
        this.dragMasks.push(kk.mask);
        const p = parsed.get(kk.mask);
        this.dragBase.set(kk.mask, p !== undefined ? new PadPoint(p.x, p.y) : new PadPoint(kk.x, kk.y));
      }
    }
    this.onSelectKey(k.mask, k.label);
  }

  private panUpdate(k: KeySpec, ev: GestureEvent): void {
    if (this.dragMask !== k.mask) return;
    const dx = ev.offsetX / Math.max(1, this.areaWidth);
    const dy = ev.offsetY / Math.max(1, this.areaHeight);
    const map = this.parsePositions(this.customLocal);
    for (let i = 0; i < this.dragMasks.length; i++) {
      const mask = this.dragMasks[i];
      const base = this.dragBase.get(mask);
      if (base === undefined) continue;
      map.set(mask, new PadPoint(Math.max(0, Math.min(1, base.x + dx)), Math.max(0, Math.min(1, base.y + dy))));
    }
    const data = this.serializePositions(map);
    this.customLocal = data;
    this.onCustomMove(data);
  }

  @Builder
  private keyButton(k: KeySpec) {
    Stack() {
      ControlButton({ label: k.label, glyph: k.icon, tint: k.tint, padMask: k.mask, buttonSize: this.keyH(k),
        buttonWidth: k.pill > 0 ? this.keyW(k) : 0,
        controlEnabled: this.editMode ? false : (this.controlEnabled && k.available), resetVersion: this.resetVersion })
    }
    .width(this.keyW(k))
    .height(this.keyH(k))
    .position({ x: this.keyX(k), y: this.keyY(k) })
    .borderRadius(14)
    .border({ width: this.editMode ? 1.5 : 0, color: this.editMode ? '#CCFFFFFF' : Color.Transparent })
    .opacity(this.editMode ? 0.92 : 1.0)
    .gesture(
      PanGesture({ fingers: 1, direction: PanDirection.All, distance: 1 })
        .onActionStart(() => { if (this.editMode) this.panStart(k); })
        .onActionUpdate((ev: GestureEvent) => { if (this.editMode) this.panUpdate(k, ev); })
        .onActionEnd(() => { this.dragMask = 0; })
        .onActionCancel(() => { this.dragMask = 0; })
    )
    .onClick(() => { if (this.editMode) this.onSelectKey(k.mask, k.label); })
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      if (!this.dualStick) {
        SwipeLook({ areaWidth: this.areaWidth * 0.65, areaHeight: this.areaHeight,
          controlEnabled: this.controlEnabled && !this.editMode, resetVersion: this.resetVersion })
          .position({ x: this.areaWidth * 0.35, y: 0 })
      }
      TouchStick({ side: 0, diameter: this.stickSize(), controlEnabled: this.controlEnabled && !this.editMode,
        resetVersion: this.resetVersion })
        .position({ x: this.x(0.15, this.stickSize()), y: this.y(0.79, this.stickSize()) })
      if (this.dualStick) {
        TouchStick({ side: 1, diameter: this.stickSize(), controlEnabled: this.controlEnabled && !this.editMode,
          resetVersion: this.resetVersion })
          .position({ x: this.x(0.58, this.stickSize()), y: this.y(0.79, this.stickSize()) })
      }
      ForEach(this.standard ? STANDARD_KEYS : ACTION_KEYS, (k: KeySpec) => { this.keyButton(k) },
        (k: KeySpec) => (this.standard ? 's' : 'g') + k.label + k.mask + '_' + Math.round(this.padFactor() * 100) +
          (this.editMode ? '_edit' : '_play'))
    }
    .width(this.areaWidth).height(this.areaHeight)
    .hitTestBehavior(HitTestMode.Transparent)
  }
}