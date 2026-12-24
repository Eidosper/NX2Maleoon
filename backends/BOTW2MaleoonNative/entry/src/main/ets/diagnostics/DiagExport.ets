// One-tap diagnostic package: runtime logs, launcher/runtime configs, crash diagnostics and (explicitly) every file
// under files/save. The export confirmation dialog in SettingsPanel says 诊断包含存档 before anything is written.
// A copy is kept in files/diagnostics/ (as the settings text states) and the player can also choose where to save it
// through the system document picker.
import { fileIo as fs, picker } from '@kit.CoreFileKit';
import { zlib } from '@kit.BasicServicesKit';
import { common, bundleManager } from '@kit.AbilityKit';

function ensureDir(dir: string): void {
  if (!fs.accessSync(dir)) fs.mkdirSync(dir, true);
}

function selfBundle(): string {
  try {
    return bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT).name;
  } catch (e) {
    return 'nx2h.u000000.botw';
  }
}

function removeDir(dir: string): void {
  if (fs.accessSync(dir)) fs.rmdirSync(dir);
}

function two(n: number): string {
  return n < 10 ? '0' + n : String(n);
}

function stamp(d: Date): string {
  return '' + d.getFullYear() + two(d.getMonth() + 1) + two(d.getDate()) + '-' + two(d.getHours()) + two(d.getMinutes()) +
    two(d.getSeconds());
}

function listFiles(dir: string): string[] {
  if (!fs.accessSync(dir)) return [];
  try {
    return fs.listFileSync(dir, { recursion: true }).map((p: string) => p.startsWith('/') ? p.substring(1) : p);
  } catch (e) {
    return [];
  }
}

function copyTree(src: string, dst: string): number {
  const files = listFiles(src);
  if (files.length === 0) return 0;
  ensureDir(dst);
  let n = 0;
  for (const rel of files) {
    const from = src + '/' + rel;
    const to = dst + '/' + rel;
    const cut = to.lastIndexOf('/');
    ensureDir(to.substring(0, cut));
    try {
      if (fs.statSync(from).isDirectory()) continue;
      fs.copyFileSync(from, to);
      n++;
    } catch (e) {
      // Skip an unreadable single file; the rest of the package is still useful.
    }
  }
  return n;
}

function copyOne(src: string, dst: string): boolean {
  try {
    if (!fs.accessSync(src)) return false;
    if (fs.statSync(src).isDirectory()) return false;
    const cut = dst.lastIndexOf('/');
    ensureDir(dst.substring(0, cut));
    fs.copyFileSync(src, dst);
    return true;
  } catch (e) {
    return false;
  }
}

function copyStream(fromFd: number, toFd: number): void {
  const buf = new ArrayBuffer(1024 * 1024);
  for (;;) {
    const n = fs.readSync(fromFd, buf);
    if (n <= 0) break;
    fs.writeSync(toFd, buf, { length: n });
  }
}

export class DiagSummary {
  name: string = '';
  logFiles: number = 0;
  saveFiles: number = 0;
  localPath: string = '';
  picked: boolean = false;
}

export class SeedExportSummary {
  name: string = '';
  localPath: string = '';
  picked: boolean = false;
  bytes: number = 0;
}

