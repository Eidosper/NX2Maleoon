// The app's start page, a game launcher: the game's art and title, what is ready on this phone (game data, shader
// seed, saves), the big start button, and the 设置 / 存档 / 关于 pages. Settings are saved as they change (env.txt for
// the next start); 开始游戏 backs the saves up when they changed, turns the window to full-screen landscape and opens
// the game page (pages/Game, the native runtime). Landscape and full screen, as the game: the art and the start on
// the left, the pages on the right.
import { common } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import botw from 'libbotwrecomp.so';
import { BotwSettings } from '../components/Settings/SettingsModel';
import { SettingsPanel } from '../components/Settings/SettingsPanel';
import { SavesPanel } from '../components/Saves/SavesPanel';
import { AboutPanel } from '../components/About/AboutPanel';
import { SaveStore } from '../components/Saves/SaveStore';
import { GameProfile } from '../common/GameProfile';
import { Ui, alpha, formatBytes } from '../common/Theme';
import { GameButton, StatusChip } from '../common/Widgets';
import { badge } from '../common/Icons';
import { runtimeGameVersion, screenLongSide, screenShortSide, screenMaxRefreshHz } from '../common/Device';
import { loadSeedStats } from '../diagnostics/SeedStats';
import { importPipelineSeed, SeedImportSummary } from '../diagnostics/DiagExport';

class TabItem {
  key: string;
  label: string;
  badgeName: string;
  constructor(key: string, label: string, badgeName: string) { this.key = key; this.label = label; this.badgeName = badgeName; }
}

class DataFileRow {
  path: string;
  size: number;
  sizeText: string;
  bytesText: string;
  constructor(path: string, size: number, sizeText: string, bytesText: string) {
    this.path = path;
    this.size = size;
    this.sizeText = sizeText;
    this.bytesText = bytesText;
  }
}

const TABS: TabItem[] = [new TabItem('settings', '设置', 'settings'), new TabItem('saves', '存档', 'save'),
  new TabItem('about', '关于', 'info')];

@Entry
@Component
struct Index {
  @State settings: BotwSettings = new BotwSettings();
  @State message: string = '';
  @State tab: string = 'settings';
  @State dataSize: number = -1;   // files/<dataDir>/romfs.bin in bytes, -1 when it is not there
  @State dlcInfo: string = '无 DLC';
  @State seedCount: number = 0;
  @State seedUses: number = 0;
  @State seedRtCount: number = 0;
  @State seedRtUses: number = 0;
  @State seedImportPending: boolean = false;
  @State wizardHidden: boolean = false;
  @State wizardBusy: boolean = false;
  @State wizardMsg: string = '';
  @State focusGroup: string = '';
  @State focusTick: number = 0;
  @State saveSlots: number = 0;
  @State glow: number = 0.25;     // the start button's breathing light
  @State directStart: boolean = false;   // 直接进入游戏: next cold launches skip the launcher
  @State dataDialogOpen: boolean = false;
  @State dataDialogRoot: string = '';
  @State dataDialogSummary: string = '';
  @State dataDialogError: string = '';
  @State dataDialogRows: DataFileRow[] = [];
  private targetGame: boolean = false;
  private autoStartPending: boolean = false;

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  aboutToAppear(): void {
    const filesDir = this.context().filesDir;
    botw.setDisplayMaxHz(screenMaxRefreshHz());
    botw.start(filesDir);
    const view = AppStorage.get<string>('botwView') ?? '';
    AppStorage.setOrCreate('botwView', '');
    this.targetGame = view === 'game';
    this.settings = BotwSettings.load(filesDir);
    this.checkData();
    if (view === '') {
      const launches = (parseInt(this.settings.get('launch_count')) || 0) + 1;
      this.settings.set('launch_count', String(launches));
    }
    this.directStart = this.computeDirectStart();
    // 直接进入游戏: only a normal cold start auto-enters. Restarting into the game page (apply settings) keeps
    // its own path, and 回到启动页 (view=launcher) must never bounce straight back into the game.
    this.autoStartPending = view === '' && this.directStart && this.dataSize >= 0;
    this.saveSettings();
    this.getUIContext().animateTo({ duration: 1600, iterations: -1, playMode: PlayMode.Alternate, curve: Curve.EaseInOut },
      () => { this.glow = 0.7; });
  }

