// NX2Maleoon shell: the whole UI is this one page — the backend switch [NVN]/[Vulkan]/[Mln], 开始游戏, and one status line.
// 开始游戏 writes the embedded templates (runtime settings with driver_env = chosen backend, launcher preferences,
// settings.json) into filesDir and then shows the SDL3 XComponent (libraryname 'SDL3'): SDL's OHOS startup dlopen()s
// libmain.so (the botwrecomp runtime) when the surface is created. Settings pages, saves, cheats and the on-screen pad
// are not part of this shell; touch goes through SDL.
//
// CLI channel (no screenshots / no simulated taps needed, see doc\NX2Maleoon前端重构说明.md §2):
//   - commands arrive as an ability Want parameter (aa start --ps nx2m <base64(json)>): EntryAbility decodes it into
//     AppStorage 'nx2m.cmd', this page runs it on change (and on load for a cold start). One JSON command each:
//       {"seq": <ms>, "cmd": "start", "backend": "nvn|vulkan|mln", "env": "<extra driver_env tokens>"}
//       {"seq": <ms>, "cmd": "input", "keys": "A,WAIT:20,UP+A:6"}   (scripted buttons, relative to now)
//       {"seq": <ms>, "cmd": "stop"}
//       {"seq": <ms>, "cmd": "save_snap|save_restore|save_del", "name": "<point>"}   save points (before start only);
//         result is in the status notice as "<cmd>:ok:<name>" or "<cmd>:err:<why>". files/save is app-owned (hdc
//         shell is uid 2000 and can only read it), so the copies are made here: filesDir/save <-> filesDir/save-points/<name>.
//   - every 500 ms tick writes filesDir/nx2m_status.json (started / backend / stage / frames / elapsed /
//     inputUntil / inputActive / logTail); the PC side waits on that instead of reading a screenshot.
import { common } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { fileIo as fs } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import { hilog } from '@kit.PerformanceAnalysisKit';
import botw from 'libbotwrecomp.so';
import { BootStatus } from 'libbotwrecomp.so';

const DOMAIN: number = 0x4D47;
const TAG: string = 'NX2M';
const F_RUNTIME: string = 'botwrecompandroid.ini';
const F_LAUNCHER: string = 'botwrecomp_launcher.ini';
const F_SETTINGS: string = 'settings.json';
const F_LOG: string = 'botwrecomp.log';
const F_STATUS: string = 'nx2m_status.json';

// one CLI command (EntryAbility decodes the Want parameter into AppStorage 'nx2m.cmd')
interface Nx2mCmd {
  seq: number;
  cmd: string;
  backend?: string;
  env?: string;
  keys?: string;
  name?: string;
}

// the shell writes this every poll tick; the CLI reads it (hdc file recv) to wait on states
interface Nx2mStatus {
  v: number;
  ts: number;
  boot: number;
  cmdSeq: number;
  started: boolean;
  backend: string;
  stage: string;
  frames: number;
  elapsed: number;
  inputUntil: number;
  inputActive: boolean;
  notice: string;
  logTail: string;
}

function decodeUtf8(bytes: Uint8Array): string {
  return util.TextDecoder.create('utf-8').decodeToString(bytes);
}

// value of `key = value` in an ini text ('' when absent)
function iniValue(text: string, key: string): string {
  const lines = text.split('\n');
  for (let i = 0; i < lines.length; i++) {
    const line = lines[i].trim();
    const eq = line.indexOf('=');
    if (eq < 0) continue;
    if (line.substring(0, eq).trim() === key) return line.substring(eq + 1).trim();
  }
  return '';
}

// replaces the `driver_env = ...` line of an ini text (appends one when the template has none)
function iniWithDriverEnv(text: string, env: string): string {
  const lines = text.split('\n');
  let found = false;
  for (let i = 0; i < lines.length; i++) {
    const eq = lines[i].indexOf('=');
    if (eq < 0) continue;
    if (lines[i].substring(0, eq).trim() === 'driver_env') {
      lines[i] = 'driver_env = ' + env;
      found = true;
      break;
    }
  }
  if (!found) lines.push('driver_env = ' + env);
  return lines.join('\n');
}

