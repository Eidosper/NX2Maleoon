// The settings page (launcher and in-game): preset cards (the one all current values match is lit, else 自定义), the
// groups (a rail on the left when wide, chips on top when narrow) and each option of the group as a card of choices.
// Options for another game version than the runtime's (gameVersion, libbotwrecomp.so gameVersion()) are not shown, nor
// 界面位置 unless 画面比例 is 全面屏 (SettingsModel optionShown): it comes and goes as soon as 画面比例 is picked.
// It edits a BotwSettings: onChanged after every change (the launcher saves at once); with an applyLabel it shows the
// footer whose button calls onApply (in game: save and restart).
import { BotwSettings, OPTIONS, GROUPS, PRESETS, SettingOption, Choice, Preset, optionShown, numberValue,
  settingNeedsRestart, displayHdrMask, displayHdrPeakNits, displayHdrKnown, displayHdrSdrNits, displayHdrMaxHeadroom,
  capabilityClampNotice, isPhoneDevice, phoneOutputAllowed } from './SettingsModel';
import { logDisplayHdr } from '../../common/Device';
import { common } from '@kit.AbilityKit';
import botw from 'libbotwrecomp.so';
import { badge } from '../../common/Icons';
import { exportDiagnosticPackage, exportPipelineSeed, importPipelineSeed, importLutFile, lutStatusSummary } from '../../diagnostics/DiagExport';
import { SeedStats, loadSeedStats } from '../../diagnostics/SeedStats';
import { XegStats, loadXegStats, xegSpatialReady, xegFrameGenReady, xegRayTracingReady } from '../../diagnostics/XegStats';
import { SocStats, LoadTestStats, loadSocStats, loadLoadTestStats } from '../../diagnostics/SocStats';
import { Ui, alpha } from '../../common/Theme';
import { GameProfile } from '../../common/GameProfile';
import { GameButton } from '../../common/Widgets';
import { CheatPanel } from '../Cheat/CheatPanel';

function groupBadge(g: string): string {
  switch (g) {
    case '性能': return 'gauge';
    case '渲染': return 'layers';
    case '画质': return 'sparkle';
    case '画面': return 'display';
    case '操作': return 'controller';
    case '作弊': return 'sparkle';
    default: return 'settings';
  }
}

function presetBadge(name: string): string {
  switch (name) {
    case '流畅': return 'gauge';
    case '画质': return 'sparkle';
    case '高帧率': return 'play';
    default: return 'settings';
  }
}

@Component
export struct SettingsPanel {
  @Link settings: BotwSettings;
  @State version: number = 0;   // bumped on every change: the cards re-read the map
  @State group: string = GROUPS[0];
  @State wide: boolean = false;
  @State numKey: string = '';   // the number option being typed into / dragged, '' when none (then the box shows the value)
  @State numDraft: string = ''; // its value while dragging or typing: committed on release, Enter or blur
  @State pendingPreset: string = '';   // a top quality preset clicked once, waiting for 确认切换 / 取消切换
  @State exportingDiag: boolean = false;
  @State diagStatus: string = '';
  @State seed: SeedStats = new SeedStats();
  @State seedRt: SeedStats = new SeedStats();
  @State xeg: XegStats = new XegStats();
  @State soc: SocStats = new SocStats();
  @State loadTest: LoadTestStats = new LoadTestStats();
  @State loadTestStatus: string = '';
  @State capNotice: string = '';
  @State exportingSeed: boolean = false;
  @State importingSeed: boolean = false;
  @State seedStatus: string = '';
  @State hdrCalOpen: boolean = false;
  @State hdrWhiteDraft: number = 203;
  @State hdrPeakDraft: number = 1000;
  @State hdrGammaDraft: number = 1.10;
  @State hdrHighlightDraft: number = 2.30;
  @State hdrInfoMask: number = 0;
  @State hdrInfoPeak: number = 0;
  @State hdrInfoSdr: number = 0;
  @State hdrInfoHeadroom: number = 1;
  @State hdrTestOn: boolean = false;
  @State lutStrengthDraft: number = 1.0;
  @State lutStatus: string = '';
  @State importingLut: boolean = false;
  @Prop focusGroup: string = '';
  @Prop @Watch('onFocusTick') focusTick: number = 0;
  gameVersion: string = '1.9.0';
  inGame: boolean = false;
  onApply: () => void = () => {};   // apply and restart the game
  onHotApply: () => void = () => {}; // save + apply without restarting
  onClose?: () => void;
  onChanged: () => void = () => {};
  private baseline: Map<string, string> = new Map<string, string>();

  aboutToAppear(): void {
    this.baseline.clear();
    this.settings.values.forEach((v: string, k: string) => { this.baseline.set(k, v); });
    if (this.focusGroup.length > 0) this.group = this.focusGroup;
    this.refreshSeed();
    this.refreshXeg();
    this.refreshLut();
    this.refreshSoc();
    this.refreshLoadTest();
    this.capNotice = capabilityClampNotice();
    this.lutStrengthDraft = Math.max(0, Math.min(1, Number(this.settings.get('lut_strength')) || 1.0));
  }

  private onFocusTick(): void {
    if (this.focusGroup.length > 0) {
      this.group = this.focusGroup;
      this.refreshSeed();
      if (this.group === '诊断') this.refreshDiag();
    }
  }

