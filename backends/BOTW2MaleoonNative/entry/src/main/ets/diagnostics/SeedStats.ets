// Reads the runtime's prewarm/seed collection stats for the launcher and the diagnostics page.
// RT and non-RT are two independent namespaces: non-RT uses cache/pipeline-* (original paths), RT uses
// cache/pipeline-*-rt (aligned with TOTK). The runtime decides the namespace from the device actually being created
// with the Vulkan RT extensions, and writes stats/seed/import-status files beside the learned list.
import { fileIo as fs } from '@kit.CoreFileKit';

export class SeedStats {
  rt: boolean = false;
  count: number = 0;
  usesTotal: number = 0;
  usesMax: number = 0;
  sessionNew: number = 0;
  sessionHits: number = 0;
  cap: number = 0;
  maxCap: number = 18432;
  seedReady: boolean = false;
  seedBytes: number = 0;
  updated: number = 0;
  importPending: boolean = false;
  importResult: string = '';
  importIncoming: number = 0;
  importAdded: number = 0;
  importDuplicates: number = 0;
  importTotal: number = 0;
  importUpdated: number = 0;
}

export function loadSeedStats(filesDir: string, rt: boolean = false): SeedStats {
  const out = new SeedStats();
  out.rt = rt;
  const suffix = rt ? '-rt' : '';
  try {
    const path = filesDir + '/cache/pipeline-stats' + suffix + '.txt';
    if (fs.accessSync(path)) {
      const lines = fs.readTextSync(path).split('\n');
      for (let i = 0; i < lines.length; i++) {
        const line = lines[i].trim();
        const eq = line.indexOf('=');
        if (eq <= 0) continue;
        const k = line.substring(0, eq).trim();
        const v = line.substring(eq + 1).trim();
        const n = parseInt(v);
        if (k === 'count') out.count = isNaN(n) ? 0 : n;
        else if (k === 'uses_total') out.usesTotal = isNaN(n) ? 0 : n;
        else if (k === 'uses_max') out.usesMax = isNaN(n) ? 0 : n;
        else if (k === 'session_new') out.sessionNew = isNaN(n) ? 0 : n;
        else if (k === 'session_hits') out.sessionHits = isNaN(n) ? 0 : n;
        else if (k === 'cap') out.cap = isNaN(n) ? 0 : n;
        else if (k === 'max_cap') out.maxCap = isNaN(n) || n <= 0 ? 18432 : n;
        else if (k === 'seed_bytes') out.seedBytes = isNaN(n) ? 0 : n;
        else if (k === 'updated') out.updated = isNaN(n) ? 0 : n;
      }
    }
  } catch (e) {
    // (no stats yet: the game has not run/collected anything)
  }
  if (out.maxCap <= 0) out.maxCap = 18432;
  try {
    const seed = filesDir + '/cache/pipeline-seed' + suffix + '.bin';
    if (fs.accessSync(seed)) {
      const size = fs.statSync(seed).size;
      out.seedBytes = size;
      out.seedReady = size > 64;
    }
  } catch (e) {
    out.seedReady = false;
  }
  try {
    out.importPending = fs.accessSync(filesDir + '/cache/pipeline-seed-import' + suffix + '.bin');
  } catch (e) {
    out.importPending = false;
  }
  try {
    const statusPath = filesDir + '/cache/pipeline-import-status' + suffix + '.txt';
    if (fs.accessSync(statusPath)) {
      const lines = fs.readTextSync(statusPath).split('\n');
      for (let i = 0; i < lines.length; i++) {
        const line = lines[i].trim();
        const eq = line.indexOf('=');
        if (eq <= 0) continue;
        const k = line.substring(0, eq).trim();
        const v = line.substring(eq + 1).trim();
        const n = parseInt(v);
        if (k === 'result') out.importResult = v;
        else if (k === 'incoming') out.importIncoming = isNaN(n) ? 0 : n;
        else if (k === 'added') out.importAdded = isNaN(n) ? 0 : n;
        else if (k === 'duplicates') out.importDuplicates = isNaN(n) ? 0 : n;
        else if (k === 'total') out.importTotal = isNaN(n) ? 0 : n;
        else if (k === 'updated') out.importUpdated = isNaN(n) ? 0 : n;
      }
    }
  } catch (e) {
    // (no import yet)
  }
  return out;
}