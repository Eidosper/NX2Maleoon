// NX2Maleoon shell entry (minimal container, no game logic):
//  - hands the ArkTS objects to SDL3 so the XComponent (libraryname 'SDL3') gets its surface callbacks and SDL can
//    dlopen libmain.so (the botwrecomp runtime) when the surface is created;
//  - makes the two data folders early so a fresh sandbox can receive pushed game data;
//  - passes the panel's fastest refresh rate and the data root to the runtime;
//  - keeps the window landscape, full screen and without the system bars.
import { abilityAccessCtrl, UIAbility, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { util } from '@kit.ArkTS';
import { i18n } from '@kit.LocalizationKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import { inputMethod } from '@kit.IMEKit';
import pointer from '@ohos.multimodalInput.pointer';
import sdl from 'libSDL3.so';
import botw from 'libbotwrecomp.so';
import { screenMaxRefreshHz, logDisplayRefresh } from '../common/Device';

export default class EntryAbility extends UIAbility {
  onCreate(want: Want): void {
    try {
      sdl.provideArkTSObjects(this, abilityAccessCtrl.createAtManager(), i18n.System,
        pointer.setPointerVisibleSync, inputMethod.getController());
      hilog.info(0x4D47, 'NX2M', 'SDL ArkTS objects provided');
    } catch (e) {
      hilog.error(0x4D47, 'NX2M', 'provideArkTSObjects failed: %{public}s', String(e));
    }
    const filesDir = this.context.filesDir;
    try {
      const extracted = filesDir + '/extracted/exefs';
      const gameData = filesDir + '/game-botw';
      if (!fs.accessSync(extracted)) fs.mkdirSync(extracted, true);
      if (!fs.accessSync(gameData)) fs.mkdirSync(gameData, true);
    } catch (e) {
      hilog.error(0x4D47, 'NX2M', 'data directories: %{public}s', String(e));
    }
    this.prepareCaptureLayer(filesDir);
    botw.setDisplayMaxHz(screenMaxRefreshHz());
    logDisplayRefresh('entry-onCreate');
    botw.start(filesDir);
    this.handleCliCmd(want);
  }

  // Graphics Profiler frame capture: the Vulkan loader reads the squid layer manifest from the app files dir
  // (it cannot read rawfile), so unpack resources/rawfile/squid.json into filesDir/squid.json. The layer .so
  // itself is bundled as libs/arm64-v8a/libsquid.so and only loads when the capture tool sets its debug props.
  private prepareCaptureLayer(filesDir: string): void {
    try {
      const bytes = this.context.resourceManager.getRawFileContentSync('squid.json');
      const dst = filesDir + '/squid.json';
      const file = fs.openSync(dst, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
      fs.writeSync(file.fd, bytes.buffer);
      fs.closeSync(file);
      hilog.info(0x4D47, 'NX2M', 'squid.json ready: %{public}d bytes', bytes.byteLength);
    } catch (e) {
      hilog.error(0x4D47, 'NX2M', 'squid.json: %{public}s', String(e));
    }
  }

  onNewWant(want: Want): void {
    this.handleCliCmd(want);
  }

  // CLI channel: `aa start -b <bundle> -a EntryAbility --ps nx2m <base64(json)>` (also works while the app runs, the
  // caller keeps its window/process). The JSON command goes into AppStorage; the page picks it up via @StorageLink.
  private handleCliCmd(want: Want): void {
    try {
      const params = want.parameters;
      if (!params) return;
      const raw = params['nx2m'] as string;
      if (!raw || raw.length === 0) return;
      const bytes = new util.Base64Helper().decodeSync(raw);
      const json = util.TextDecoder.create('utf-8').decodeToString(bytes);
      AppStorage.setOrCreate<string>('nx2m.cmd', json);
      hilog.info(0x4D47, 'NX2M', 'cli cmd: %{public}s', json);
    } catch (e) {
      hilog.error(0x4D47, 'NX2M', 'cli cmd decode: %{public}s', String(e));
    }
  }

  onWindowStageCreate(stage: window.WindowStage): void {
    this.configureWindow(stage);
  }

  private async configureWindow(stage: window.WindowStage): Promise<void> {
    try {
      const main = stage.getMainWindowSync();
      await main.setPreferredOrientation(window.Orientation.LANDSCAPE);
      await main.setWindowLayoutFullScreen(true);
      await main.setSpecificSystemBarEnabled('status', false);
      await main.setSpecificSystemBarEnabled('navigationIndicator', false);
    } catch (error) {
      hilog.error(0x4D47, 'NX2M', 'window configuration: %{public}s', String(error));
    }
  }
}