  private computeDirectStart(): boolean {
    const stored = this.settings.get('direct_start');
    if (stored === 'on') return true;
    if (stored === 'off') return false;
    const launches = parseInt(this.settings.get('launch_count')) || 1;
    return this.settings.get('debug_mode') !== 'on' && launches >= 2;
  }

  private toggleDirectStart(): void {
    this.directStart = !this.directStart;
    this.settings.set('direct_start', this.directStart ? 'on' : 'off');
    this.saveSettings();
  }

  onPageShow(): void {
    this.checkData();
    if (this.targetGame) {
      this.targetGame = false;
      this.getUIContext().getRouter().replaceUrl({ url: 'pages/Game' });
    } else if (this.autoStartPending) {
      this.autoStartPending = false;
      if (this.dataSize >= 0) this.start();
    }
  }

  // What is on this phone already: the game data NX2Harmony sends, the shader seed and the save slots.
  private checkData(): void {
    const filesDir = this.context().filesDir;
    try {
      const s = fs.statSync(filesDir + '/' + GameProfile.dataDir + '/romfs.bin');
      this.dataSize = s.size;
    } catch (e) {
      this.dataSize = -1;
    }
    try {
      // The Expansion Pass image has the Master Trials + Champions' Ballad content in one aoc.bin.
      this.dlcInfo = '无 DLC';
      const aocPaths: string[] = [filesDir + '/dlc/aoc.bin', filesDir + '/v190/dlc/aoc.bin',
        filesDir + '/' + GameProfile.dataDir + '/dlc/aoc.bin'];
      for (let i = 0; i < aocPaths.length; i++) {
        if (fs.accessSync(aocPaths[i]) && fs.statSync(aocPaths[i]).size > 0) {
          this.dlcInfo = '试炼的霸者 + 英杰们的诗篇';
          break;
        }
      }
    } catch (e) {
      this.dlcInfo = '无 DLC';
    }
    try {
      const st = loadSeedStats(filesDir, false);
      this.seedCount = st.count;
      this.seedUses = st.usesTotal;
      const str = loadSeedStats(filesDir, true);
      this.seedRtCount = str.count;
      this.seedRtUses = str.usesTotal;
      this.seedImportPending = st.importPending || str.importPending;
    } catch (e) {
      this.seedCount = 0;
      this.seedUses = 0;
      this.seedRtCount = 0;
      this.seedRtUses = 0;
      this.seedImportPending = false;
    }
    try {
      this.saveSlots = new SaveStore(filesDir, this.context().cacheDir).currentSlots().length;
    } catch (e) {
      this.saveSlots = 0;
    }
  }

  private fmtDataSize(n: number): string {
    if (n >= 1024 * 1024 * 1024) return (n / 1024 / 1024 / 1024).toFixed(2) + ' GB';
    if (n >= 1024 * 1024) return (n / 1024 / 1024).toFixed(1) + ' MB';
    if (n >= 1024) return (n / 1024).toFixed(1) + ' KB';
    return n + ' B';
  }

  private fmtBytesExact(n: number): string {
    const s = String(n);
    let out = '';
    for (let i = 0; i < s.length; i++) {
      if (i > 0 && (s.length - i) % 3 === 0) out += ',';
      out += s.charAt(i);
    }
    return out;
  }