// Copies the runtime's portable BOTWSEED1 file for the given namespace (non-RT: files/cache/pipeline-seed.bin,
// RT: files/cache/pipeline-seed-rt.bin) to files/seed-exports/ and offers the system save picker. No server upload:
// the player shares the .bws file through QQ groups or other channels.
export async function exportPipelineSeed(context: common.UIAbilityContext, rt: boolean = false): Promise<SeedExportSummary> {
  const files = context.filesDir;
  const suffix = rt ? '-rt' : '';
  const src = files + '/cache/pipeline-seed' + suffix + '.bin';
  if (!fs.accessSync(src)) {
    throw new Error(rt
      ? '还没有可导出的光追种子，请先开启「光线追踪」与「管线预热」，重启游戏并正常游玩后再导出'
      : '还没有可导出的种子，请先进入游戏正常游玩（建议通关后）再导出');
  }
  const size = fs.statSync(src).size;
  if (size <= 64) throw new Error('种子文件为空，请先进入游戏正常游玩一段时间');
  const out = new SeedExportSummary();
  out.name = 'BotW-Recomp-Seed' + (rt ? '-RT' : '') + '-' + stamp(new Date()) + '.bws';
  out.bytes = size;

  const exportDir = files + '/seed-exports';
  ensureDir(exportDir);
  const local = exportDir + '/' + out.name;
  fs.copyFileSync(src, local);
  out.localPath = local;

  const options = new picker.DocumentSaveOptions();
  options.newFileNames = [out.name];
  const uris = await new picker.DocumentViewPicker(context).save(options);
  if (uris.length > 0) {
    const from = fs.openSync(local, fs.OpenMode.READ_ONLY);
    const to = fs.openSync(uris[0], fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
    try {
      copyStream(from.fd, to.fd);
      out.picked = true;
    } finally {
      fs.closeSync(from);
      fs.closeSync(to);
    }
  }
  return out;
}

export class SeedImportSummary {
  name: string = '';
  bytes: number = 0;
  picked: boolean = false;
  rt: boolean = false;
}

// Returns the seed's rt_mode field (byte offset 36, little-endian uint32) after checking the BOTWSEED magic; -1 if the
// file is not a BOTW seed. The launcher routes non-RT and RT seeds to separate import files so their stats never mix.
function readSeedRtMode(path: string): number {
  const file = fs.openSync(path, fs.OpenMode.READ_ONLY);
  try {
    const buf = new ArrayBuffer(64);
    const n = fs.readSync(file.fd, buf);
    if (n < 64) return -1;
    const bytes = new Uint8Array(buf);
    const magic = 'BOTWSEED';
    for (let i = 0; i < 8; i++) {
      if (bytes[i] !== magic.charCodeAt(i)) return -1;
    }
    const dv = new DataView(buf);
    return dv.getUint32(36, true);
  } finally {
    fs.closeSync(file);
  }
}

// Lets the player pick a .bws seed shared in a QQ group / cloud drive. The seed header says whether it belongs to
// the non-RT or RT namespace (rt_mode); it is copied to files/cache/pipeline-seed-import[-rt].bin and merged on the
// next launch of that mode (portable keys only; the phone still compiles its own driver pipelines), never touching
// saves.
export async function importPipelineSeed(context: common.UIAbilityContext): Promise<SeedImportSummary> {
  const files = context.filesDir;
  const options = new picker.DocumentSelectOptions();
  options.maxSelectNumber = 1;
  options.fileSuffixFilters = ['.bws'];
  const uris = await new picker.DocumentViewPicker(context).select(options);
  const out = new SeedImportSummary();
  if (uris.length === 0) return out;
  let size = 0;
  try {
    size = fs.statSync(uris[0]).size;
  } catch (e) {
    throw new Error('无法读取所选种子文件的大小');
  }
  if (size <= 64) throw new Error('种子文件太小，不是有效的 .bws 种子');
  if (size > 24 * 1024 * 1024) throw new Error('种子文件过大（上限 24 MB）');
  const mode = readSeedRtMode(uris[0]);
  if (mode !== 0 && mode !== 1) throw new Error('不是有效的 BOTW 种子（文件头校验失败）');
  const rt = mode === 1;
  ensureDir(files + '/cache');
  const dst = files + '/cache/pipeline-seed-import' + (rt ? '-rt' : '') + '.bin';
  const from = fs.openSync(uris[0], fs.OpenMode.READ_ONLY);
  const to = fs.openSync(dst, fs.OpenMode.WRITE_ONLY | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
  try {
    copyStream(from.fd, to.fd);
  } finally {
    fs.closeSync(from);
    fs.closeSync(to);
  }
  const cut = uris[0].lastIndexOf('/');
  out.name = cut >= 0 ? uris[0].substring(cut + 1) : uris[0];
  out.bytes = size;
  out.picked = true;
  out.rt = rt;
  return out;
}

// Builds files/diagnostics/BotW-Diagnostics-<stamp>.zip and offers to save a copy via the document picker.
// Returns the summary; picked=false when the user cancelled the picker (the local copy is still kept).
export async function exportDiagnosticPackage(context: common.UIAbilityContext): Promise<DiagSummary> {
  const files = context.filesDir;
  const work = context.cacheDir + '/diag-export';
  removeDir(work);
  const name = 'BotW-Diagnostics-' + stamp(new Date()) + '.zip';
  const stage = work + '/BotW-Diagnostics';
  ensureDir(stage + '/logs');
  ensureDir(stage + '/config');
  ensureDir(stage + '/diagnostics');
  ensureDir(stage + '/save');

  const out = new DiagSummary();
  out.name = name;

  // Logs: runtime log at the data root plus a few small named logs from the legacy files/android folder.
  // Never copy files/android recursively: old debug installs can hold tens of GB of pass dumps, screenshots and
  // shader caches there, which froze the UI thread (and the whole app) during export.
  let logs = 0;
  if (copyOne(files + '/botwrecomp.log', stage + '/logs/botwrecomp.log')) logs++;
  for (const f of ['botw-native.log', 'env.txt', 'laylist.txt', 'wb_probe.txt', 'atm.txt', 'atm_state.txt']) {
    if (copyOne(files + '/android/' + f, stage + '/logs/android/' + f)) logs++;
  }
  // Previous diagnostic packages are zips themselves; do not nest them (they live in files/diagnostics/ already).
  out.logFiles = logs;

  // Configs and version/probe files.
  for (const f of ['settings.json', 'env.txt', 'botwrecompandroid.ini', 'botwrecomp_launcher.ini', 'game_version.txt',
    'native-faults.json']) {
    copyOne(files + '/' + f, stage + '/config/' + f);
  }
  if (copyOne(files + '/native-faults.json', stage + '/diagnostics/native-faults.json')) { /* also at diagnostics/ */ }
  // Capability / topology / load-test probe outputs written by the runtime in files/cache/.
  for (const f of ['xeg-caps.txt', 'soc-topology.txt', 'load-test.txt']) {
    copyOne(files + '/cache/' + f, stage + '/diagnostics/' + f);
  }
  if (copyOne(files + '/cache/pipeline-stats.txt', stage + '/diagnostics/pipeline-stats.txt')) { /* non-RT seed stats */ }
  if (copyOne(files + '/cache/pipeline-stats-rt.txt', stage + '/diagnostics/pipeline-stats-rt.txt')) { /* RT seed stats */ }
  if (copyOne(files + '/cache/pipeline-import-status.txt', stage + '/diagnostics/pipeline-import-status.txt')) { /* last non-RT seed import */ }
  if (copyOne(files + '/cache/pipeline-import-status-rt.txt', stage + '/diagnostics/pipeline-import-status-rt.txt')) { /* last RT seed import */ }

  // Saves: the whole live save tree (files/save includes save_0 and any in-app backups).
  out.saveFiles = copyTree(files + '/save', stage + '/save');

  try {
    const manifest = 'BOTWRecomp HarmonyOS 诊断包\n' +
      '生成时间: ' + new Date().toString() + '\n' +
      '包名: ' + selfBundle() + '\n' +
      '诊断包含存档: 是（save/ 目录，共 ' + out.saveFiles + ' 个文件）\n' +
      '日志文件数: ' + out.logFiles + '\n';
    const mf = fs.openSync(stage + '/manifest.txt', fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
    fs.writeSync(mf.fd, manifest);
    fs.closeSync(mf);

    const zip = work + '/' + name;
    await zlib.compressFile(stage, zip, { level: zlib.CompressLevel.COMPRESS_LEVEL_DEFAULT_COMPRESSION });

    // Local copy in files/diagnostics/ so it survives even if the user cancels the system picker.
    const diagDir = files + '/diagnostics';
    ensureDir(diagDir);
    const local = diagDir + '/' + name;
    fs.copyFileSync(zip, local);
    out.localPath = local;

    const options = new picker.DocumentSaveOptions();
    options.newFileNames = [name];
    const uris = await new picker.DocumentViewPicker(context).save(options);
    if (uris.length > 0) {
      const from = fs.openSync(zip, fs.OpenMode.READ_ONLY);
      const to = fs.openSync(uris[0], fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      try {
        copyStream(from.fd, to.fd);
        out.picked = true;
      } finally {
        fs.closeSync(from);
        fs.closeSync(to);
      }
    }
  } finally {
    removeDir(work);
  }
  return out;
}
// ---- Video > 3D LUT import (OHOS runtime reads files/lut.cube in exec.c post_process) ----
export class LutImportSummary {
  picked: boolean = false;
  name: string = '';
  bytes: number = 0;
}

export async function importLutFile(context: common.UIAbilityContext): Promise<LutImportSummary> {
  const files = context.filesDir;
  const options = new picker.DocumentSelectOptions();
  options.maxSelectNumber = 1;
  options.fileSuffixFilters = ['.cube'];
  const uris = await new picker.DocumentViewPicker(context).select(options);
  const out = new LutImportSummary();
  if (uris.length === 0) return out;
  let size = 0;
  try {
    size = fs.statSync(uris[0]).size;
  } catch (e) {
    throw new Error('无法读取所选 LUT 文件的大小');
  }
  if (size <= 64) throw new Error('LUT 文件太小，不是有效的 .cube 文件');
  if (size > 32 * 1024 * 1024) throw new Error('LUT 文件过大（上限 32 MB）');
  const dst = files + '/lut.cube';
  const from = fs.openSync(uris[0], fs.OpenMode.READ_ONLY);
  const to = fs.openSync(dst, fs.OpenMode.WRITE_ONLY | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
  try {
    copyStream(from.fd, to.fd);
  } finally {
    fs.closeSync(from);
    fs.closeSync(to);
  }
  const cut = uris[0].lastIndexOf('/');
  out.name = cut >= 0 ? uris[0].substring(cut + 1) : uris[0];
  out.bytes = size;
  out.picked = true;
  try {
    const mf = fs.openSync(files + '/lut.name', fs.OpenMode.WRITE_ONLY | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
    fs.writeSync(mf.fd, out.name);
    fs.closeSync(mf);
  } catch (e) {
    // (display name is optional)
  }
  return out;
}

export function lutStatusSummary(filesDir: string): string {
  const cube = filesDir + '/lut.cube';
  try {
    if (!fs.accessSync(cube)) return '尚未导入 LUT（默认关闭 3D LUT，不影响当前画面）';
    const st = fs.statSync(cube);
    let name = 'lut.cube';
    try {
      if (fs.accessSync(filesDir + '/lut.name')) {
        const n = fs.readTextSync(filesDir + '/lut.name');
        if (n.length > 0) name = n;
      }
    } catch (e) { /* ignore */ }
    return '已导入：' + name + '（' + Math.max(1, Math.round(st.size / 1024)) + ' KB；由运行时解析 LUT_3D_SIZE）';
  } catch (e) {
    return '尚未导入 LUT';
  }
}
