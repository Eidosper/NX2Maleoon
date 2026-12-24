// Readers for the runtime's cache/soc-topology.txt (ohos_soc.c) and cache/load-test.txt (ohos_loadtest.c).
// They only parse files written by the last runtime start / load test; missing files report present=false.
import fs from '@ohos.file.fs';

export class CpuCluster {
  name: string = '';
  cpus: string = '';
  maxKhz: number = 0;
  firstCpu: number = 0;
  midCpu: number = 0;
}

export class SocStats {
  present: boolean = false;
  model: string = '';
  hardware: string = '';
  logical: number = 0;
  online: number = 0;
  clusterCount: number = 0;
  smt: boolean = false;
  affinitySupported: boolean = false;
  profile: string = 'off';
  effective: boolean = false;
  updated: string = '';
  clusters: CpuCluster[] = [];

  summary(): string {
    if (!this.present) return '尚未探测：启动一次游戏后写入 cache/soc-topology.txt';
    const parts: string[] = [];
    for (let i = 0; i < this.clusters.length; i++) {
      const c = this.clusters[i];
      const ghz = c.maxKhz > 0 ? ' @ ' + (c.maxKhz / 1000000).toFixed(2) + ' GHz' : '';
      parts.push(c.name + ' ' + c.cpus + ghz);
    }
    return 'SoC: ' + this.model + (this.hardware.length > 0 && this.hardware !== this.model ? ' / ' + this.hardware : '') +
      '\n逻辑 CPU: ' + this.logical + ' · 在线: ' + this.online + ' · 丛集: ' + this.clusterCount +
      (this.smt ? ' · 含 SMT 兄弟线程' : '') +
      '\n' + parts.join('\n');
  }
}

function readKv(path: string): Map<string, string> | null {
  try {
    if (!fs.accessSync(path)) return null;
    const text = fs.readTextSync(path);
    const kv: Map<string, string> = new Map<string, string>();
    const lines = text.split('\n');
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i].trim();
      const eq = line.indexOf('=');
      if (eq <= 0) continue;
      kv.set(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
    }
    return kv;
  } catch (e) {
    return null;
  }
}

export function loadSocStats(filesDir: string): SocStats {
  const out = new SocStats();
  const kv = readKv(filesDir + '/cache/soc-topology.txt');
  if (kv === null || kv.get('magic') !== 'BOTWSOC1') return out;
  out.present = true;
  out.model = kv.get('model') ?? 'unknown';
  out.hardware = kv.get('hardware') ?? '';
  out.logical = parseInt(kv.get('logical') ?? '0') || 0;
  out.online = parseInt(kv.get('online') ?? '0') || 0;
  out.clusterCount = parseInt(kv.get('clusters') ?? '0') || 0;
  out.smt = (kv.get('smt') ?? '0') === '1';
  out.affinitySupported = (kv.get('affinity_supported') ?? '0') === '1';
  out.profile = kv.get('affinity_profile') ?? 'off';
  out.effective = (kv.get('affinity_effective') ?? '0') === '1';
  out.updated = kv.get('updated') ?? '';
  for (let i = 0; i < out.clusterCount; i++) {
    const c = new CpuCluster();
    c.name = kv.get('cluster' + i + '_name') ?? ('cluster' + i);
    c.cpus = kv.get('cluster' + i + '_cpus') ?? '';
    c.maxKhz = parseInt(kv.get('cluster' + i + '_max_khz') ?? '0') || 0;
    c.firstCpu = parseInt(kv.get('cluster' + i + '_first_cpu') ?? '0') || 0;
    c.midCpu = parseInt(kv.get('cluster' + i + '_mid_cpu') ?? '0') || 0;
    out.clusters.push(c);
  }
  return out;
}

export class LoadTestStats {
  present: boolean = false;
  status: string = '';
  requestedSeconds: number = 0;
  sampledSeconds: number = 0;
  frames: number = 0;
  fpsAvg: number = 0;
  frametimeAvgMs: number = 0;
  frametimeP50Ms: number = 0;
  frametimeP95Ms: number = 0;
  frametimeP99Ms: number = 0;
  frametimeMinMs: number = 0;
  frametimeMaxMs: number = 0;
  low1Fps: number = 0;
  sceneWidth: number = 0;
  sceneHeight: number = 0;
  outWidth: number = 0;
  outHeight: number = 0;
  gpu: string = '';
  soc: string = '';
  affinityProfile: string = 'off';
  affinityEffective: boolean = false;
  frameGenStatus: number = 0;
  hdrMode: number = 0;
  timestamp: string = '';
}

export function loadLoadTestStats(filesDir: string): LoadTestStats {
  const out = new LoadTestStats();
  const kv = readKv(filesDir + '/cache/load-test.txt');
  if (kv === null || kv.get('magic') !== 'BOTWLT1') return out;
  out.present = true;
  out.status = kv.get('status') ?? '';
  out.requestedSeconds = parseInt(kv.get('requested_seconds') ?? '0') || 0;
  out.sampledSeconds = parseFloat(kv.get('sampled_seconds') ?? '0') || 0;
  out.frames = parseInt(kv.get('frames') ?? '0') || 0;
  out.fpsAvg = parseFloat(kv.get('fps_avg') ?? '0') || 0;
  out.frametimeAvgMs = parseFloat(kv.get('frametime_avg_ms') ?? '0') || 0;
  out.frametimeP50Ms = parseFloat(kv.get('frametime_p50_ms') ?? '0') || 0;
  out.frametimeP95Ms = parseFloat(kv.get('frametime_p95_ms') ?? '0') || 0;
  out.frametimeP99Ms = parseFloat(kv.get('frametime_p99_ms') ?? '0') || 0;
  out.frametimeMinMs = parseFloat(kv.get('frametime_min_ms') ?? '0') || 0;
  out.frametimeMaxMs = parseFloat(kv.get('frametime_max_ms') ?? '0') || 0;
  out.low1Fps = parseFloat(kv.get('low1_fps') ?? '0') || 0;
  out.sceneWidth = parseInt(kv.get('scene_width') ?? '0') || 0;
  out.sceneHeight = parseInt(kv.get('scene_height') ?? '0') || 0;
  out.outWidth = parseInt(kv.get('out_width') ?? '0') || 0;
  out.outHeight = parseInt(kv.get('out_height') ?? '0') || 0;
  out.gpu = kv.get('gpu') ?? '';
  out.soc = kv.get('soc') ?? '';
  out.affinityProfile = kv.get('affinity_profile') ?? 'off';
  out.affinityEffective = (kv.get('affinity_effective') ?? '0') === '1';
  out.frameGenStatus = parseInt(kv.get('frame_gen_status') ?? '0') || 0;
  out.hdrMode = parseInt(kv.get('hdr_mode') ?? '0') || 0;
  out.timestamp = kv.get('timestamp') ?? '';
  return out;
}