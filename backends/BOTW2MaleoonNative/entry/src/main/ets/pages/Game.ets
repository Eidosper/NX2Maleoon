// The game page: SDL3's OpenHarmony XComponent (libraryname 'SDL3') loads libmain.so (the botwrecomp runtime) when the
// surface is created, and the runtime renders the game through Vulkan. Until the first frames arrive the loading screen
// covers it (bootStatus()). The on-screen controller (components/Controls, same design as the old nx2harmony backend)
// and physical controllers (GameControllerKit in ohos_pad.c) feed the game's Npad state through libbotwrecomp.so.
// The top pull tab / back gesture opens the game menu (continue, settings, touch controls, layout, look mode, home).
import botw from 'libbotwrecomp.so';
import { TextRequest, GamepadStatus, BootStatus } from 'libbotwrecomp.so';
import { common, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { PhoneControls } from '../components/Controls/PhoneControls';
import { BotwSettings } from '../components/Settings/SettingsModel';
import { SettingsPanel } from '../components/Settings/SettingsPanel';
import { LoadingOverlay, BootTracker, FRAMES_TO_SHOW } from '../components/Loading/LoadingOverlay';
import { GameMenu } from '../components/Menu/GameMenu';
import { CheatPanel } from '../components/Cheat/CheatPanel';
import { screenLongSide, screenShortSide, runtimeGameVersion, screenMaxRefreshHz, logDisplayRefresh, logDisplayHdr } from '../common/Device';
import { badge, icon } from '../common/Icons';
import { Ui, alpha } from '../common/Theme';
import { GameProfile } from '../common/GameProfile';
import { GameButton } from '../common/Widgets';

const KEYCODE_BUTTON_SELECT: number = 2311;   // a controller's Select / View: the Switch's Minus
const SWITCH_MINUS_BIT: number = 11;

@Entry
@Component
struct Game {
  private poll: number = -1;
  private bootPoll: number = -1;
  private controllers: number = 0;
  private tracker: BootTracker = new BootTracker();
  @State areaWidth: number = 0;
  @State areaHeight: number = 0;
  @State dualStick: boolean = false;
  @State standardPad: boolean = false;   // the Switch's own on-screen layout (setting touch_layout)
  @State padScale: number = 1.0;         // 虚拟按键大小（setting pad_size，80%–130%）
  @State padCustom: string = '';         // saved custom key centres "mask:x:y;..." (setting pad_layout_custom)
  @State padCustomEnabled: boolean = false; // setting pad_layout === custom
  @State padEditMode: boolean = false;   // dragging keys to reposition them (in-game pad layout editor)
  @State padEditDirty: boolean = false;
  @State padSelectedMask: number = 0;
  @State padSelectedLabel: string = '';
  private padSnapshot: string = '';
  private padSnapshotEnabled: boolean = false;
  @State showSettings: boolean = false;
  @State showCheats: boolean = false;
  @State cheats: boolean = false;
  @State menuOpen: boolean = false;
  @State touchMode: string = 'auto';   // auto: hidden while a controller is connected; show; hide
  @State settings: BotwSettings = new BotwSettings();
  @State touchShown: boolean = true;
  @State textAsk: TextRequest | undefined = undefined;
  @State textValue: string = '';
  @State loading: boolean = true;
  @State bootStep: number = 0;
  @State bootOverall: number = 0;
  @State bootAmount: string = '';
  @State bootElapsed: number = 0;

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  // The XComponent must span the whole panel: re-apply immersive full screen on this page (navigating from the
  // launcher and SDL creating its window reset the system bars, which shrank the surface to 2442x939 on the phone).
  private async configureWindow(): Promise<void> {
    try {
      const win = await window.getLastWindow(this.context());
      await win.setWindowLayoutFullScreen(true);
      await win.setSpecificSystemBarEnabled('status', false);
      await win.setSpecificSystemBarEnabled('navigationIndicator', false);
    } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'window configuration: %{public}s', String(e));
    }
  }

  // Save and restart the app straight back into this page (needed only for options marked 需要重启游戏).
  private applySettings(): void {
    const context = this.context();
    try {
      this.settings.save(context.filesDir, screenLongSide(), screenShortSide());
      const want: Want = { bundleName: context.abilityInfo.bundleName, abilityName: context.abilityInfo.name,
        parameters: { 'view': 'game' } };
      context.getApplicationContext().restartApp(want);
    } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'apply settings: %{public}s', String(e));
    }
  }

  // Save and apply without restarting: ArkTS control state updates immediately, runtime video/render/audio options
  // go through hotapply.c (resolution/dynamic/output reload on the next presented frame, frame-rate tier is re-sent
  // to the XComponent, other toggles are read every frame by the runtime).
  private applySettingsHot(): void {
    const context = this.context();
    try {
      this.settings.save(context.filesDir, screenLongSide(), screenShortSide());
      this.standardPad = this.settings.get('touch_layout') === 'standard';
      this.dualStick = this.settings.get('look_mode') === 'dualstick';
      this.cheats = this.settings.get('cheats') === 'on';
      this.touchMode = this.settings.get('touch_mode') === 'on' ? 'show' : 'auto';
      this.readPadPreference(context.filesDir);
      this.padEditMode = false;
      this.updateTouch();
      const r = botw.hotApplySettings(context.filesDir);
      hilog.info(0x4D47, 'NGGame', 'hot apply settings: %{public}s', r);
      this.showSettings = false;
      this.getUIContext().getPromptAction().showToast({ message: '已应用（无需重启游戏）' });
    } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'hot apply settings: %{public}s', String(e));
    }
  }

  private goHome(): void {
    this.getUIContext().showAlertDialog({
      title: '回到启动页？',
      message: '游戏会关闭，没存档的进度会丢失。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '回到启动页', action: () => {
        const context = this.context();
        try {
          const want: Want = { bundleName: context.abilityInfo.bundleName, abilityName: context.abilityInfo.name,
            parameters: { 'view': 'launcher' } };
          context.getApplicationContext().restartApp(want);
        } catch (e) {
          hilog.error(0x4D47, 'NGGame', 'back to the launcher: %{public}s', String(e));
        }
      } }
    });
  }

  private updateTouch(): void {
    // Setting 始终显示虚拟手柄 (touch_mode=on) keeps the pad on even with a pad attached; otherwise a connected
    // physical controller hides the on-screen keys, and without one auto/show shows them (hide hides them).
    this.touchShown = this.touchMode === 'show' || (this.controllers === 0 && this.touchMode !== 'hide');
  }

  private readPadScale(): number {
    const n = Number(this.settings.get('pad_size'));
    return Number.isFinite(n) && n >= 70 && n <= 140 ? n / 100 : 1.0;
  }

  private readPadPreference(filesDir: string): void {
    try { this.settings = BotwSettings.load(filesDir); } catch (e) {}
    this.padCustom = this.settings.get('pad_layout_custom');
    this.padCustomEnabled = this.settings.get('pad_layout') === 'custom';
    this.padScale = this.readPadScale();
    this.standardPad = this.settings.get('touch_layout') === 'standard';
  }

  private onPadMove(data: string): void {
    this.padCustom = data;
    this.padCustomEnabled = true;
    this.padEditDirty = true;
    // Do not mutate/save settings while dragging: 取消 restores the snapshot without writing anything, 完成 commits.
  }

  private beginPadEdit(): void {
    this.padSnapshot = this.padCustom;
    this.padSnapshotEnabled = this.padCustomEnabled;
    this.padEditDirty = false;
    this.padSelectedMask = 0;
    this.padSelectedLabel = '';
    this.padEditMode = true;
  }

  private commitPadSettings(): void {
    this.settings.set('pad_layout_custom', this.padCustom);
    this.settings.set('pad_layout', this.padCustomEnabled ? 'custom' : 'auto');
    this.settings.save(this.context().filesDir, screenLongSide(), screenShortSide());
  }

  private resetPadCustom(): void {
    this.padCustom = '';
    this.padCustomEnabled = false;
    this.padEditDirty = true;
    this.padSelectedMask = 0;
    this.padSelectedLabel = '';
    this.getUIContext().getPromptAction().showToast({ message: '已恢复默认（点“完成”后保存）' });
  }

  private resetSelectedPadKey(): void {
    if (this.padSelectedMask === 0) return;
    const mask = this.padSelectedMask;
    const segs: string[] = this.padCustom.split(';');
    const kept: string[] = [];
    for (let i = 0; i < segs.length; i++) {
      const parts = segs[i].split(':');
      if (parts.length === 3 && Number(parts[0]) !== mask && segs[i].length > 0) kept.push(segs[i]);
    }
    this.padCustom = kept.join(';');
    this.padCustomEnabled = true;
    this.padEditDirty = true;
    this.padSelectedMask = 0;
    this.padSelectedLabel = '';
    this.getUIContext().getPromptAction().showToast({ message: '此键已还原默认位置' });
  }

  private finishPadEdit(): void {
    this.padEditMode = false;
    this.padSelectedMask = 0;
    this.padSelectedLabel = '';
    if (!this.padEditDirty) {
      this.getUIContext().getPromptAction().showToast({ message: '没有修改按键位置' });
      return;
    }
    try {
      this.commitPadSettings();
      this.getUIContext().getPromptAction().showToast({ message: this.padCustomEnabled ? '按键位置已保存' : '已恢复默认布局' });
    } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'finish pad edit: %{public}s', String(e));
    }
  }

  private cancelPadEdit(): void {
    this.padCustom = this.padSnapshot;
    this.padCustomEnabled = this.padSnapshotEnabled;
    this.padEditDirty = false;
    this.padEditMode = false;
    this.padSelectedMask = 0;
    this.padSelectedLabel = '';
    this.getUIContext().getPromptAction().showToast({ message: '已取消按键编辑，未保存' });
  }

  // Four times a second: the on-screen controls hide while a controller is connected.
  private checkControllers(): void {
    try {
      const status: GamepadStatus = botw.gamepadStatus();
      const n = Math.max(0, status.count);
      if (n > 0 && this.controllers === 0) {
        this.getUIContext().getPromptAction().showToast({ message: '已连接手柄' + (status.name.length > 0 ? '：' + status.name : '') });
      } else if (n === 0 && this.controllers > 0) {
        this.getUIContext().getPromptAction().showToast({ message: '手柄已断开' });
      }
      this.controllers = n;
      this.updateTouch();
    } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'gamepad status: %{public}s', String(e));
    }
  }

  // Four times a second until the first picture: the loading screen's stage and progress.
  private checkBoot(): void {
    const s: BootStatus = botw.bootStatus();
    this.tracker.update(s);
    this.bootStep = this.tracker.step;
    this.bootOverall = this.tracker.overall;
    this.bootAmount = this.tracker.amount;
    this.bootElapsed = this.tracker.elapsed;
    if (s.frames >= FRAMES_TO_SHOW) {   // the game draws black frames for a moment before its own screens
      if (this.bootPoll >= 0) clearInterval(this.bootPoll);
      this.bootPoll = -1;
      this.configureWindow();
      this.getUIContext().animateTo({ duration: 450, curve: Curve.EaseOut }, () => { this.loading = false; });
    }
  }

  aboutToAppear(): void {
    const context = this.context();
    const filesDir = context.filesDir;
    this.configureWindow();
    this.settings = BotwSettings.load(filesDir);
    // Make sure the runtime files reflect the current shell settings before libmain.so loads with the XComponent.
    try { this.settings.save(filesDir, screenLongSide(), screenShortSide()); } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'save settings before start: %{public}s', String(e));
    }
    this.standardPad = this.settings.get('touch_layout') === 'standard';
    this.dualStick = this.settings.get('look_mode') === 'dualstick';
    this.cheats = this.settings.get('cheats') === 'on';
    this.touchMode = this.settings.get('touch_mode') === 'on' ? 'show' : 'auto';
    this.readPadPreference(filesDir);
    this.padEditMode = false;
    try {
      botw.setEnv('LARECOMP_VK_PROF', this.settings.get('perf_profile') === 'on' ? '1' : '');
      botw.setEnv('LARECOMP_LOG_PACE', this.settings.get('perf_pace') === 'on' ? '1' : '');
    } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'perf env: %{public}s', String(e));
    }
    botw.setDisplayMaxHz(screenMaxRefreshHz());
    logDisplayRefresh('game-before-start');
    logDisplayHdr('game-before-start');
    hilog.info(0x4D47, 'NGGame', 'start: %{public}s', botw.start(filesDir));
    setTimeout(() => { logDisplayRefresh('game+3s'); }, 3000);
    setTimeout(() => { logDisplayRefresh('game+8s'); }, 8000);
    botw.onTextInput((req: TextRequest) => {
      this.textValue = req.initial;
      this.textAsk = req;
    });
    this.poll = setInterval(() => { this.checkControllers(); }, 250);
    this.bootPoll = setInterval(() => { this.checkBoot(); }, 250);
    this.checkBoot();
  }

  aboutToDisappear(): void {
    if (this.poll >= 0) clearInterval(this.poll);
    if (this.bootPoll >= 0) clearInterval(this.bootPoll);
    if (this.textAsk !== undefined) botw.textInputDone(this.textAsk.serial, null);
  }

  onPageShow(): void { botw.setForeground(true); }

  onPageHide(): void { botw.setForeground(false); }

  // The back gesture opens and closes the game menu; it never leaves the game by itself.
  onBackPress(): boolean {
    if (this.padEditMode) {
      this.finishPadEdit();
      return true;
    }
    if (this.showCheats) {
      this.showCheats = false;
    } else if (this.showSettings) {
      this.showSettings = false;
    } else {
      this.menuOpen = !this.menuOpen;
    }
    return true;
  }

  private answerText(text: string | null): void {
    if (this.textAsk === undefined) return;
    botw.textInputDone(this.textAsk.serial, text);
    this.textAsk = undefined;
  }

  @Builder
  private textDialog(req: TextRequest) {
    Column() {
      Text(req.prompt.length > 0 ? req.prompt : '输入文字').fontSize(17).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        .margin({ bottom: 12 })
      TextInput({ text: this.textValue, placeholder: req.maxLength > 0 ? '最多 ' + req.maxLength + ' 个字' : '' })
        .type(req.digitsOnly ? InputType.Number : req.secure ? InputType.Password : InputType.Normal)
        .maxLength(req.maxLength > 0 ? req.maxLength : 500)
        .defaultFocus(true)
        .backgroundColor(Ui.card2)
        .fontColor(Ui.text)
        .onChange((v: string) => { this.textValue = v; })
        .onSubmit(() => { if (this.textValue.length >= req.minLength) this.answerText(this.textValue); })
      Row() {
        GameButton({ label: '取消', onTap: () => { this.answerText(null); } }).margin({ right: 12 })
        GameButton({ label: '确定', badgeName: 'check', primary: true, active: this.textValue.length >= req.minLength,
          onTap: () => { this.answerText(this.textValue); } })
      }.margin({ top: 14 })
    }
    .width('56%')
    .padding(18)
    .backgroundColor(alpha(Ui.bg2, 0.96))
    .borderRadius({ topLeft: 22, bottomRight: 22, topRight: 8, bottomLeft: 8 })
    .border({ width: 1.5, color: alpha(GameProfile.accent, 0.5) })
    .alignItems(HorizontalAlign.End)
  }

  build() {
    Stack() {
      // SDL3's OpenHarmony backend owns this surface and dlopen()s libmain.so (the botwrecomp runtime) when it is created.
      XComponent({ id: 'SDL_XComponent', type: XComponentType.SURFACE, libraryname: 'SDL3' })
        .width('100%')
        .height('100%')
        .focusable(true)
        .defaultFocus(true)
      if (this.loading) {
        LoadingOverlay({ step: this.bootStep, overall: this.bootOverall, amount: this.bootAmount, elapsed: this.bootElapsed })
          .transition(TransitionEffect.OPACITY)
      }
      if (this.areaWidth > 0 && this.areaHeight > 0) {
        if ((this.touchShown || this.padEditMode) && !this.loading) {
          PhoneControls({ areaWidth: this.areaWidth, areaHeight: this.areaHeight, dualStick: this.dualStick,
            standard: this.standardPad, padScale: this.padScale,
            customPositions: this.padCustomEnabled || this.padEditMode ? this.padCustom : '',
            editMode: this.padEditMode,
            onCustomMove: (data: string) => { this.onPadMove(data); },
            onSelectKey: (mask: number, label: string) => {
              if (this.padEditMode) { this.padSelectedMask = mask; this.padSelectedLabel = label; }
            } })
            .position({ x: 0, y: 0 })
        }
        if (this.padEditMode) {
          Row({ space: 6 }) {
            Text(this.padSelectedLabel.length > 0 ? ('已选：' + this.padSelectedLabel + '（可拖，方向键整组移动）') :
              '拖动按键调整位置（方向键整组移动，摇杆默认）').fontSize(11).fontColor(Ui.text).layoutWeight(1)
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
            GameButton({ label: '重置此键', active: this.padSelectedMask !== 0, onTap: () => { this.resetSelectedPadKey(); } })
            GameButton({ label: '恢复默认', onTap: () => { this.resetPadCustom(); } })
            GameButton({ label: '取消', onTap: () => { this.cancelPadEdit(); } })
            GameButton({ label: '完成', primary: true, onTap: () => { this.finishPadEdit(); } })
          }
          .width('95%')
          .padding({ left: 12, right: 8, top: 8, bottom: 8 })
          .borderRadius(14)
          .backgroundColor(alpha(Ui.bg2, 0.92))
          .border({ width: 1.2, color: alpha(GameProfile.accent, 0.6) })
          .position({ x: this.areaWidth * 0.04, y: 16 })
        }
        // the game menu's pull tab: small and faint at the top centre, out of the keys' way; its touch area is larger
        if (!this.padEditMode) {
        Stack() {
          Image(icon('dpad_down')).width(11).height(11).fillColor(Ui.text)
        }
        .width(64).height(15)
        .borderRadius({ bottomLeft: 10, bottomRight: 10 })
        .backgroundColor(alpha(Ui.bg2, 0.6))
        .border({ width: { left: 1, right: 1, bottom: 1.5 }, color: alpha(GameProfile.accent, 0.7) })
        .opacity(0.55)
        .position({ x: (this.areaWidth - 64) / 2, y: 0 })
        .responseRegion({ x: -14, y: 0, width: 92, height: 34 })
        .onClick(() => { this.menuOpen = true; })
        .accessibilityText('游戏菜单')
        }
      }
      if (this.menuOpen) {
        GameMenu({ touchMode: this.touchMode, dualStick: this.dualStick, standard: this.standardPad, cheats: this.cheats,
          onResume: () => { this.menuOpen = false; },
          onSettings: () => {
            this.settings = BotwSettings.load(this.context().filesDir);
            this.readPadPreference(this.context().filesDir);
            this.padEditMode = false;
            this.menuOpen = false;
            this.showSettings = true;
          },
          onEditPad: () => {
            this.menuOpen = false;
            this.beginPadEdit();
          },
          onTouchMode: () => {
            this.touchMode = this.touchMode === 'auto' ? 'show' : this.touchMode === 'show' ? 'hide' : 'auto';
            this.updateTouch();
          },
          onToggleLook: () => {
            this.dualStick = !this.dualStick;
            this.settings.set('look_mode', this.dualStick ? 'dualstick' : 'swipe');
            try { this.settings.save(this.context().filesDir, screenLongSide(), screenShortSide()); } catch (e) {
              hilog.error(0x4D47, 'NGGame', 'save look mode: %{public}s', String(e));
            }
          },
          onLayout: () => {
            this.standardPad = !this.standardPad;
            this.settings.set('touch_layout', this.standardPad ? 'standard' : 'custom');
            try {
              this.settings.save(this.context().filesDir, screenLongSide(), screenShortSide());   // kept for the next start
            } catch (e) {
              hilog.error(0x4D47, 'NGGame', 'save the layout: %{public}s', String(e));
            }
          },
          onCheats: () => { this.menuOpen = false; this.showCheats = true; },
          onHome: () => { this.goHome(); } })
      }
      if (this.showCheats) {
        Stack() {
          Column().width('100%').height('100%').backgroundColor('#A6000000').onClick(() => { this.showCheats = false; })
          Column() {
            Row() {
              Image(badge('sparkle')).width(34).height(34).margin({ right: 10 })
              Column() {
                Text('作 弊 器').fontSize(11).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent)
                Text('游戏内即时生效').fontSize(18).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
              }.alignItems(HorizontalAlign.Start).layoutWeight(1)
              Stack() {
                Image(icon('close')).width(16).height(16).fillColor(Ui.text2)
              }.width(36).height(36).borderRadius(18).backgroundColor(alpha(Ui.card2, 0.9))
              .onClick(() => { this.showCheats = false; })
            }.width('100%')
            CheatPanel({ inGame: true, onClose: () => { this.showCheats = false; } })
              .margin({ top: 8 })
          }
          .width(620)
          .padding(18)
          .borderRadius({ topLeft: 24, bottomRight: 24, topRight: 8, bottomLeft: 8 })
          .backgroundColor(alpha(Ui.bg2, 0.97))
          .border({ width: 1.5, color: alpha(GameProfile.accent, 0.55) })
          .shadow({ radius: 36, color: alpha(GameProfile.accent, 0.25) })
          .onClick(() => {})
        }.width('100%').height('100%')
      }
      if (this.showSettings) {
        Stack() {
          Column().width('100%').height('100%').backgroundColor('#A6000000')
          Column() {
            SettingsPanel({ settings: $settings, gameVersion: runtimeGameVersion(), inGame: true,
              onApply: () => { this.applySettings(); }, onHotApply: () => { this.applySettingsHot(); },
              onClose: () => {
                this.showSettings = false;
                // 取消: discard edits that were not applied (the panel edited the in-memory map only).
                try { this.settings = BotwSettings.load(this.context().filesDir); } catch (e) {}
              } })
          }
          .width('88%').height('92%')
          .padding(14)
          .backgroundColor(alpha(Ui.bg2, 0.97))
          .borderRadius({ topLeft: 24, bottomRight: 24, topRight: 8, bottomLeft: 8 })
          .border({ width: 1.5, color: alpha(GameProfile.accent, 0.5) })
        }.width('100%').height('100%')
      }
      if (this.textAsk !== undefined) {
        this.textDialog(this.textAsk)
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Color.Black)
    .onKeyEvent((event: KeyEvent) => {
      if (event.keyCode === KEYCODE_BUTTON_SELECT && (event.type === KeyType.Down || event.type === KeyType.Up)) {
        botw.setPadKey(SWITCH_MINUS_BIT, event.type === KeyType.Down);
        event.stopPropagation();
      }
    })
    .onAreaChange((_old: Area, area: Area) => {
      this.areaWidth = Number(area.width);
      this.areaHeight = Number(area.height);
    })
  }
}