// settings.json is the old shell's JSON dump of every option; only its driver_env line is updated.
function jsonWithDriverEnv(text: string, env: string): string {
  const lines = text.split('\n');
  for (let i = 0; i < lines.length; i++) {
    const t = lines[i].trim();
    if (!t.startsWith('"driver_env"')) continue;
    const comma = t.endsWith(',') ? ',' : '';
    const lead = lines[i].substring(0, lines[i].indexOf('"'));
    lines[i] = lead + '"driver_env": "' + env + '"' + comma;
    return lines.join('\n');
  }
  return text;
}

// driver_env for the chosen backend: keep every other token (test ids, tuning flags), replace LARECOMP_BACKEND, and
// make sure MLN's Vulkan emission switch is on for the MLN-based lowerings (mln_abi_available() needs LARECOMP_MLN_VK)
// and gone for nvn.
//   nvn    : NVN backend (LARECOMP_BACKEND=nvn)
//   vulkan : MLN front end -> Vulkan lowering only (LARECOMP_BACKEND=mln, LARECOMP_MLN_VK=1).  No mln-mode presence:
//            the LARECOMP_MLN_DIRECT_* / LARECOMP_MLN_IMPL_* tokens are stripped so nothing of the direct Maleoon
//            renderer can be switched on from here.
//   mln    : MLN front end -> direct Maleoon lowering (LARECOMP_MLN_IMPL=direct).  May run the Vulkan lowering as a
//            debug shadow frame: LARECOMP_MLN_VK_SHADOW=1|0|compute (default 1 = on) can be passed via EnvExtra.
function envFor(env: string, backend: string): string {
  const out: string[] = [];
  const parts = env.split(' ');
  const mlnMode = backend === 'mln';
  for (let i = 0; i < parts.length; i++) {
    const t = parts[i].trim();
    if (t.length === 0) continue;
    if (t.startsWith('LARECOMP_BACKEND=') || t.startsWith('LARECOMP_MLN_VK=') ||
      t.startsWith('LARECOMP_MLN_IMPL=') || t.startsWith('LARECOMP_MLN_DIRECT=')) continue;
    if (!mlnMode && t.startsWith('LARECOMP_MLN_DIRECT_')) continue;   // direct (mln-mode) knobs never leak into nvn/vulkan
    out.push(t);
  }
  if (backend === 'nvn') {
    out.unshift('LARECOMP_BACKEND=nvn');
  } else if (backend === 'mln') {
    out.unshift('LARECOMP_BACKEND=mln', 'LARECOMP_MLN_VK=1', 'LARECOMP_MLN_IMPL=direct');
  } else {
    out.unshift('LARECOMP_BACKEND=mln', 'LARECOMP_MLN_VK=1');
  }
  return out.join(' ');
}

// driver_env -> backend key ('nvn' | 'vulkan' | 'mln')
function backendOf(env: string): string {
  const parts = env.toLowerCase().split(' ');
  let mln = false;
  let direct = false;
  for (let i = 0; i < parts.length; i++) {
    const t = parts[i].trim();
    if (t === 'larecomp_backend=mln' || t === 'larecomp_backend=1' || t === 'larecomp_backend=on' ||
      t === 'larecomp_backend=true') mln = true;
    if (t === 'larecomp_mln_impl=direct' || t === 'larecomp_mln_impl=maleoon' || t === 'larecomp_mln_impl=mln' ||
      t === 'larecomp_mln_impl=1') direct = true;
  }
  if (!mln) return 'nvn';
  return direct ? 'mln' : 'vulkan';
}

function backendLabel(b: string): string {
  if (b === 'vulkan') return 'Vulkan';
  if (b === 'mln') return 'Mln';
  return 'NVN';
}