  private refreshSoc(): void {
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      this.soc = loadSocStats(context.filesDir);
    } catch (e) {
      // (keep the last topology)
    }
  }

  private refreshLoadTest(): void {
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      this.loadTest = loadLoadTestStats(context.filesDir);
    } catch (e) {
      // (keep the last load-test result)
    }
  }

  private refreshDiag(): void {
    this.refreshSeed();
    this.refreshXeg();
    this.refreshSoc();
    this.refreshLoadTest();
    this.capNotice = capabilityClampNotice();
  }

  private startLoadTest(seconds: number): void {
    try {
      const ok = botw.startLoadTest(seconds);
      if (ok) {
        this.loadTestStatus = '已开始：前 3 秒为预热，随后采样 ' + seconds + ' 秒。请关闭设置页并保持游戏画面运行（建议在同一场景内持续移动/转视角）；结束后回到本页点“刷新结果”。';
        this.getUIContext().getPromptAction().showToast({ message: '负载测试已开始（' + seconds + ' 秒）' });
      } else {
        this.loadTestStatus = '未开始：负载测试需要在游戏运行中使用（请先进入游戏，再打开游戏内设置→诊断）。';
        this.getUIContext().getPromptAction().showToast({ message: '请先进入游戏再开始负载测试' });
      }
    } catch (e) {
      this.loadTestStatus = '启动失败：' + ((e as Error).message ?? String(e));
    }
  }

  // Empty string: choice is selectable. Non-empty: why this choice is unavailable on the current device/state.
  private choiceDisabled(o: SettingOption, c: Choice): string {
    if (o.key === 'hdr' && displayHdrKnown()) {
      const mask = displayHdrMask();
      if (c.value === 'hdr10' && (mask & 1) === 0) return '本机屏幕未上报 HDR10 支持';
      if (c.value === 'vivid' && (mask & 2) === 0) return (mask & 1) !== 0 ? '本机屏幕不支持 HDR Vivid（可改选 HDR10）' : '本机屏幕未上报 HDR Vivid 支持';
    }
    if (this.xeg.present) {
      if (o.key === 'upscaler' && c.value === 'harmony' && !xegSpatialReady(this.xeg))
        return '本机探测不支持 XEngine 空域超分（自动回退 SGSR 1）';
      if (o.key === 'frame_gen' && c.value === 'on' && !xegFrameGenReady(this.xeg))
        return '本机探测不支持 HMS 超级插帧（保持关闭）';
      if (o.key === 'raytracing' && c.value === 'on' && !xegRayTracingReady(this.xeg))
        return '本机未通过 Vulkan 硬件光追探测（保持关闭）';
    }
    // 画质预览 gate: 4K, supersampling, anisotropic filtering and texture sharpness are locked unless the top-bar
    // 「画质预览」 showcase mode is on.
    if (this.version >= 0 && this.settings.get('quality_preview') !== 'on') {
      if ((o.key === 'resolution' || o.key === 'output') && c.value === '2160')
        return '需先在右侧顶栏开启「画质预览」';
      if (o.key === 'supersample' && c.value !== '100')
        return '需先在右侧顶栏开启「画质预览」';
      if (o.key === 'anisotropy' && c.value !== 'off')
        return '需先在右侧顶栏开启「画质预览」';
      if (o.key === 'texture_lod' && c.value !== 'default')
        return '需先在右侧顶栏开启「画质预览」';
    }
    return '';
  }

  private affinityLine(): string {
    const prof = this.settings.get('cpu_affinity');
    return '当前设置档位：' + prof + ' · 上次运行记录：' + this.soc.profile +
      ' · 实际生效：' + (this.soc.effective ? '是' : '否') +
      (this.soc.affinitySupported ? '' : '（本机拓扑不足 2 丛集，绑核自动不生效）');
  }

  // Phones only show the output choices that matter on a handheld screen: full-screen native, 1/2 native, 4K preview.
  private choicesFor(o: SettingOption): Choice[] {
    if (o.key === 'output' && isPhoneDevice()) {
      return o.choices.filter((c: Choice) => phoneOutputAllowed(c.value));
    }
    return o.choices;
  }

  private disabledReasons(o: SettingOption): string {
    const out: string[] = [];
    const choices = this.choicesFor(o);
    for (let i = 0; i < choices.length; i++) {
      const r = this.choiceDisabled(o, choices[i]);
      if (r.length > 0 && out.indexOf(r) < 0) out.push(r);
    }
    return out.join('；');
  }

  private refreshSeed(): void {
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      this.seed = loadSeedStats(context.filesDir, false);
      this.seedRt = loadSeedStats(context.filesDir, true);
    } catch (e) {
      // (keep the last shown stats)
    }
  }

  private seedModeRt(): boolean {
    return this.settings.get('raytracing') === 'on';
  }

  private refreshXeg(): void {
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      this.xeg = loadXegStats(context.filesDir);
    } catch (e) {
      // (keep the last shown probe)
    }
  }

  private yn(v: boolean): string {
    return v ? '支持' : '不支持';
  }

  private seedPct(rt: boolean = false): number {
    const s = rt ? this.seedRt : this.seed;
    return Math.min(100, Math.round(s.count * 100 / Math.max(1, s.maxCap)));
  }

  private fmtUses(n: number): string {
    if (n >= 100000000) return (n / 100000000).toFixed(1) + ' 亿';
    if (n >= 10000) return (n / 10000).toFixed(1) + ' 万';
    return String(n);
  }

  // Options changed since this panel was opened that cannot be hot-applied (reads "需要重启游戏" beside the title).
  private changedRestartTitles(): string[] {
    const out: string[] = [];
    if (!this.inGame || this.version < 0) return out;
    for (const o of OPTIONS) {
      if (!settingNeedsRestart(o.key) || !optionShown(o, this.settings, this.gameVersion)) continue;
      const base = this.baseline.get(o.key) ?? o.fallback;
      const cur = this.settings.get(o.key);
      if (cur === base) continue;
      // Turning RayTrace OFF is live (hotapply.c -> ohos_rt_set_requested(false)); only enabling needs a restart.
      if (o.key === 'raytracing' && base === 'on' && cur === 'off') continue;
      out.push(o.title);
    }
    return out;
  }

  private restartTag(o: SettingOption): boolean {
    if (o.key === 'raytracing' && this.settings.get('raytracing') === 'off') return false;
    return this.inGame && this.version >= 0 && settingNeedsRestart(o.key);
  }

  private pick(key: string, value: string): void {
    this.settings.set(key, value);
    if (key === 'cheats' && value !== 'on' && this.group === '作弊') this.group = '操作';
    this.version++;
    this.onChanged();
  }

  private previewOn(): boolean {
    return this.version >= 0 && this.settings.qualityPreviewOn();
  }

  private rayTraceOn(): boolean {
    return this.version >= 0 && this.settings.get('raytracing') === 'on';
  }

  // Top-bar RayTrace switch: ON -> OFF is applied immediately in a running game (hotapply.c disables all RT GPU
  // hooks on the next frame, perf overlay flips to OFF); OFF -> ON asks to restart so RT pipelines and the RT
  // pipeline-seed namespace are rebuilt cleanly at startup.
  private tapRayTrace(): void {
    if (this.rayTraceOn()) {
      this.pendingPreset = '';
      this.settings.set('raytracing', 'off');
      this.version++;
      this.onChanged();
      if (this.inGame) {
        this.onHotApply();
      } else {
        this.getUIContext().getPromptAction().showToast({ message: 'RayTrace 已关闭，进入游戏时不启用' });
      }
      return;
    }
    if (this.xeg.present && !xegRayTracingReady(this.xeg)) {
      this.getUIContext().getPromptAction().showToast({ message: '本机未通过 Vulkan 硬件光追探测，无法开启 RayTrace' });
      return;
    }
    if (this.inGame) {
      this.getUIContext().showAlertDialog({
        title: '开启 RayTrace？',
        message: '开启光追会捕获 G-buffer 并执行 RTAO / RT 阴影，帧率会明显下降。将立即保存并重启游戏，以重建 RT 管线并切换到 RT 专用种子命名空间。',
        primaryButton: { value: '取消', action: () => {} },
        secondaryButton: { value: '开启并重启游戏', action: () => {
          this.pendingPreset = '';
          this.settings.set('raytracing', 'on');
          this.version++;
          this.onChanged();
          this.onApply();
        } }
      });
    } else {
      this.pendingPreset = '';
      this.settings.set('raytracing', 'on');
      this.version++;
      this.onChanged();
      this.getUIContext().getPromptAction().showToast({ message: 'RayTrace 已开启，进入游戏时生效' });
    }
  }

  // The top-bar 「画质预览」 card is a one-click all-features showcase mode. Enabling always goes through a warning
  // dialog; disabling restores the snapshot taken before it was enabled (or the safe profile for legacy configs).
  private tapQualityPreview(): void {
    if (this.previewOn()) {
      this.getUIContext().showAlertDialog({
        title: '关闭「画质预览」？',
        message: '将退出画质预览并恢复启用前的画质设置；没有备份时回退安全档（渲染 1440p、输出自动、超采样 100%、各向异性关、纹理锐度默认，并恢复普通超分/关闭光追与超级插帧等）。',
        primaryButton: { value: '取消', action: () => {} },
        secondaryButton: { value: '关闭画质预览', action: () => {
          this.pendingPreset = '';
          this.settings.disableQualityPreview();
          this.version++;
          this.onChanged();
        } }
      });
      return;
    }
    this.getUIContext().showAlertDialog({
      title: '启用「画质预览」？',
      message: '启用全部最高画质特性：4K 渲染/输出、200% 超采样、全部特效、锐化 100、鸿蒙超分、光追、插帧、HDR Vivid、16x 各向异性与极致纹理锐度。\n\n⚠ 仅用于展示鸿蒙极限画质：帧率感人、无性能保证，可能卡顿/发热/闪退。\n⚠ 麒麟 9030 以下没有光追，可能无法运行。\n光追/插帧/HDR/各向异性/纹理锐度需重启。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '启用全部特性', action: () => {
        this.pendingPreset = '';
        this.settings.enableQualityPreview();
        this.version++;
        this.onChanged();
        this.getUIContext().getPromptAction().showToast({ message: '已启用画质预览（全部特性）' });
      } }
    });
  }

  private cheatsOn(): boolean {
    return this.version >= 0 && this.settings.get('cheats') === 'on';
  }

  private presetPending(p: Preset): boolean {
    return this.pendingPreset === p.name;
  }

  private confirmPreset(): void {
    const p = PRESETS.find((x: Preset) => x.name === this.pendingPreset);
    if (p !== undefined) {
      this.settings.applyPreset(p);
      this.version++;
      this.onChanged();
    }
    this.pendingPreset = '';
  }

  // number options: the slider works in hundredths so its whole range is 0.01 steps; the stored value is 2dp text
  private numText(o: SettingOption): string {
    return this.numKey === o.key ? this.numDraft : this.settings.get(o.key);
  }

  private numSlider(o: SettingOption): number {
    const n = Number(this.numText(o));
    return isNaN(n) ? Number(o.fallback) * 100 : Math.min(o.sliderMax, Math.max(o.min, n)) * 100;
  }

  private commitNumber(o: SettingOption): void {
    if (this.numKey !== o.key) return;
    const v = numberValue(o, this.numDraft);
    this.numKey = '';
    this.numDraft = '';
    this.pick(o.key, v);
  }

  // reads version (bumped by every pick) so the cards' ForEach runs again when a value another card depends on changes
  private shown(g: string): SettingOption[] {
    return OPTIONS.filter((o: SettingOption) => o.group === g && this.version >= 0 &&
      optionShown(o, this.settings, this.gameVersion));
  }

  private groups(): string[] {
    return GROUPS.filter((g: string) => g === '作弊' ? this.cheatsOn() : this.shown(g).length > 0);
  }

  private current(): string {
    return this.version >= 0 ? this.settings.matchingPreset(this.gameVersion) : '';
  }

  @Builder
  private presetCard(p: Preset) {
    Column() {
      Row() {
        Image(badge(presetBadge(p.name))).width(24).height(24).margin({ right: 6 })
        Text(p.name).fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        if (this.current() === p.name) {
          Text('当前').fontSize(10).fontWeight(FontWeight.Bold).fontColor('#0B1118').backgroundColor(GameProfile.accent)
            .borderRadius(6).padding({ left: 6, right: 6, top: 1, bottom: 1 })
        } else if (this.presetPending(p)) {
          Text('待确认').fontSize(10).fontWeight(FontWeight.Bold).fontColor('#0B1118').backgroundColor(GameProfile.accent2)
            .borderRadius(6).padding({ left: 6, right: 6, top: 1, bottom: 1 })
        }
      }.width('100%')
      Text(p.caption).fontSize(10).fontColor(Ui.text3).maxLines(this.wide ? 1 : 2).margin({ top: 4 })
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width(172)
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 9, bottom: 9 })
    .margin({ right: 8 })
    .borderRadius({ topLeft: 16, bottomRight: 16, topRight: 6, bottomLeft: 6 })
    .backgroundColor(this.current() === p.name ? alpha(GameProfile.accent, 0.16) :
      this.presetPending(p) ? alpha(GameProfile.accent2, 0.12) : Ui.card2)
    .border({ width: this.current() === p.name || this.presetPending(p) ? 1.5 : 1,
      color: this.current() === p.name ? GameProfile.accent : this.presetPending(p) ? GameProfile.accent2 : Ui.line })
    .onClick(() => {
      if (this.current() === p.name) {
        this.pendingPreset = '';
      } else {
        this.pendingPreset = this.pendingPreset === p.name ? '' : p.name;
      }
    })
  }

  @Builder
  private rayTraceCard() {
    Column() {
      Row() {
        Image(badge('layers')).width(20).height(20).margin({ right: 5 })
        Text('RayTrace').fontSize(13).fontWeight(FontWeight.Bolder).fontColor(Ui.text).maxLines(1)
      }.width('100%').justifyContent(FlexAlign.Center)
      Text(this.rayTraceOn() ? '当前 · 开' : '关').fontSize(10).fontWeight(FontWeight.Bold)
        .fontColor(this.rayTraceOn() ? '#8DFF9C' : Ui.text3).margin({ top: 4 }).maxLines(1)
    }
    .width(104)
    .alignItems(HorizontalAlign.Center)
    .padding({ left: 8, right: 8, top: 9, bottom: 9 })
    .margin({ left: 8 })
    .borderRadius({ topLeft: 16, bottomRight: 16, topRight: 6, bottomLeft: 6 })
    .backgroundColor(this.rayTraceOn() ? alpha('#6FE08C', 0.16) : Ui.card2)
    .border({ width: this.rayTraceOn() ? 1.5 : 1, color: this.rayTraceOn() ? '#6FE08C' : Ui.line })
    .onClick(() => { this.tapRayTrace(); })
  }

  @Builder
  private previewCard() {
    Column() {
      Row() {
        Image(badge('sparkle')).width(20).height(20).margin({ right: 5 })
        Text('画质预览').fontSize(13).fontWeight(FontWeight.Bolder).fontColor(Ui.text).maxLines(1)
      }.width('100%').justifyContent(FlexAlign.Center)
      Text(this.previewOn() ? '当前 · 全部特性' : '全部特性').fontSize(10).fontWeight(FontWeight.Bold)
        .fontColor(this.previewOn() ? GameProfile.accent : Ui.warn).margin({ top: 4 }).maxLines(1)
    }
    .width(104)
    .alignItems(HorizontalAlign.Center)
    .padding({ left: 8, right: 8, top: 9, bottom: 9 })
    .margin({ left: 8 })
    .borderRadius({ topLeft: 16, bottomRight: 16, topRight: 6, bottomLeft: 6 })
    .backgroundColor(this.previewOn() ? alpha(Ui.warn, 0.16) : alpha(GameProfile.accent2, 0.10))
    .border({ width: this.previewOn() ? 1.5 : 1, color: this.previewOn() ? Ui.warn : alpha(GameProfile.accent2, 0.75) })
    .onClick(() => { this.tapQualityPreview(); })
  }

  @Builder
  private groupButton(g: string, vertical: boolean) {
    Row() {
      Image(badge(groupBadge(g))).width(21).height(21).margin({ right: 6 }).opacity(this.group === g ? 1 : 0.6)
      Text(g).fontSize(13).fontWeight(this.group === g ? FontWeight.Bolder : FontWeight.Medium)
        .fontColor(this.group === g ? Ui.text : Ui.text2)
    }
    .width(vertical ? '100%' : undefined)
    .padding({ left: 8, right: 10, top: 6, bottom: 6 })
    .margin(vertical ? { bottom: 6 } : { right: 4 })
    .borderRadius(14)
    .backgroundColor(this.group === g ? alpha(GameProfile.accent, 0.2) : Color.Transparent)
    .border({ width: this.group === g ? 1 : 0, color: alpha(GameProfile.accent, 0.8) })
    .onClick(() => {
      this.group = g;
      if (g !== '画面') this.hdrCalOpen = false;
      if (g === '诊断') this.refreshDiag();
    })
  }

  @Builder
  private choicePill(o: SettingOption, c: Choice) {
    Text(c.label)
      .fontSize(13)
      .fontWeight(this.version >= 0 && this.settings.get(o.key) === c.value ? FontWeight.Bolder : FontWeight.Medium)
      .fontColor(this.version >= 0 && this.settings.get(o.key) === c.value ? '#0B1118' : Ui.text2)
      .backgroundColor(this.version >= 0 && this.settings.get(o.key) === c.value ? GameProfile.accent : '#222C3E')
      .borderRadius({ topLeft: 10, bottomRight: 10, topRight: 4, bottomLeft: 4 })
      .padding({ left: 13, right: 13, top: 7, bottom: 7 })
      .margin({ right: 8, bottom: 8 })
      .opacity(this.choiceDisabled(o, c).length > 0 ? 0.32 : 1)
      .onClick(() => {
        if (this.choiceDisabled(o, c).length === 0) this.pick(o.key, c.value);
      })
  }

  @Builder
  private optionTitle(o: SettingOption) {
    Row() {
      Text(o.title).fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
      Blank()
      if (this.restartTag(o)) {
        Text('需要重启游戏').fontSize(10).fontWeight(FontWeight.Bold).fontColor(Ui.warn)
          .backgroundColor(alpha(Ui.warn, 0.14)).borderRadius(6).padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .margin({ left: 8 })
      }
    }.width('100%').margin({ bottom: 8 })
  }

  @Builder
  private optionCard(o: SettingOption) {
    Column() {
      this.optionTitle(o)
      Flex({ wrap: FlexWrap.Wrap }) {
        ForEach(this.choicesFor(o), (c: Choice) => { this.choicePill(o, c) }, (c: Choice) => o.key + c.value)
      }
      if (this.disabledReasons(o).length > 0) {
        Text('部分选项不可用：' + this.disabledReasons(o)).fontSize(11).fontColor(Ui.warn).lineHeight(17).margin({ bottom: 6 })
      }
      if (o.note.length > 0) {
        Text(o.note).fontSize(11).fontColor(Ui.text3)
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  // A number option: title, the value, a slider (0.01 steps) and a box to type any value into (Enter or leaving the box
  // commits it). Dragging only touches the draft, so settings.json and env.txt are written once, on release.
  @Builder
  private numberCard(o: SettingOption) {
    Column() {
      Row() {
        Text(o.title).fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        if (this.restartTag(o)) {
          Text('需要重启游戏').fontSize(10).fontWeight(FontWeight.Bold).fontColor(Ui.warn)
            .backgroundColor(alpha(Ui.warn, 0.14)).borderRadius(6).padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .margin({ left: 8 })
        }
        Blank()
        Text(this.numText(o) + o.unit).fontSize(16).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent)
      }.width('100%')
      Row() {
        Slider({
          value: this.numSlider(o),
          min: o.min * 100,
          max: o.sliderMax * 100,
          step: 1,
          style: SliderStyle.OutSet
        })
          .layoutWeight(1)
          .selectedColor(GameProfile.accent)
          .trackThickness(4)
          .onChange((v: number, mode: SliderChangeMode) => {
            this.numKey = o.key;
            this.numDraft = (v / 100).toFixed(2);
            if (mode === SliderChangeMode.End || mode === SliderChangeMode.Click) this.commitNumber(o);
          })
        TextInput({ text: this.numText(o), placeholder: o.fallback })
          .type(InputType.NUMBER_DECIMAL)
          .width(78)
          .height(34)
          .fontSize(14)
          .fontColor(Ui.text)
          .textAlign(TextAlign.Center)
          .backgroundColor('#222C3E')
          .borderRadius(8)
          .margin({ left: 10 })
          .onChange((v: string) => {
            this.numKey = o.key;
            this.numDraft = v;
          })
          .onSubmit(() => this.commitNumber(o))
          .onBlur(() => this.commitNumber(o))
      }.width('100%').margin({ top: 6 })
      if (o.note.length > 0) {
        Text(o.note).fontSize(11).fontColor(Ui.text3).margin({ top: 6 })
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  @Builder
  private cheatPage() {
    Column() {
      Text('作弊器').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text).margin({ bottom: 8 })
      Text('具体作弊内容先留白，阶段三接入（物品、生命、耐力、时间等）。')
        .fontSize(13).fontColor(Ui.text2).lineHeight(20)
      Text('开启「开启作弊」后，游戏内下拉菜单第三排中间、视角操作后会出现「作弊器」快捷按钮，可直接打开本页；启动页「存档」页也会出现「存档修改」入口（阶段三接入）。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18).margin({ top: 8 })
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 12, bottom: 12 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  private confirmDiagExport(): void {
    if (this.exportingDiag) return;
    this.getUIContext().showAlertDialog({
      title: '导出诊断包？',
      message: '诊断包含存档：将打包运行日志、设置/启动配置、崩溃记录，以及 files/save 下的全部存档。确认导出后将弹出系统保存位置选择。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '导出（诊断包含存档）', action: () => { this.exportDiag(); } }
    });
  }

  private async exportDiag(): Promise<void> {
    if (this.exportingDiag) return;
    this.exportingDiag = true;
    this.diagStatus = '正在打包日志、配置与存档…';
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const r = await exportDiagnosticPackage(context);
      this.diagStatus = (r.picked ? '已导出：' : '系统保存已取消，本地副本保留在 files/diagnostics/：') + r.name +
        '（含 ' + r.saveFiles + ' 个存档文件）';
      this.getUIContext().getPromptAction().showToast({ message: '诊断包已生成（诊断包含存档）' });
    } catch (e) {
      this.diagStatus = '导出失败：' + ((e as Error).message ?? String(e));
      this.getUIContext().getPromptAction().showToast({ message: '诊断包导出失败' });
    }
    this.exportingDiag = false;
  }

  private confirmSeedExport(): void {
    if (this.exportingSeed) return;
    this.refreshSeed();
    const rt = this.seedModeRt();
    const s = rt ? this.seedRt : this.seed;
    if (s.count <= 0 || !s.seedReady) {
      this.getUIContext().showAlertDialog({
        title: rt ? '还没有可导出的光追种子' : '还没有可导出的种子',
        message: rt
          ? '先开启「光线追踪」与「管线预热」，重启游戏并正常游玩（建议完整通关或多次游玩）后回到启动页；光追与非光追的管线清单完全分开统计，之后再来这里导出。'
          : '先进入游戏正常游玩（建议完整通关或多次游玩）并回到启动页，游戏会自动记录用到的图形管线并生成种子；之后再来这里导出。',
        primaryButton: { value: '知道了', action: () => {} }
      });
      return;
    }
    this.getUIContext().showAlertDialog({
      title: rt ? '导出光追预编译种子？' : '导出非光追预编译种子？',
      message: '当前「光线追踪」开关为「' + (rt ? '开' : '关') + '」，将导出 ' +
        (rt ? 'cache/pipeline-seed-rt.bin（RT 命名空间）' : 'cache/pipeline-seed.bin（非光追命名空间）') +
        ' 并保存为 .bws 文件。\n\nRT 与非光追的清单/统计/种子完全分开，文件头带 rt_mode 标记，导入时按标记自动分流，不会互相污染统计与容量。\n建议在完整通关或多次游玩后再导出；种子只含图形管线描述和触发次数，不含存档、账号或设备信息。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '导出种子', action: () => { this.exportSeed(rt); } }
    });
  }

  private async exportSeed(rt: boolean): Promise<void> {
    if (this.exportingSeed) return;
    this.exportingSeed = true;
    this.seedStatus = '正在导出' + (rt ? '光追' : '非光追') + '预编译种子…';
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const r = await exportPipelineSeed(context, rt);
      const s = rt ? this.seedRt : this.seed;
      const kb = Math.max(1, Math.round(r.bytes / 1024));
      this.seedStatus = (r.picked ? '已导出：' : '系统保存已取消，本地副本在 files/seed-exports/：') + r.name +
        '（' + s.count + ' 条，' + kb + ' KB）';
      this.getUIContext().getPromptAction().showToast({ message: r.picked ? '预编译种子已导出' : '种子已生成（本地副本已保留）' });
      this.refreshSeed();
    } catch (e) {
      this.seedStatus = '导出失败：' + ((e as Error).message ?? String(e));
      this.getUIContext().getPromptAction().showToast({ message: '种子导出失败' });
    }
    this.exportingSeed = false;
  }

  private importResultLine(s: SeedStats): string {
    const tag = s.rt ? '光追' : '非光追';
    if (s.importPending) return tag + '：已选好导入文件，等待下次以对应模式启动游戏后生效';
    const r = s.importResult;
    if (r === 'ok') {
      return tag + '：上次导入完成，新增 ' + s.importAdded + ' 条，重复/合并 ' + s.importDuplicates +
        ' 条，当前共 ' + s.importTotal + ' 条。';
    }
    if (r === 'unsupported') return tag + '：上次导入未应用，种子版本、游戏版本或图形特性（vk_flags）与当前不匹配。';
    if (r === 'mode_mismatch') return tag + '：上次导入未应用，rt 模式不匹配（未混入另一套统计）。';
    if (r === 'invalid') return tag + '：上次导入失败，种子文件损坏或不是有效的 .bws 种子。';
    if (r === 'io') return tag + '：上次导入失败，读取种子文件出错，请重新选择。';
    return '';
  }

  private seedImportSummary(): string {
    const a = this.importResultLine(this.seed);
    const b = this.importResultLine(this.seedRt);
    return (a.length > 0 ? a : '') + (a.length > 0 && b.length > 0 ? '\n' : '') + (b.length > 0 ? b : '');
  }

  private confirmSeedImport(): void {
    if (this.importingSeed) return;
    this.getUIContext().showAlertDialog({
      title: '导入预编译种子？',
      message: '从 QQ 群、网盘等处得到的 .bws 种子文件会先读取文件头的 rt_mode 标记：非光追种子进入非光追导入队列，光追种子进入光追导入队列，不会互相污染统计与容量；对应模式下次启动游戏时自动合并生效。\n\n' +
        '本机已有记录与触发次数会保留；只读取图形管线描述，不包含存档、账号或设备信息，也不会改动存档。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '选择 .bws 文件', action: () => { this.importSeed(); } }
    });
  }

  private async importSeed(): Promise<void> {
    if (this.importingSeed) return;
    this.importingSeed = true;
    this.seedStatus = '正在读取种子文件…';
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const r = await importPipelineSeed(context);
      if (r.picked) {
        const kb = Math.max(1, Math.round(r.bytes / 1024));
        this.seedStatus = '已选择' + (r.rt ? '光追' : '非光追') + '种子（' + kb + ' KB），下次以对应模式启动游戏时自动合并。';
        this.getUIContext().getPromptAction().showToast({ message: '已导入种子，下次启动对应模式生效' });
      } else {
        this.seedStatus = '已取消选择，本机种子未改动。';
      }
      this.refreshSeed();
    } catch (e) {
      this.seedStatus = '导入失败：' + ((e as Error).message ?? String(e));
      this.getUIContext().getPromptAction().showToast({ message: '种子导入失败' });
    }
    this.importingSeed = false;
  }

  @Builder
  private seedCard() {
    Column() {
      Row() {
        Text('预编译种子（管线清单）').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        Text('刷新进度').fontSize(11).fontColor(GameProfile.accent).onClick(() => { this.refreshSeed(); })
      }.width('100%')
      Text('自动记录游玩中用到的图形管线；导出的种子可让其他玩家在手机端提前预编译，减少首次进世界时的卡顿与角色隐身。也支持导入社区分享的 .bws 种子合并到本机清单。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18).margin({ top: 4 })
      if (this.seed.count > 0 || this.seedRt.count > 0) {
        Row() {
          Column() {
            Text(this.seedModeRt() ? '当前模式：光追（RT 独立命名空间）' : '当前模式：非光追（原命名空间）')
              .fontSize(10).fontColor(this.seedModeRt() ? '#7CE0A8' : Ui.text3)
            Text('非光追  ' + this.seed.count + ' 条 · 累计触发 ' + this.fmtUses(this.seed.usesTotal) + ' 次')
              .fontSize(12).fontColor(Ui.text).margin({ top: 6 })
            Text('本次新收集 ' + this.seed.sessionNew + ' 条 · 再次命中 ' + this.seed.sessionHits + ' 条')
              .fontSize(10).fontColor(Ui.text3).margin({ top: 3 })
            Stack({ alignContent: Alignment.Start }) {
              Row().width('100%').height(6).borderRadius(3).backgroundColor('#263245')
              Row().width(Math.max(2, this.seedPct(false)) + '%').height(6).borderRadius(3).backgroundColor(GameProfile.accent)
            }.width('100%').height(6).margin({ top: 5 })
            Text('收集进度：' + this.seed.count + ' / ' + this.seed.maxCap + ' 条（' + this.seedPct(false) + '%）' +
              (this.seed.cap > 0 && this.seed.cap < this.seed.maxCap ? ' · 当前上限 ' + this.seed.cap + ' 条' : ''))
              .fontSize(10).fontColor(Ui.text2).margin({ top: 3 })
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)
          Column() {
            Text('光追（RayTrace）')
              .fontSize(10).fontColor('#7CE0A8')
            Text('光追  ' + this.seedRt.count + ' 条 · 累计触发 ' + this.fmtUses(this.seedRt.usesTotal) + ' 次')
              .fontSize(12).fontColor(Ui.text).margin({ top: 6 })
            Text('本次新收集 ' + this.seedRt.sessionNew + ' 条 · 再次命中 ' + this.seedRt.sessionHits + ' 条')
              .fontSize(10).fontColor(Ui.text3).margin({ top: 3 })
            Stack({ alignContent: Alignment.Start }) {
              Row().width('100%').height(6).borderRadius(3).backgroundColor('#263245')
              Row().width(Math.max(2, this.seedPct(true)) + '%').height(6).borderRadius(3).backgroundColor('#7CE0A8')
            }.width('100%').height(6).margin({ top: 5 })
            Text('收集进度：' + this.seedRt.count + ' / ' + this.seedRt.maxCap + ' 条（' + this.seedPct(true) + '%）')
              .fontSize(10).fontColor(Ui.text2).margin({ top: 3 })
          }.alignItems(HorizontalAlign.Start).layoutWeight(1).margin({ left: 12 })
        }.width('100%').margin({ top: 10 })
      } else {
        Text('还没有收集记录（非光追与光追均未收集）。进入游戏正常游玩会自动记录；建议完整通关或多次游玩后再导出。')
          .fontSize(12).fontColor(Ui.text2).lineHeight(18).margin({ top: 10 })
      }
      Text('RT 与非光追的管线清单、预热列表、种子与统计完全分开（RT 用 pipeline-*-rt 文件），互不污染；切换光追开关后需重启游戏，导出按当前光追开关对应的命名空间。')
        .fontSize(10).fontColor(Ui.text3).lineHeight(16).margin({ top: 6 })
      Text('提醒：尽量在完整通关或多次游玩后再导出，种子会更全面。导出文件仅含图形管线描述与触发次数，不含存档、账号或设备信息；欢迎通过 QQ 群等渠道发给作者，帮助其他玩家提升首次体验。')
        .fontSize(11).fontColor(Ui.warn).lineHeight(18).margin({ top: 8 })
      Row() {
        GameButton({
          label: this.exportingSeed ? '正在导出…' : '导出预编译种子（.bws）',
          badgeName: 'export',
          primary: true,
          active: !this.exportingSeed,
          onTap: () => { this.confirmSeedExport(); }
        })
      }.width('100%').margin({ top: 10 })
      Row() {
        GameButton({
          label: this.importingSeed ? '正在读取…' : '导入社区种子（.bws）',
          badgeName: 'check',
          primary: false,
          active: !this.importingSeed,
          onTap: () => { this.confirmSeedImport(); }
        })
      }.width('100%').margin({ top: 8 })
      if (this.seedStatus.length > 0) {
        Text(this.seedStatus).fontSize(11).fontColor(Ui.text2).margin({ top: 8 })
      }
      if (this.seedImportSummary().length > 0) {
        Text(this.seedImportSummary()).fontSize(11).fontColor(Ui.text2).lineHeight(17).margin({ top: 4 })
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  @Builder
  private socCard() {
    Column() {
      Row() {
        Text('SoC / CPU 拓扑与绑核').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        Text('刷新拓扑').fontSize(11).fontColor(GameProfile.accent).onClick(() => { this.refreshSoc(); })
      }.width('100%')
      Text('运行时只读读取 sysfs/procfs 生成 cache/soc-topology.txt；绑核掩码按本机实时丛集动态计算，不写死核号。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18).margin({ top: 4 })
      Text(this.soc.summary()).fontSize(12).fontColor(Ui.text2).lineHeight(19).margin({ top: 8 })
      if (this.soc.present) {
        Text(this.affinityLine())
          .fontSize(11).fontColor(this.soc.profile !== 'off' && !this.soc.effective ? Ui.warn : Ui.text2)
          .lineHeight(17).margin({ top: 6 })
      }
      if (this.capNotice.length > 0) {
        Text('上次保存的跨设备能力回退：' + this.capNotice).fontSize(11).fontColor(Ui.warn).lineHeight(17).margin({ top: 6 })
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  @Builder
  private loadTestCard() {
    Column() {
      Row() {
        Text('负载测试（帧时间采样）').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        Text('刷新结果').fontSize(11).fontColor(GameProfile.accent).onClick(() => {
          this.refreshLoadTest();
          this.loadTestStatus = '';
        })
      }.width('100%')
      Text('进入游戏并停在同一场景后点开始：前 3 秒预热不计入，随后采样指定秒数，输出平均帧率、平均/95%/99% 帧时间与 1% Low，结果写入 cache/load-test.txt（诊断包会一并导出）。建议每个档位/配置在相同路线（如初始台地跑动+转视角）测试，并等待机身冷却后再测下一轮。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18).margin({ top: 4 })
      Row() {
        GameButton({ label: '30 秒', badgeName: 'play', primary: false, onTap: () => { this.startLoadTest(30); } })
        GameButton({ label: '60 秒', badgeName: 'play', primary: true, onTap: () => { this.startLoadTest(60); } })
          .margin({ left: 6 })
        GameButton({ label: '120 秒', badgeName: 'play', primary: false, onTap: () => { this.startLoadTest(120); } })
          .margin({ left: 6 })
      }.width('100%').margin({ top: 10 })
      if (this.loadTestStatus.length > 0) {
        Text(this.loadTestStatus).fontSize(11).fontColor(Ui.text2).lineHeight(17).margin({ top: 8 })
      }
      if (this.loadTest.present) {
        Text('最近结果：' + this.loadTest.status + ' · ' + this.loadTest.sampledSeconds.toFixed(1) + ' 秒 / ' +
          this.loadTest.frames + ' 帧 · ' + this.loadTest.timestamp)
          .fontSize(11).fontColor(Ui.text3).lineHeight(17).margin({ top: 8 })
        Text('平均 ' + this.loadTest.fpsAvg.toFixed(1) + ' fps · 帧时间 ' + this.loadTest.frametimeAvgMs.toFixed(1) +
          ' ms（P95 ' + this.loadTest.frametimeP95Ms.toFixed(1) + ' / P99 ' + this.loadTest.frametimeP99Ms.toFixed(1) +
          ' ms）· 1% Low ' + this.loadTest.low1Fps.toFixed(1) + ' fps')
          .fontSize(13).fontColor(Ui.text).lineHeight(20).margin({ top: 4 })
        Text('场景 ' + this.loadTest.sceneWidth + '×' + this.loadTest.sceneHeight + ' → 输出 ' +
          this.loadTest.outWidth + '×' + this.loadTest.outHeight + ' · 绑核档 ' + this.loadTest.affinityProfile +
          ' · 插帧状态 ' + this.loadTest.frameGenStatus + ' · HDR 模式 ' + this.loadTest.hdrMode)
          .fontSize(11).fontColor(Ui.text2).lineHeight(17).margin({ top: 2 })
      } else {
        Text('还没有负载测试结果。进入游戏后打开本页点击上方按钮开始。')
          .fontSize(12).fontColor(Ui.text2).lineHeight(18).margin({ top: 8 })
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  @Builder
  private xegCard() {
    Column() {
      Row() {
        Text('图形能力（XEngine / 光追 / 超分）').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        Text('刷新探测').fontSize(11).fontColor(GameProfile.accent).onClick(() => { this.refreshXeg(); })
      }.width('100%')
      Text('诊断探测结果，用于确认本机能力并门控设置项：不支持的 HDR / XEngine 空域超分 / HMS 超级插帧 / 光追选项会置灰，保存配置时也会自动回退；运行时同样执行强制回退。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18).margin({ top: 4 })
      if (!this.xeg.present) {
        Text('尚未探测：启动一次游戏后，运行时会写入 cache/xeg-caps.txt，再回到这里查看。')
          .fontSize(12).fontColor(Ui.text2).lineHeight(18).margin({ top: 10 })
      } else {
        Text('XEngine 库：' + (this.xeg.libOk ? (this.xeg.symOk ? '可用' : '已加载但缺少枚举符号') : '未找到 libxengine.so') +
          ' · 扩展 ' + this.xeg.xegCount + ' 个')
          .fontSize(12).fontColor(Ui.text).margin({ top: 10 })
        Text('光追扩展：反射 ' + this.yn(this.xeg.rtReflection) + ' · 阴影/AO ' + this.yn(this.xeg.rtShadowAo) +
          ' · RTGI ' + this.yn(this.xeg.rtgi))
          .fontSize(12).fontColor(Ui.text2).margin({ top: 6 })
        Text('Vulkan 光追：ray query ' + this.yn(this.xeg.vkRayQuery) + ' · AS ' + this.yn(this.xeg.vkAccelerationStructure) +
          ' · RT 管线 ' + this.yn(this.xeg.vkRayTracingPipeline) + '（feature: ' + this.xeg.featRayQuery + '/' +
          this.xeg.featAccelerationStructure + '/' + this.xeg.featRayTracingPipeline + '）')
          .fontSize(11).fontColor(Ui.text2).lineHeight(17).margin({ top: 4 })
        Text('XEngine：空域超分 ' + this.yn(this.xeg.spatialUpscale) + ' · 神经超分 ' + this.yn(this.xeg.neuralUpscale) +
          ' · 时域超分 ' + this.yn(this.xeg.temporalUpscale) + ' · 自适应 VRS ' + this.yn(this.xeg.adaptiveVrs))
          .fontSize(12).fontColor(Ui.text2).margin({ top: 6 })
        Text('Vulkan 原生：VK_EXT_super_resolution ' + this.yn(this.xeg.vkExtSuperResolution) +
          ' · HPS 排序 ' + this.yn(this.xeg.hpsRadixSort))
          .fontSize(11).fontColor(Ui.text2).margin({ top: 4 })
        Text('门控结论：硬件光追 ' + (this.xeg.rtSupported ? '通过（占位未接入画面，rt_effective=' +
          (this.xeg.rtEffective ? '1' : '0') + '）' : '不支持/未通过') + ' · rt_status=' + this.xeg.rtStatus +
          ' · 空域超分 ' + this.yn(this.xeg.xegSpatialSupported || this.xeg.spatialUpscale) +
          ' · HMS 超级插帧 ' + this.yn(this.xeg.fgVkSupported))
          .fontSize(12).fontColor(Ui.text).lineHeight(18).margin({ top: 6 })
        Text('超级插帧（libframegeneration.so）：' + (this.xeg.fgLibOk
          ? (this.xeg.fgSymOk ? '库与接口可用（' + this.xeg.fgSymbols + '/7 符号）' : '库已加载但接口不完整（' + this.xeg.fgSymbols + '/7）')
          : '未找到库或系统不支持'))
          .fontSize(12).fontColor(Ui.text2).margin({ top: 6 })
        if (this.xeg.fgLibOk) {
          Text('插帧能力：GPU 插帧 ' + (this.xeg.fgGpuInterp === 1 ? '支持' : this.xeg.fgGpuInterp === 0 ? '不支持' : '未知') +
            ' · GPU 外推 ' + (this.xeg.fgGpuExtrap === 1 ? '支持' : this.xeg.fgGpuExtrap === 0 ? '不支持' : '未知') +
            ' · AI 插帧 ' + (this.xeg.fgAiInterp === 1 ? '支持' : this.xeg.fgAiInterp === 0 ? '不支持' : '未知'))
            .fontSize(12).fontColor(Ui.text2).margin({ top: 4 })
        }
        if (this.xeg.xegExtensions.length > 0) {
          Text('XEngine 扩展列表：' + this.xeg.xegExtensions)
            .fontSize(10).fontColor(Ui.text3).lineHeight(16).margin({ top: 6 })
        }
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  @Builder
  private diagCard() {
    Column() {
      Text('导出诊断包').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text).margin({ bottom: 8 })
      Text('把运行日志、配置、崩溃记录与 files/save 下的存档一起打包为 zip；诊断包含存档，分享给开发者前请留意个人存档隐私。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18)
      Row() {
        GameButton({
          label: this.exportingDiag ? '正在打包…' : '导出诊断包（诊断包含存档）',
          badgeName: 'check',
          primary: true,
          onTap: () => { this.confirmDiagExport(); }
        })
      }.width('100%').margin({ top: 10 })
      if (this.diagStatus.length > 0) {
        Text(this.diagStatus).fontSize(11).fontColor(Ui.text2).margin({ top: 8 })
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  private openHdrCal(): void {
    this.hdrWhiteDraft = Math.round(Number(this.settings.get('hdr_white')) || 203);
    this.hdrPeakDraft = Math.round(Number(this.settings.get('hdr_peak')) || 1000);
    this.hdrGammaDraft = Math.round((Number(this.settings.get('hdr_gamma')) || 1.10) * 100) / 100;
    this.hdrHighlightDraft = Math.round((Number(this.settings.get('hdr_highlight')) || 2.30) * 100) / 100;
    try { logDisplayHdr('hdr-cal'); } catch (e) { /* (probe best-effort) */ }
    this.hdrInfoMask = displayHdrMask();
    this.hdrInfoPeak = displayHdrPeakNits();
    this.hdrInfoSdr = displayHdrSdrNits();
    this.hdrInfoHeadroom = displayHdrMaxHeadroom();
    this.hdrTestOn = false;
    this.hdrCalOpen = true;
  }

  // Restore the HDR calibration to its documented defaults (BT.2408 203-nit paper white, 1000-nit peak, natural curve).
  private resetHdrDefaults(): void {
    this.settings.set('hdr_white', '203');
    this.settings.set('hdr_peak', '1000');
    this.settings.set('hdr_curve', 'natural');
    this.settings.set('hdr_gamma', '1.10');
    this.settings.set('hdr_highlight', '2.30');
    this.hdrWhiteDraft = 203;
    this.hdrPeakDraft = 1000;
    this.hdrGammaDraft = 1.10;
    this.hdrHighlightDraft = 2.30;
    this.version++;
    this.onChanged();
    this.getUIContext().getPromptAction().showToast({ message: '已恢复默认 203 / 1000 / 自然' });
  }

  private setHdrDraft(key: string, value: number, commit: boolean): void {
    const v = Math.round(value);
    if (key === 'hdr_white') this.hdrWhiteDraft = v; else this.hdrPeakDraft = v;
    if (commit) {
      this.pick(key, String(v));
      if (key === 'hdr_peak') {
        // Keep the highlight extension inside the new peak/paper-white headroom (max 40x).
        const mx = this.hdrHighlightMax();
        if (this.hdrHighlightDraft > mx) {
          this.hdrHighlightDraft = mx;
          this.settings.set('hdr_highlight', mx.toFixed(2));
          this.version++;
          this.onChanged();
        }
      }
    }
  }

  // Upper bound for the highlight-expansion slider: 40x cap, bounded by the selected peak / paper white so a 203-nit
  // reference white on an 8000-nit panel can actually be driven (8000 / 203 = 39.4x).
  private hdrHighlightMax(): number {
    const white = Math.max(1, Number(this.settings.get('hdr_white')) || 203);
    const peak = Math.max(100, Number(this.settings.get('hdr_peak')) || 1000);
    return Math.max(4.00, Math.min(40.00, Math.floor((peak / white) * 100) / 100));
  }

  private hdrPeakPreset(white: number, peak: number): void {
    if (white > 0) {
      this.settings.set('hdr_white', String(white));
      this.hdrWhiteDraft = white;
    }
    this.settings.set('hdr_peak', String(peak));
    this.hdrPeakDraft = peak;
    const mx = this.hdrHighlightMax();
    if (this.hdrHighlightDraft > mx) {
      this.hdrHighlightDraft = mx;
      this.settings.set('hdr_highlight', mx.toFixed(2));
    }
    this.version++;
    this.onChanged();
  }

  private hdrCurveLabel(): string {
    const c = this.settings.get('hdr_curve');
    if (c === 'vivid') return '鲜明';
    if (c === 'reference') return '标准参考';
    if (c === 'custom') return '自定义';
    return '自然（推荐）';
  }

  private hdrCurveMaxNits(): number {
    const c = this.settings.get('hdr_curve');
    if (c === 'reference') return Math.round(Number(this.settings.get('hdr_white')) || 203);
    const white = Number(this.settings.get('hdr_white')) || 203;
    const peak = Number(this.settings.get('hdr_peak')) || 1000;
    const gain = Math.max(0.1, Math.min(this.hdrHighlightDraft, peak / Math.max(1, white)));
    return Math.round(Math.min(peak, Math.max(1, white * gain)));
  }

  private applyHdrCurve(curve: string): void {
    this.settings.set('hdr_curve', curve);
    if (curve === 'natural') {
      this.settings.set('hdr_gamma', '1.10'); this.settings.set('hdr_highlight', '2.30');
    } else if (curve === 'vivid') {
      this.settings.set('hdr_gamma', '1.12'); this.settings.set('hdr_highlight', '3.20');
    } else if (curve === 'reference') {
      this.settings.set('hdr_gamma', '1.00'); this.settings.set('hdr_highlight', '1.00');
    }
    this.hdrGammaDraft = Math.round((Number(this.settings.get('hdr_gamma')) || 1.10) * 100) / 100;
    this.hdrHighlightDraft = Math.round((Number(this.settings.get('hdr_highlight')) || 2.30) * 100) / 100;
    this.version++;
    this.onChanged();
  }

  private setHdrTuneDraft(key: string, value: number, commit: boolean): void {
    const v = Math.round(value * 100) / 100;
    if (key === 'hdr_gamma') this.hdrGammaDraft = v; else this.hdrHighlightDraft = v;
    if (commit) {
      this.settings.set(key, v.toFixed(2));
      this.settings.set('hdr_curve', 'custom');
      this.version++;
      this.onChanged();
    }
  }

  private hdrFormatText(mask: number): string {
    const f: string[] = [];
    if ((mask & 1) !== 0) f.push('HDR10');
    if ((mask & 2) !== 0) f.push('HDR Vivid');
    if ((mask & 4) !== 0) f.push('HLG');
    if ((mask & 8) !== 0) f.push('AI HDR');
    return f.length > 0 ? f.join(' / ') : '未检测到（或当前版本 API 未返回）';
  }

  @Builder
  private hdrEntryCard() {
    Column() {
      Row() {
        Text('HDR 亮度调校').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        Text('曲线/白/峰值即时 · 仅 HDR 开关需重启').fontSize(10).fontWeight(FontWeight.Bold).fontColor(GameProfile.accent)
          .backgroundColor(alpha(Ui.warn, 0.14)).borderRadius(6).padding({ left: 6, right: 6, top: 2, bottom: 2 })
      }.width('100%')
      Text('进入独立调校页：查看鸿蒙检测到的屏幕 HDR 格式与峰值亮度，选择亮度曲线并调节 OOTF 伽马与高光扩展（可即时应用），另可调节参考白与峰值亮度（需重启游戏）。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18).margin({ top: 6 })
      Row() {
        GameButton({ label: '进入 HDR 亮度调校', badgeName: 'display', primary: true, onTap: () => { this.openHdrCal(); } })
      }.width('100%').margin({ top: 10 })
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  @Builder
  private hdrCalPage() {
    Column() {
        Row() {
          Text('HDR 亮度调校').fontSize(17).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
          Blank()
          GameButton({ label: '返回画面设置', onTap: () => { this.hdrCalOpen = false; } })
        }.width('100%').margin({ bottom: 8 })

        Column() {
          Text('屏幕能力（鸿蒙 display API 实测）').fontSize(14).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
          Text('支持格式：' + this.hdrFormatText(this.hdrInfoMask)).fontSize(12).fontColor(Ui.text2).margin({ top: 6 })
          Text('检测峰值亮度：' + (this.hdrInfoPeak > 0 ? this.hdrInfoPeak + ' nit' : '未取到（设备 API 未返回，按默认 1000 nit）') +
            (this.hdrInfoSdr > 0 ? ' · SDR 基线 ' + this.hdrInfoSdr + ' nit · 当前 maxHeadroom ' + this.hdrInfoHeadroom + '×' : ''))
            .fontSize(12).fontColor(Ui.text2).margin({ top: 4 })
          Text('说明：检测值来自 display.getBrightnessInfo() 的 sdrNits × maxHeadroom（API 22+）。该 API 返回的是当前/典型 headroom，通常低于厂商标称的 10% 小窗口峰值（例如标称 8000 nit 的手机这里可能只显示一两千 nit），不是屏幕真实上限。峰值滑条支持 100–10000 nit，可直接选 8000 nit 预设或按规格手动设置；HDR 开关需重启游戏后，在游戏内性能浮窗确认 HDR 状态。')
            .fontSize(11).fontColor(Ui.text3).lineHeight(17).margin({ top: 6 })
        }
        .width('100%').alignItems(HorizontalAlign.Start).padding(12).margin({ bottom: 8 })
        .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
        .backgroundColor(alpha(Ui.card2, 0.85)).border({ width: 1, color: Ui.line })

        Column() {
          Text('HDR 亮度曲线（改后点应用即时生效）').fontSize(14).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
          Text('当前：' + this.hdrCurveLabel() + '（按参考白 ' + this.settings.get('hdr_white') + ' nit、峰值 ' +
            this.settings.get('hdr_peak') + ' nit，高光最高约 ' + this.hdrCurveMaxNits() + ' nit）')
            .fontSize(12).fontColor(Ui.text2).margin({ top: 6 })
          Flex({ wrap: FlexWrap.Wrap }) {
            GameButton({ label: '自然（推荐）', primary: true, active: this.settings.get('hdr_curve') === 'natural',
              onTap: () => { this.applyHdrCurve('natural'); } }).margin({ right: 8, bottom: 8 })
            GameButton({ label: '鲜明', active: this.settings.get('hdr_curve') === 'vivid',
              onTap: () => { this.applyHdrCurve('vivid'); } }).margin({ right: 8, bottom: 8 })
            GameButton({ label: '标准参考', active: this.settings.get('hdr_curve') === 'reference',
              onTap: () => { this.applyHdrCurve('reference'); } }).margin({ right: 8, bottom: 8 })
            GameButton({ label: '自定义', active: this.settings.get('hdr_curve') === 'custom',
              onTap: () => { this.applyHdrCurve('custom'); } }).margin({ right: 8, bottom: 8 })
          }.width('100%').margin({ top: 8 })
          Text('方案参考 ITU-R BT.2446 Method B：sRGB 线性化 → OOTF 中调伽马（默认 1.10）→ 线性亮度 60% 起 Hermite 软肩扩展高光（默认 2.30×，参考白 203 nit 时约 467 nit），避免原线性映射“高光封顶在 203 nit、整体发灰”。拒绝大幅度过曝区域被抬得刺眼，可按观感选择“鲜明”或微调。')
            .fontSize(11).fontColor(Ui.text3).lineHeight(17).margin({ top: 4 })
          Row() {
            Text('中间调伽马（OOTF）').fontSize(12).fontColor(Ui.text2)
            Blank()
            Text(this.hdrGammaDraft.toFixed(2)).fontSize(15).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent)
          }.width('100%').margin({ top: 10 })
          Slider({ value: this.hdrGammaDraft, min: 0.85, max: 1.30, step: 0.01, style: SliderStyle.OutSet })
            .width('100%').selectedColor(GameProfile.accent).trackThickness(4).margin({ top: 4 })
            .onChange((v: number, mode: SliderChangeMode) => {
              this.setHdrTuneDraft('hdr_gamma', v, mode === SliderChangeMode.End || mode === SliderChangeMode.Click);
            })
          Text('低于 1.00 提亮中间调，高于 1.00 加深明暗对比；1.10 为 BT.2446 推荐值。调整后自动切到“自定义”。')
            .fontSize(11).fontColor(Ui.text3).lineHeight(17).margin({ top: 2 })
          Row() {
            Text('高光扩展上限（相对参考白）').fontSize(12).fontColor(Ui.text2)
            Blank()
            Text(this.hdrHighlightDraft.toFixed(2) + '×').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent)
          }.width('100%').margin({ top: 10 })
          Slider({ value: Math.min(this.hdrHighlightDraft, this.hdrHighlightMax()), min: 1.00,
            max: this.hdrHighlightMax(), step: 0.05, style: SliderStyle.OutSet })
            .width('100%').selectedColor(GameProfile.accent).trackThickness(4).margin({ top: 4 })
            .onChange((v: number, mode: SliderChangeMode) => {
              this.setHdrTuneDraft('hdr_highlight', v, mode === SliderChangeMode.End || mode === SliderChangeMode.Click);
            })
          Text('只影响线性高光肩部；最终内容峰值 = min(峰值上限, 参考白 × 本倍率)。1.00 等于关闭高光扩展；默认自然 2.30×（203×2.30≈467 nit）。峰值设到 8000 nit 时本滑条上限会自动放宽到 40×（203×40≈8120 nit），才能真的用到手机 10% 窗高亮；大面积画面仍接近参考白，不会整体过曝。')
            .fontSize(11).fontColor(Ui.text3).lineHeight(17).margin({ top: 2 })
        }
        .width('100%').alignItems(HorizontalAlign.Start).padding(12).margin({ bottom: 8 })
        .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
        .backgroundColor(alpha(Ui.card2, 0.85)).border({ width: 1, color: Ui.line })

        Column() {
          Row() {
            Text('参考白亮度（SDR 白 → HDR 绝对亮度）').fontSize(14).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
            Blank()
            Text(this.hdrWhiteDraft + ' nit').fontSize(16).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent)
          }.width('100%')
          Slider({ value: this.hdrWhiteDraft, min: 100, max: 600, step: 1, style: SliderStyle.OutSet })
            .width('100%').selectedColor(GameProfile.accent).trackThickness(4).margin({ top: 6 })
            .onChange((v: number, mode: SliderChangeMode) => {
              this.setHdrDraft('hdr_white', v, mode === SliderChangeMode.End || mode === SliderChangeMode.Click);
            })
          Text('默认 203 nit（BT.2408）；数值越高整体画面越亮。建议范围 150–400，屏幕峰值低时不要超过峰值。改动在点“应用（无需重启）”后即时生效，无需重启游戏。')
            .fontSize(11).fontColor(Ui.text3).lineHeight(17).margin({ top: 4 })
        }
        .width('100%').alignItems(HorizontalAlign.Start).padding(12).margin({ bottom: 8 })
        .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
        .backgroundColor(alpha(Ui.card2, 0.85)).border({ width: 1, color: Ui.line })

        Column() {
          Row() {
            Text('峰值亮度（HDR 元数据 / 色调映射）').fontSize(14).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
            Blank()
            Text(this.hdrPeakDraft + ' nit').fontSize(16).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent)
          }.width('100%')
          Slider({ value: Math.min(10000, Math.max(100, this.hdrPeakDraft)), min: 100, max: 10000, step: 10, style: SliderStyle.OutSet })
            .width('100%').selectedColor(GameProfile.accent).trackThickness(4).margin({ top: 6 })
            .onChange((v: number, mode: SliderChangeMode) => {
              this.setHdrDraft('hdr_peak', v, mode === SliderChangeMode.End || mode === SliderChangeMode.Click);
            })
          Text('范围 100–10000 nit（PQ 理论上限 10000）。默认 1000 nit；鸿蒙手机 10% 小窗峰值常见 4000–8000 nit，可直接用下方“8000（10% 窗峰值）”预设。该值是元数据 maxLuminance 与高光上限；实际画面高光还受“参考白 × 高光扩展”约束。点“应用（无需重启）”后即时重发静态元数据，无需重启游戏。')
            .fontSize(11).fontColor(Ui.text3).lineHeight(17).margin({ top: 4 })
        }
        .width('100%').alignItems(HorizontalAlign.Start).padding(12).margin({ bottom: 8 })
        .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
        .backgroundColor(alpha(Ui.card2, 0.85)).border({ width: 1, color: Ui.line })

        Column() {
          Text('快速套用').fontSize(14).fontWeight(FontWeight.Bolder).fontColor(Ui.text).margin({ bottom: 8 })
          Flex({ wrap: FlexWrap.Wrap }) {
            GameButton({ label: '标准 203 / 1000', onTap: () => { this.hdrPeakPreset(203, 1000); } })
              .margin({ right: 8, bottom: 8 })
            GameButton({ label: '柔和 150 / 800', onTap: () => { this.hdrPeakPreset(150, 800); } })
              .margin({ right: 8, bottom: 8 })
            GameButton({ label: '8000（10% 窗峰值）', onTap: () => { this.hdrPeakPreset(0, 8000); } })
              .margin({ right: 8, bottom: 8 })
            GameButton({ label: '按屏幕检测值', onTap: () => {
              const peak = Math.max(100, Math.min(10000, this.hdrInfoPeak > 0 ? this.hdrInfoPeak : 1000));
              const white = Math.max(100, Math.min(400, Math.round(peak * 0.25)));
              this.hdrPeakPreset(white, peak);
            } }).margin({ right: 8, bottom: 8 })
            GameButton({ label: '恢复默认（203 / 1000 / 自然）', onTap: () => { this.resetHdrDefaults(); } })
              .margin({ right: 8, bottom: 8 })
            GameButton({ label: this.hdrTestOn ? '隐藏 HDR 测试图' : '显示 HDR 测试图', primary: this.hdrTestOn,
              onTap: () => { this.hdrTestOn = !this.hdrTestOn; } }).margin({ right: 8, bottom: 8 })
          }.width('100%')
          if (this.hdrTestOn) {
            Column() {
              Text('HDR 测试图（给相机/肉眼参考；性能浮窗显示 203→ 当前参考白 nit）').fontSize(11).fontColor(Ui.text2).margin({ bottom: 6 })
              Row() {
                Column().layoutWeight(1).height(54).backgroundColor('#000000')
                Column().layoutWeight(1).height(54).backgroundColor('#1A1A1A')
                Column().layoutWeight(1).height(54).backgroundColor('#404040')
                Column().layoutWeight(1).height(54).backgroundColor('#808080')
                Column().layoutWeight(1).height(54).backgroundColor('#BFBFBF')
                Column().layoutWeight(1).height(54).backgroundColor('#FFFFFF')
              }.width('100%').borderRadius(6)
              Row() {
                Column().layoutWeight(1).height(36).backgroundColor('#FF0000')
                Column().layoutWeight(1).height(36).backgroundColor('#00FF00')
                Column().layoutWeight(1).height(36).backgroundColor('#0000FF')
                Column().layoutWeight(1).height(36).backgroundColor('#FFFF00')
                Column().layoutWeight(1).height(36).backgroundColor('#00FFFF')
                Column().layoutWeight(1).height(36).backgroundColor('#FF00FF')
              }.width('100%').margin({ top: 4 }).borderRadius(6)
              Text('灰阶 0/10/25/50/75/100% 与 R/G/B/Y/C/M 纯色；若 100% 白和纯色区无明显亮度提升，检查 HDR 开关是否需要重启，以及系统是否限制了第三方应用峰值亮度。')
                .fontSize(10).fontColor(Ui.text3).lineHeight(15).margin({ top: 6 })
            }
            .width('100%').alignItems(HorizontalAlign.Start).padding(8).margin({ top: 2, bottom: 8 })
            .borderRadius(8).backgroundColor('#11161F').border({ width: 1, color: Ui.line })
          }
          Text('提示：仅 HDR 开关（关 / HDR10 / HDR Vivid）需要重启游戏（交换链格式/色彩空间在启动时确定）。参考白、峰值亮度、亮度曲线在点“应用（无需重启）”后即时生效：present 着色器每帧读取新参考白，渲染线程在帧尾重发 HDR 静态元数据（maxLuminance / MaxCLL / MaxFALL）。应用后可在性能浮窗查看 HDR 状态与 203→xxx nit 详情；系统合成器是否立刻按新 maxLuminance 调整背光取决于驱动实现，若观感未变可开关一次 HDR 或重启确认。')
            .fontSize(11).fontColor(Ui.warn).lineHeight(17).margin({ top: 2 })
        }
        .width('100%').alignItems(HorizontalAlign.Start).padding(12).margin({ bottom: 8 })
        .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
        .backgroundColor(alpha(Ui.card2, 0.85)).border({ width: 1, color: Ui.line })
    }.width('100%').alignItems(HorizontalAlign.Start)
  }

  private refreshLut(): void {
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      this.lutStatus = lutStatusSummary(context.filesDir);
    } catch (e) {
      this.lutStatus = '尚未导入 LUT';
    }
  }

  private async pickLut(): Promise<void> {
    if (this.importingLut) return;
    this.importingLut = true;
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const r = await importLutFile(context);
      if (r.picked) {
        this.lutStatus = '已导入：' + r.name + '（' + Math.max(1, Math.round(r.bytes / 1024)) + ' KB）';
        this.getUIContext().getPromptAction().showToast({ message: 'LUT 已导入，开启 3D LUT 后即时生效' });
      } else {
        this.getUIContext().getPromptAction().showToast({ message: '已取消选择' });
      }
      this.refreshLut();
    } catch (e) {
      this.lutStatus = '导入失败：' + ((e as Error).message ?? String(e));
      this.getUIContext().getPromptAction().showToast({ message: 'LUT 导入失败' });
    }
    this.importingLut = false;
  }

  @Builder
  private lutCard() {
    Column() {
      Row() {
        Text('3D LUT 文件（.cube）').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        Text('即时生效').fontSize(10).fontWeight(FontWeight.Bold).fontColor(GameProfile.accent)
          .backgroundColor(alpha(GameProfile.accent, 0.14)).borderRadius(6).padding({ left: 6, right: 6, top: 2, bottom: 2 })
      }.width('100%')
      Text('导入标准 Adobe .cube（3D LUT，建议 33 或 65 网格）。运行时在最终后处理中按“饱和度/对比度/亮度 → LUT”顺序应用；修改文件或开关后无需重启，若解析失败会自动回退色温调节。')
        .fontSize(11).fontColor(Ui.text3).lineHeight(18).margin({ top: 6 })
      Text(this.lutStatus.length > 0 ? this.lutStatus : '尚未导入 LUT')
        .fontSize(12).fontColor(Ui.text2).lineHeight(18).margin({ top: 8 })
      Row() {
        Text('混合强度（原图 ↔ LUT）').fontSize(12).fontColor(Ui.text2)
        Blank()
        Text(Math.round(this.lutStrengthDraft * 100) + '%').fontSize(15).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent)
      }.width('100%').margin({ top: 8 })
      Slider({ value: this.lutStrengthDraft, min: 0, max: 1, step: 0.01, style: SliderStyle.OutSet })
        .width('100%').selectedColor(GameProfile.accent).trackThickness(4).margin({ top: 4 })
        .onChange((v: number, mode: SliderChangeMode) => {
          this.lutStrengthDraft = Math.round(v * 100) / 100;
          if (mode === SliderChangeMode.End || mode === SliderChangeMode.Click) {
            this.pick('lut_strength', this.lutStrengthDraft.toFixed(2));
          }
        })
      Text('0% = 只看原图，50% = 原图与 LUT 各半，100% = 完全 LUT（默认）。只有 3D LUT 开启时生效，应用「无需重启」后即时生效。')
        .fontSize(10).fontColor(Ui.text3).lineHeight(15).margin({ top: 2 })
      Row() {
        GameButton({
          label: this.importingLut ? '正在读取…' : '导入 .cube LUT 文件',
          badgeName: 'export',
          primary: true,
          active: !this.importingLut,
          onTap: () => { this.pickLut(); }
        })
      }.width('100%').margin({ top: 10 })
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .margin({ bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(alpha(Ui.card2, 0.85))
    .border({ width: 1, color: Ui.line })
  }

  @Builder
  private options() {
    Scroll() {
      Column() {
        if (this.group === '作弊') {
          CheatPanel({ inGame: this.inGame })
        } else if (this.group === '画面' && this.hdrCalOpen) {
          this.hdrCalPage()
        } else {
          ForEach(this.shown(this.group), (o: SettingOption) => {
            if (o.numeric) {
              this.numberCard(o)
            } else {
              this.optionCard(o)
            }
          }, (o: SettingOption) => o.key)
          if (this.group === '画面') {
            this.hdrEntryCard()
            this.lutCard()
          }
          if (this.group === '诊断') {
            this.socCard()
            this.loadTestCard()
            this.seedCard()
            this.xegCard()
            this.diagCard()
          }
        }
      }.width('100%').alignItems(HorizontalAlign.Start)
    }.layoutWeight(1).scrollBar(BarState.Off).align(Alignment.Top).edgeEffect(EdgeEffect.Spring)
  }

  build() {
    Column() {
      Row() {
        Scroll() {
          Row() {
            ForEach(PRESETS, (p: Preset) => { this.presetCard(p) }, (p: Preset) => p.name)
          }
        }.scrollable(ScrollDirection.Horizontal).scrollBar(BarState.Off).layoutWeight(1)
        // Fixed at the right edge of the top bar so the showcase option and the RT switch are always visible.
        this.rayTraceCard()
        this.previewCard()
      }.width('100%').margin({ bottom: 10 })
      if (this.pendingPreset.length > 0) {
        Row() {
          Text(this.previewOn()
            ? '切换到「' + this.pendingPreset + '」预设？会退出画质预览并覆盖当前关联选项'
            : '切换到「' + this.pendingPreset + '」预设？会覆盖当前关联选项').fontSize(12).fontColor(Ui.text2)
            .layoutWeight(1).maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          GameButton({ label: '取消切换', onTap: () => { this.pendingPreset = ''; } }).margin({ right: 8 })
          GameButton({ label: '确认切换', badgeName: 'check', primary: true, onTap: () => { this.confirmPreset(); } })
        }
        .width('100%')
        .padding({ left: 12, right: 10, top: 6, bottom: 6 })
        .margin({ bottom: 8 })
        .borderRadius({ topLeft: 12, bottomRight: 12, topRight: 4, bottomLeft: 4 })
        .backgroundColor(alpha(GameProfile.accent, 0.10))
        .border({ width: 1, color: alpha(GameProfile.accent, 0.55) })
      }
      if (this.wide) {
        Row() {
          Scroll() {
            Column() {
              ForEach(this.groups(), (g: string) => { this.groupButton(g, true) }, (g: string) => g)
            }
          }.width(128).height('100%').margin({ right: 10 }).scrollBar(BarState.Off).align(Alignment.Top)
          this.options()
        }.width('100%').layoutWeight(1).alignItems(VerticalAlign.Top)
      } else {
        Scroll() {
          Row() {
            ForEach(this.groups(), (g: string) => { this.groupButton(g, false) }, (g: string) => g)
          }
        }.scrollable(ScrollDirection.Horizontal).scrollBar(BarState.Off).width('100%').margin({ bottom: 8 })
        this.options()
      }
      if (this.inGame) {
        Row() {
          Text(this.changedRestartTitles().length > 0
            ? '需要重启游戏：' + this.changedRestartTitles().join('、') + '（其余选项可立即生效）'
            : '所选修改可立即生效，无需重启游戏')
            .fontSize(11).fontColor(this.changedRestartTitles().length > 0 ? Ui.warn : Ui.text3)
            .layoutWeight(1).maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
            .margin({ right: 8 })
          if (this.onClose) {
            GameButton({ label: '取消', onTap: () => { if (this.onClose) this.onClose(); } }).margin({ right: 8 })
          }
          if (this.changedRestartTitles().length > 0) {
            GameButton({ label: '应用（无需重启）', onTap: () => { this.onHotApply(); } }).margin({ right: 8 })
            GameButton({ label: '应用并重启游戏', badgeName: 'check', primary: true, onTap: () => { this.onApply(); } })
          } else {
            GameButton({ label: '应用（无需重启）', badgeName: 'check', primary: true, onTap: () => { this.onHotApply(); } })
          }
        }.width('100%').margin({ top: 8 })
      }
    }
    .width('100%').height('100%')
    .onAreaChange((_o: Area, a: Area) => { this.wide = Number(a.width) > 560; })
  }
}