  // The game-data card opens this list: every file under the app's files/ root, largest first, with exact bytes.
  private openDataFiles(): void {
    const filesDir = this.context().filesDir;
    this.dataDialogRoot = filesDir;
    this.dataDialogError = '';
    const all: DataFileRow[] = [];
    let total = 0;
    try {
      if (fs.accessSync(filesDir)) {
        const rels: string[] = fs.listFileSync(filesDir, { recursion: true });
        for (const raw of rels) {
          const rel = raw.startsWith('/') ? raw.substring(1) : raw;
          const full = filesDir + '/' + rel;
          try {
            const st = fs.statSync(full);
            if (st.isDirectory()) continue;
            const size = st.size;
            total += size;
            all.push(new DataFileRow('files/' + rel, size, this.fmtDataSize(size), this.fmtBytesExact(size)));
          } catch (e) {
            // A file that vanished between listing and stat is skipped; the rest of the list is still useful.
          }
        }
      }
    } catch (e) {
      this.dataDialogError = '读取 files 目录失败：' + String(e);
    }
    all.sort((a: DataFileRow, b: DataFileRow) => {
      if (a.size !== b.size) return b.size - a.size;
      return a.path < b.path ? -1 : (a.path > b.path ? 1 : 0);
    });
    const limit = 400;
    const shown = all.length > limit ? all.slice(0, limit) : all;
    this.dataDialogRows = shown;
    this.dataDialogSummary = 'files/ · ' + all.length + ' 个文件 · 共 ' + this.fmtDataSize(total) +
      ' (' + this.fmtBytesExact(total) + ' B)' +
      (all.length > limit ? ' · 仅显示最大的 ' + limit + ' 个' : '');
    this.dataDialogOpen = true;
  }