@Entry
@Component
struct Index {
  @State started: boolean = false;
  @State backend: string = 'nvn';
  @State loaded: boolean = false;
  @State stage: string = '';
  @State frames: number = 0;
  @State elapsed: number = 0;
  @State logTail: string = '';
  @State notice: string = '';
  // CLI command pushed by EntryAbility from the Want parameter (aa start --ps nx2m <base64>)
  @StorageLink('nx2m.cmd') @Watch('onCmdChanged') cmdJson: string = '';
  private filesDir: string = '';
  private env: string = '';
  private poll: number = -1;
  private reApplied: boolean = false;
  private cmdSeq: number = 0;
  private boot: number = 0;
  private inputUntil: number = 0;
  private inputActive: boolean = false;

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  // Full-screen landscape without the system bars. Re-applied once the first frames arrive: creating SDL's window
  // resets them, which shrank the surface to 2442x939 on the phone without this.
  private async fullScreen(): Promise<void> {
    try {
      const win = await window.getLastWindow(this.context());
      await win.setWindowLayoutFullScreen(true);
      await win.setSpecificSystemBarEnabled('status', false);
      await win.setSpecificSystemBarEnabled('navigationIndicator', false);
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'window: %{public}s', String(e));
    }
  }

  private template(name: string): string {
    try {
      return decodeUtf8(this.context().resourceManager.getRawFileContentSync(name));
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'template %{public}s: %{public}s', name, String(e));
      return '';
    }
  }

  private writeText(path: string, text: string): void {
    const f = fs.openSync(path, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
    try {
      fs.writeSync(f.fd, text);
    } finally {
      fs.closeSync(f);
    }
  }

  // The existing runtime ini's driver_env is the current state (what the last start or the PC tool wrote).
  private loadState(): void {
    let rt = '';
    try {
      if (fs.accessSync(this.filesDir + '/' + F_RUNTIME)) rt = fs.readTextSync(this.filesDir + '/' + F_RUNTIME);
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'read ini: %{public}s', String(e));
    }
    // The ini's driver_env only tells which backend ran last; the env of a new start is clean (LARECOMP_BACKEND +
    // LARECOMP_MLN_VK) unless the start command carries extra tokens. Old test tags (LARECOMP_TEST_ID/CODE) left in
    // the file must not leak into the next run's overlay header.
    this.env = '';
    if (rt.length === 0) rt = this.template(F_RUNTIME);
    this.backend = backendOf(iniValue(rt, 'driver_env'));
    this.logTail = this.readLogTail();
  }

  private choose(b: string): void {
    if (this.started) return;
    this.backend = b;
  }

  private async startGame(extraEnv: string = ''): Promise<void> {
    if (this.started) return;
    this.notice = '';
    try {
      const env = envFor(extraEnv, this.backend);
      const rt = this.template(F_RUNTIME);
      const launcher = this.template(F_LAUNCHER);
      if (rt.length === 0 || launcher.length === 0) throw new Error('缺少 rawfile 模板');
      this.writeText(this.filesDir + '/' + F_RUNTIME, iniWithDriverEnv(rt, env));
      this.writeText(this.filesDir + '/' + F_LAUNCHER, launcher);
      const settings = this.template(F_SETTINGS);
      if (settings.length > 0) this.writeText(this.filesDir + '/' + F_SETTINGS, jsonWithDriverEnv(settings, env));
      this.env = env;
      hilog.info(DOMAIN, TAG, 'start: backend=%{public}s driver_env=%{public}s', this.backend, env);
      await this.fullScreen();
      // Re-run start(): it reads console_mode / frame_rate from the launcher ini just written.
      const r = botw.start(this.filesDir);
      hilog.info(DOMAIN, TAG, '%{public}s', r);
      this.started = true;
      this.startPoll();
    } catch (e) {
      this.notice = '启动失败: ' + String(e);
      hilog.error(DOMAIN, TAG, 'startGame: %{public}s', String(e));
    }
  }

  private startPoll(): void {
    if (this.poll >= 0) clearInterval(this.poll);
    this.poll = setInterval(() => { this.refresh(); }, 500);
    this.refresh();
  }

  private refresh(): void {
    try {
      this.loaded = botw.isStarted();
      const s: BootStatus = botw.bootStatus();
      this.stage = s.stage;
      this.frames = Math.round(s.frames);
      this.elapsed = s.elapsed;
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'boot status: %{public}s', String(e));
    }
    if (this.inputActive && this.frames >= this.inputUntil + 2) {
      // the scripted sequence is over: drop LARECOMP_INPUT so the runtime stops treating this as a test run
      this.inputActive = false;
      botw.setEnv('LARECOMP_INPUT', '');
    }
    this.logTail = this.readLogTail();
    if (!this.reApplied && this.frames > 0) {
      this.reApplied = true;
      this.fullScreen();
    }
    this.writeStatus();
  }

  // ---- CLI channel: commands from the ability Want (AppStorage 'nx2m.cmd'), status out to nx2m_status.json ----
  onCmdChanged(): void {
    this.executeCmd(this.cmdJson);
  }

  private executeCmd(text: string): void {
    try {
      const c = JSON.parse(text) as Nx2mCmd;
      if (!c || !(c.seq > this.cmdSeq)) return;
      this.cmdSeq = c.seq;
      const cmd = c.cmd ? c.cmd : '';
      hilog.info(DOMAIN, TAG, 'cmd %{public}s seq=%{public}d', cmd, c.seq);
      if (cmd === 'start') {
        if (c.backend === 'nvn' || c.backend === 'vulkan' || c.backend === 'mln') this.backend = c.backend;
        if (c.backend === 'mln-vk' || c.backend === 'mln_direct') this.backend = c.backend === 'mln-vk' ? 'vulkan' : 'mln';
        if (!this.started) this.startGame(c.env ? c.env : '');
      } else if (cmd === 'input') {
        if (this.started) this.scheduleInput(c.keys ? c.keys : '');
      } else if (cmd === 'stop') {
        this.context().terminateSelf();
      } else if (cmd === 'capture') {
        // host-triggered native capture: mln_direct_shadow polls filesDir/direct_capture.req every frame
        this.writeText(this.filesDir + '/direct_capture.req', '1');
        this.notice = 'capture:ok';
      } else if (cmd === 'save_snap' || cmd === 'save_restore' || cmd === 'save_del') {
        this.saveOp(cmd, c.name ? c.name : '');
      }
      this.writeStatus();   // before startGame the 500 ms poll is not running yet: report the command's result now
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'cmd: %{public}s', String(e));
    }
  }

  // ---- save points: filesDir/save <-> filesDir/save-points/<name> ----
  // The game's save (files/save/save_0: 5 auto slots + 1 manual, option.sav, tracker) is owned by the app uid; hdc shell
  // (uid 2000) can read it but not write it. So snapshots are copied here, in the shell process, before the game starts.
  // Tests therefore never lose a point to BOTW's autosave (it keeps cycling the 5 auto slots of files/save only).
  private copyTree(src: string, dst: string): void {
    if (!fs.accessSync(dst)) fs.mkdirSync(dst, true);
    const names = fs.listFileSync(src);
    for (let i = 0; i < names.length; i++) {
      const a = src + '/' + names[i];
      const b = dst + '/' + names[i];
      const st = fs.statSync(a);
      if (st.isDirectory()) {
        this.copyTree(a, b);
      } else {
        fs.copyFileSync(a, b);
      }
    }
  }

  // rmdirSync refuses a non-empty directory (13900032): remove the children first, and let errors reach the caller
  private removeTree(p: string): void {
    if (!fs.accessSync(p)) return;
    if (fs.statSync(p).isDirectory()) {
      const names = fs.listFileSync(p);
      for (let i = 0; i < names.length; i++) this.removeTree(p + '/' + names[i]);
      fs.rmdirSync(p);
    } else {
      fs.unlinkSync(p);
    }
  }

  private safePointName(name: string): string {
    const ok = 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-';
    let out = '';
    for (let i = 0; i < name.length && out.length < 40; i++) {
      out += ok.indexOf(name.charAt(i)) >= 0 ? name.charAt(i) : '_';
    }
    return out;
  }

  private saveOp(op: string, rawName: string): void {
    if (this.started) { this.notice = op + ':err:game already running'; return; }
    const name = this.safePointName(rawName);
    if (name.length === 0) { this.notice = op + ':err:empty name'; return; }
    const root = this.filesDir + '/save';
    const points = this.filesDir + '/save-points';
    const point = points + '/' + name;
    try {
      if (!fs.accessSync(points)) fs.mkdirSync(points, true);
      if (op === 'save_snap') {
        if (!fs.accessSync(root)) { this.notice = 'save_snap:err:no files/save'; return; }
        this.removeTree(point);
        this.copyTree(root, point);
        this.notice = 'save_snap:ok:' + name;
      } else if (op === 'save_restore') {
        if (!fs.accessSync(point)) { this.notice = 'save_restore:err:no point ' + name; return; }
        // keep what is on the device right now (the last run's autosaves) before overwriting it
        if (fs.accessSync(root)) {
          this.removeTree(points + '/_pre-restore');
          this.copyTree(root, points + '/_pre-restore');
        }
        this.removeTree(root);
        this.copyTree(point, root);
        this.notice = 'save_restore:ok:' + name;
      } else if (op === 'save_del') {
        this.removeTree(point);
        this.notice = 'save_del:ok:' + name;
      }
    } catch (e) {
      this.notice = op + ':err:' + String(e);
    }
    hilog.info(DOMAIN, TAG, 'saveOp %{public}s', this.notice);
  }

  // Scripted buttons through the runtime's own LARECOMP_INPUT ("<frame>:<BUTTON>:<frames>,..." absolute frames):
  // keys = comma-separated steps "NAME[:frames]", optional "+" combos ("UP+A:6"), WAIT:<frames> only advances time.
  // Each step is converted to frames counted from the current renderer frame (bootStatus().frames is the same
  // counter input_frame() gets), so the CLI never needs to know the absolute frame.
  private scheduleInput(keys: string): void {
    let s: BootStatus;
    try {
      s = botw.bootStatus();
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'input: boot status: %{public}s', String(e));
      return;
    }
    let cursor = Math.round(s.frames) + 8;   // a few frames of margin for the next input_frame() poll
    const parts = keys.split(',');
    const out: string[] = [];
    for (let i = 0; i < parts.length; i++) {
      const tok = parts[i].trim();
      if (tok.length === 0) continue;
      let name = tok;
      let len = 5;
      const colon = tok.indexOf(':');
      if (colon >= 0) {
        name = tok.substring(0, colon).trim();
        const n = Number.parseInt(tok.substring(colon + 1).trim());
        if (!Number.isNaN(n) && n > 0) len = n;
      }
      if (name === 'WAIT') {
        cursor += len;
        continue;
      }
      const btns = name.split('+');
      for (let j = 0; j < btns.length; j++) {
        const b = btns[j].trim().toUpperCase();
        if (b.length > 0) out.push(cursor.toString() + ':' + b + ':' + len.toString());
      }
      cursor += len + 4;
    }
    if (out.length === 0) return;
    const spec = out.join(',');
    botw.setEnv('LARECOMP_INPUT', spec);
    this.inputUntil = cursor;
    this.inputActive = true;
    hilog.info(DOMAIN, TAG, 'input: %{public}s -> %{public}s', keys, spec);
  }

  private writeStatus(): void {
    try {
      const st: Nx2mStatus = {
        v: 1, ts: Date.now(), boot: this.boot, cmdSeq: this.cmdSeq, started: this.started,
        backend: this.backend, stage: this.stage, frames: this.frames, elapsed: this.elapsed,
        inputUntil: this.inputUntil, inputActive: this.inputActive, notice: this.notice, logTail: this.logTail,
      };
      this.writeText(this.filesDir + '/' + F_STATUS, JSON.stringify(st));
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'status: %{public}s', String(e));
    }
  }

  // Last non-empty line of botwrecomp.log: only the tail of the file is read (it grows to several MB per run).
  private readLogTail(): string {
    const path = this.filesDir + '/' + F_LOG;
    try {
      if (!fs.accessSync(path)) return '';
      const size = fs.statSync(path).size;
      if (size <= 0) return '';
      const len = Math.min(1200, size);
      const buf = new ArrayBuffer(len);
      const f = fs.openSync(path, fs.OpenMode.READ_ONLY);
      try {
        fs.readSync(f.fd, buf, { offset: size - len, length: len });
      } finally {
        fs.closeSync(f);
      }
      const lines = decodeUtf8(new Uint8Array(buf)).split('\n');
      for (let i = lines.length - 1; i >= 1; i--) {   // line 0 may start mid-character
        const s = lines[i].trim();
        if (s.length > 0) return s;
      }
    } catch (e) {
      // (a log being written; the next poll tries again)
    }
    return '';
  }

  // The one status line: backend / state (loaded, boot stage or frames) / log tail.
  private status(): string {
    let tail = this.logTail;
    if (tail.length > 140) tail = tail.substring(0, 140) + '…';
    if (tail.length === 0) tail = '无';
    if (!this.started) return '后端 ' + backendLabel(this.backend) + ' · 未启动 · 日志尾: ' + tail;
    let state = '未加载';
    if (this.loaded) state = this.frames > 0 ? ('运行中 ' + this.frames + ' 帧') : (this.stage.length > 0 ? this.stage : '启动中');
    return '后端 ' + backendLabel(this.backend) + ' · ' + state + ' ' + this.elapsed.toFixed(1) + 's · 日志尾: ' + tail;
  }

  aboutToAppear(): void {
    this.filesDir = this.context().filesDir;
    this.boot = Date.now();
    this.loadState();
    if (this.cmdJson.length > 0) this.executeCmd(this.cmdJson);   // cold start with a CLI command in the Want
    this.writeStatus();
  }

  aboutToDisappear(): void {
    if (this.poll >= 0) clearInterval(this.poll);
    this.poll = -1;
  }

  @Builder
  private BackendButton(value: string, label: string) {
    Button(label)
      .fontSize(20)
      .fontWeight(this.backend === value ? FontWeight.Bolder : FontWeight.Normal)
      .height(52)
      .width(150)
      .backgroundColor(this.backend === value
        ? (value === 'mln' ? '#2E8B57' : (value === 'vulkan' ? '#7A5BD5' : '#3A7BD5'))
        : '#22262C')
      .fontColor(this.backend === value ? '#FFFFFF' : '#9AA4B2')
      .borderRadius(10)
      .border({ width: 1, color: this.backend === value ? '#88FFFFFF' : '#33FFFFFF' })
      .onClick(() => { this.choose(value); })
  }

  build() {
    Stack() {
      if (this.started) {
        // SDL3's OHOS backend owns this surface and dlopen()s libmain.so (the botwrecomp runtime) when it is created.
        XComponent({ id: 'SDL_XComponent', type: XComponentType.SURFACE, libraryname: 'SDL3' })
          .width('100%')
          .height('100%')
          .focusable(true)
          .defaultFocus(true)
      }
      if (!this.started) {
        Column() {
          Text('NX2Maleoon')
            .fontSize(40)
            .fontWeight(FontWeight.Bolder)
            .fontColor('#F2F2F2')
          Text('旷野之息 1.9.0 · botwrecomp')
            .fontSize(16)
            .fontColor('#A0A8B0')
            .margin({ top: 6 })
          Row({ space: 16 }) {
            this.BackendButton('nvn', 'NVN')
            this.BackendButton('vulkan', 'Vulkan')
            this.BackendButton('mln', 'Mln')
          }
          .margin({ top: 36 })
          Button('开始游戏')
            .fontSize(24)
            .fontWeight(FontWeight.Bold)
            .height(64)
            .width(260)
            .backgroundColor('#3A7BD5')
            .fontColor('#FFFFFF')
            .margin({ top: 40 })
            .onClick(() => { this.startGame(); })
          if (this.notice.length > 0) {
            Text(this.notice)
              .fontSize(14)
              .fontColor('#FF6B6B')
              .margin({ top: 10 })
          }
          Text(this.status())
            .fontSize(14)
            .fontColor('#8892A0')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .textAlign(TextAlign.Center)
            .width('100%')
            .padding({ left: 24, right: 24 })
            .margin({ top: 30 })
        }
        .width('100%')
        .height('100%')
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
      } else if (this.frames <= 0) {
        // Boot feedback while the runtime has not drawn its first frame yet; gone once the game shows.
        Text(this.status())
          .fontSize(13)
          .fontColor('#C8D0DC')
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .padding({ left: 14, right: 14, top: 6, bottom: 6 })
          .backgroundColor('#99000000')
          .borderRadius(6)
          .position({ x: 12, y: 10 })
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Color.Black)
  }
}