  @Builder
  private dataFileDialog() {
    Stack({ alignContent: Alignment.Center }) {
      Column().width('100%').height('100%').backgroundColor('#B8000000')
        .onClick(() => { this.dataDialogOpen = false; })
      Column() {
        Row() {
          Image(badge('data')).width(26).height(26).margin({ right: 9 })
          Column() {
            Text('应用 files 详细列表').fontSize(16).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
            Text(this.dataDialogSummary).fontSize(11).fontColor(Ui.text2).margin({ top: 3 })
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)
          Text('关闭').fontSize(13).fontWeight(FontWeight.Bold).fontColor(GameProfile.accent)
            .padding({ left: 13, right: 13, top: 7, bottom: 7 })
            .borderRadius(9).backgroundColor(alpha(GameProfile.accent, 0.15))
            .border({ width: 1, color: alpha(GameProfile.accent, 0.55) })
            .onClick(() => { this.dataDialogOpen = false; })
        }.width('100%').alignItems(VerticalAlign.Center)
        Text('根目录：' + this.dataDialogRoot).fontSize(10).fontColor(Ui.text3)
          .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis }).width('100%').margin({ top: 6, bottom: 8 })
        if (this.dataDialogError.length > 0) {
          Text(this.dataDialogError).fontSize(12).fontColor(Ui.bad).width('100%').padding({ top: 16, bottom: 16 })
        } else if (this.dataDialogRows.length === 0) {
          Text('files 目录里还没有文件').fontSize(12).fontColor(Ui.text3).width('100%').padding({ top: 16, bottom: 16 })
        } else {
          Scroll() {
            Column() {
              ForEach(this.dataDialogRows, (r: DataFileRow) => {
                Row() {
                  Text(r.path).fontSize(11).fontColor(Ui.text).layoutWeight(1)
                  Column() {
                    Text(r.sizeText).fontSize(12).fontWeight(FontWeight.Bold).fontColor(Ui.text)
                    if (r.size >= 1024) {
                      Text(r.bytesText + ' B').fontSize(9).fontColor(Ui.text3).margin({ top: 2 })
                    }
                  }.alignItems(HorizontalAlign.End).margin({ left: 10 })
                }.width('100%').alignItems(VerticalAlign.Top)
                  .padding({ top: 7, bottom: 7 }).border({ width: { bottom: 1 }, color: Ui.line })
              }, (r: DataFileRow) => r.path)
            }.width('100%').alignItems(HorizontalAlign.Start)
          }.width('100%').layoutWeight(1).scrollBar(BarState.Auto).align(Alignment.Top).edgeEffect(EdgeEffect.Spring)
        }
      }
      .width('84%').height('84%')
      .padding({ left: 16, right: 16, top: 13, bottom: 10 })
      .borderRadius({ topLeft: 18, bottomRight: 18, topRight: 8, bottomLeft: 8 })
      .backgroundColor(Ui.card).border({ width: 1, color: Ui.line })
      .shadow({ radius: 34, color: '#CC000000', offsetY: 8 })
      .onClick(() => {})
    }.width('100%').height('100%')
  }

  private saveSettings(): boolean {
    try {
      this.settings.save(this.context().filesDir, screenLongSide(), screenShortSide());
      return true;
    } catch (e) {
      this.message = '保存设置失败：' + String(e);
      return false;
    }
  }

  private askStart(): void {
    if (this.dataSize >= 0) {
      this.start();
      return;
    }
    this.getUIContext().showAlertDialog({
      title: '手机上还没有游戏数据',
      message: '在电脑上用 NX2Harmony 构建一次，它会把游戏数据推送到这台手机。没有数据时游戏无法启动。',
      primaryButton: { value: '知道了', action: () => {} },
      secondaryButton: { value: '仍然开始', action: () => { this.start(); } }
    });
  }

  private async start(): Promise<void> {
    const context = this.context();
    if (!this.saveSettings()) return;
    botw.start(context.filesDir);
    try {
      const kept = new SaveStore(context.filesDir, context.cacheDir).autoBackup();
      if (kept.length > 0) hilog.info(0x4D47, 'NGLauncher', 'saves backed up: %{public}s', kept);
    } catch (e) {
      hilog.error(0x4D47, 'NGLauncher', 'save backup: %{public}s', String(e));
    }
    this.getUIContext().getRouter().replaceUrl({ url: 'pages/Game' });
  }

  @Builder
  private hero() {
    Row() {
      Stack() {
        Image($r('app.media.game_icon')).width(72).height(72).borderRadius(19)
      }
      .padding(3)
      .borderRadius(25)
      .linearGradient({ angle: 135, colors: [[GameProfile.accent, 0], [GameProfile.accent2, 1]] })
      .shadow({ radius: 26, color: alpha(GameProfile.accent, 0.5), offsetY: 6 })
      Column() {
        Text(GameProfile.short.split('').join(' '))
          .fontSize(12).fontWeight(FontWeight.Bolder).fontColor(GameProfile.accent).letterSpacing(2)
        Text(GameProfile.title).fontSize(22).fontWeight(FontWeight.Bolder).fontColor(Ui.text).margin({ top: 2 })
          .maxLines(2)
        Row() {
          Text('v' + GameProfile.version).fontSize(11).fontWeight(FontWeight.Bold).fontColor('#0B1118')
            .backgroundColor(GameProfile.accent).borderRadius(8).padding({ left: 8, right: 8, top: 2, bottom: 2 })
          Text('鸿蒙原生运行 大肥鱼移植').fontSize(11).fontColor(Ui.text2)
            .backgroundColor(alpha(Ui.card2, 0.9)).borderRadius(8).padding({ left: 8, right: 8, top: 2, bottom: 2 })
            .margin({ left: 6 })
        }.margin({ top: 6 })
      }.alignItems(HorizontalAlign.Start).margin({ left: 16 }).layoutWeight(1)
    }.width('100%').alignItems(VerticalAlign.Center)
  }

  private fmtUses(n: number): string {
    if (n >= 100000000) return (n / 100000000).toFixed(1) + ' 亿';
    if (n >= 10000) return (n / 10000).toFixed(1) + ' 万';
    return String(n);
  }

  @Builder
  private chips() {
    Row({ space: 8 }) {
      Column() {
        StatusChip({ badgeName: 'data', label: '游戏数据', value: this.dataSize >= 0 ? formatBytes(this.dataSize) : '未推送',
          note: this.dlcInfo + ' · 点击查看', state: this.dataSize >= 0 ? 0 : 2 }).width('100%')
      }
      .layoutWeight(1)
      .onClick(() => { this.openDataFiles(); })
      Column() {
        StatusChip({ badgeName: 'shader', label: '管线种子',
          value: (this.seedCount > 0 || this.seedRtCount > 0)
            ? ('非RT ' + this.seedCount + ' / RT ' + this.seedRtCount + ' 条') : '未收集',
          note: (this.seedCount > 0 || this.seedRtCount > 0)
            ? ('触发 非RT ' + this.fmtUses(this.seedUses) + ' / RT ' + this.fmtUses(this.seedRtUses) + ' 次') : '通关后导出',
          state: (this.seedCount > 0 || this.seedRtCount > 0) ? 0 : 1 }).width('100%')
      }
      .layoutWeight(1)
      .onClick(() => {
        this.tab = 'settings';
        this.focusGroup = '诊断';
        this.focusTick++;
        this.checkData();
      })
      StatusChip({ badgeName: 'slot', label: '存档', value: this.saveSlots > 0 ? this.saveSlots + ' 个' : '还没有',
        state: 0 }).layoutWeight(1)
    }.width('100%')
  }

  private wizardVisible(): boolean {
    const launches = parseInt(this.settings.get('launch_count')) || 1;
    return this.dataSize >= 0 && !this.wizardHidden && launches <= 3 &&
      this.seedCount === 0 && this.seedRtCount === 0;
  }

  private async pickWizardSeed(): Promise<void> {
    if (this.wizardBusy) return;
    this.wizardBusy = true;
    try {
      const context = this.context();
      const sum: SeedImportSummary = await importPipelineSeed(context);
      if (sum.picked) {
        this.wizardMsg = '已选择社区种子：' + sum.name + '（' + (sum.rt ? '光追' : '非光追') +
          '），下次以对应模式开始游戏时自动合并。';
        this.getUIContext().getPromptAction().showToast({ message: '种子已准备好，下次启动合并' });
      } else {
        this.wizardMsg = '已取消选择';
      }
      this.checkData();
    } catch (e) {
      this.wizardMsg = '导入失败：' + ((e as Error).message ?? String(e));
    }
    this.wizardBusy = false;
  }

  @Builder
  private precompileWizard() {
    Column() {
      Row() {
        Text('首次预编译向导').fontSize(13).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Blank()
        Text('隐藏').fontSize(11).fontColor(Ui.text3).onClick(() => { this.wizardHidden = true; })
      }.width('100%')
      Text((this.dataSize >= 0 ? '✓' : '○') + ' 1. 游戏数据：' + (this.dataSize >= 0 ? '已就绪' : '未推送') +
        '  ' + ((this.seedCount > 0 || this.seedRtCount > 0 || this.seedImportPending) ? '✓' : '○') +
        ' 2. 管线种子：' + (this.seedCount > 0 || this.seedRtCount > 0 ? '已收集' :
          (this.seedImportPending ? '已导入，待下次启动合并' : '未收集（可导入社区 .bws）')) +
        '  ○ 3. 开始游戏')
        .fontSize(11).fontColor(Ui.text2).lineHeight(17).margin({ top: 6 })
      Text('先进入游戏会自动收集管线，首次进新区域可能编译着色器。也可以先导入社区分享的 .bws 种子减少卡顿；种子不会改动存档。')
        .fontSize(10).fontColor(Ui.text3).lineHeight(15).margin({ top: 4 })
      Row({ space: 8 }) {
        GameButton({ label: this.wizardBusy ? '正在读取…' : '导入 .bws 种子', active: !this.wizardBusy,
          onTap: () => { this.pickWizardSeed(); } })
        GameButton({ label: '直接开始游戏', primary: true, onTap: () => { this.askStart(); } })
      }.margin({ top: 6 })
      if (this.wizardMsg.length > 0) {
        Text(this.wizardMsg).fontSize(10).fontColor(Ui.text2).lineHeight(15).margin({ top: 4 })
      }
    }
    .width('100%').alignItems(HorizontalAlign.Start)
    .padding({ left: 10, right: 10, top: 8, bottom: 8 }).margin({ top: 4, bottom: 6 })
    .borderRadius({ topLeft: 12, bottomRight: 12, topRight: 4, bottomLeft: 4 })
    .backgroundColor(alpha(GameProfile.accent, 0.10)).border({ width: 1, color: alpha(GameProfile.accent, 0.45) })
  }

  @Builder
  private directStartToggle() {
    Row({ space: 6 }) {
      Stack({ alignContent: Alignment.Center }) {
        if (this.directStart) {
          Text('✓').fontSize(13).fontWeight(FontWeight.Bolder).fontColor('#0B1118')
        }
      }
      .width(18).height(18).borderRadius(5)
      .backgroundColor(this.directStart ? GameProfile.accent : alpha(Ui.card2, 0.9))
      .border({ width: 1, color: this.directStart ? GameProfile.accent : alpha(Ui.text3, 0.7) })
      Text('下次直接进入').fontSize(12).fontWeight(FontWeight.Medium)
        .fontColor(this.directStart ? Ui.text : Ui.text2)
    }
    .padding({ left: 8, right: 10, top: 4, bottom: 4 })
    .borderRadius(10)
    .backgroundColor(alpha(Ui.card, 0.94))
    .border({ width: 1, color: this.directStart ? alpha(GameProfile.accent, 0.8) : Ui.line })
    .offset({ x: -10, y: -14 })
    .onClick(() => { this.toggleDirectStart(); })
  }

  @Builder
  private startButton() {
    Stack({ alignContent: Alignment.TopEnd }) {
      Stack() {
        Column().width('100%').height(62).borderRadius({ topLeft: 22, bottomRight: 22, topRight: 6, bottomLeft: 6 })
          .backgroundColor(GameProfile.accent).opacity(this.glow).blur(18)
        GameButton({ label: '开始游戏', badgeName: 'play', primary: true, big: true, fill: true,
          onTap: () => { this.askStart(); } })
      }.width('100%')
      this.directStartToggle()
    }.width('100%')
  }

  @Builder
  private tabBar() {
    Row() {
      ForEach(TABS, (t: TabItem) => {
        Row() {
          Image(badge(t.badgeName)).width(22).height(22).margin({ right: 6 })
            .opacity(this.tab === t.key ? 1 : 0.55)
          Text(t.label).fontSize(14).fontWeight(this.tab === t.key ? FontWeight.Bolder : FontWeight.Medium)
            .fontColor(this.tab === t.key ? Ui.text : Ui.text2)
        }
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
        .height(40)
        .borderRadius(20)
        .backgroundColor(this.tab === t.key ? alpha(GameProfile.accent, 0.22) : Color.Transparent)
        .border({ width: this.tab === t.key ? 1 : 0, color: alpha(GameProfile.accent, 0.8) })
        .animation({ duration: 180, curve: Curve.Friction })
        .onClick(() => { this.tab = t.key; })
      }, (t: TabItem) => t.key)
    }
    .width('100%')
    .padding(4)
    .borderRadius(24)
    .backgroundColor(alpha(Ui.card, 0.92))
    .border({ width: 1, color: Ui.line })
    .shadow({ radius: 14, color: '#80000000', offsetY: 4 })
  }

  @Builder
  private page() {
    Column() {
      if (this.tab === 'saves') {
        SavesPanel({ cheatsOn: this.settings.get('cheats') === 'on', onChanged: () => { this.checkData(); } })
      } else if (this.tab === 'about') {
        AboutPanel()
      } else {
        SettingsPanel({ settings: $settings, gameVersion: runtimeGameVersion(),
          focusGroup: this.focusGroup, focusTick: this.focusTick,
          onChanged: () => { this.saveSettings(); } })
      }
    }
    .layoutWeight(1)
    .height('100%')
    .padding(12)
    .borderRadius({ topLeft: 22, bottomRight: 22, topRight: 8, bottomLeft: 8 })
    .backgroundColor(alpha(Ui.card, 0.9))
    .border({ width: 1, color: Ui.line })
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      // the game's art across the whole screen, blurred, darkening towards the pages on the right
      Image($r('app.media.game_icon')).width('100%').height('100%').objectFit(ImageFit.Cover).blur(48).opacity(0.45)
      Column().width('100%').height('100%')
        .linearGradient({ angle: 90, colors: [[alpha(Ui.bg, 0.45), 0], [alpha(Ui.bg, 0.8), 0.42], [Ui.bg, 0.75]] })
      Row({ space: 18 }) {
        Column({ space: 12 }) {
          this.hero()
          this.chips()
          if (this.wizardVisible()) {
            this.precompileWizard()
          }
          Blank()
          if (this.message.length > 0) {
            Text(this.message).fontSize(12).fontColor(Ui.bad)
          }
          this.startButton()
          this.tabBar()
        }.width('40%').height('100%')
        this.page()
      }.width('100%').height('100%').padding({ left: 36, right: 36, top: 22, bottom: 18 })
      if (this.dataDialogOpen) {
        this.dataFileDialog()
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Ui.bg)
  }
}
