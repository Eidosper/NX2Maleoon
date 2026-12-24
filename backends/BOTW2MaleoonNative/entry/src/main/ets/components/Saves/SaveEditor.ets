// In-app editor for BOTW 1.9.0 (Switch, header 0x4730) game_data.sav scalar fields.
// The save is a CRC32-hash-addressed record table (8-byte records, little-endian, no whole-file checksum), as
// verified against the project's runtime coop_save.c/h table and real 1.9.0 saves. Field hashes come from the
// MIT-licensed Marc Robledo savegame-editors offset table and standard CRC32 for CurrentHart/MaxHartValue/StaminaMax.
// Editing is only offered in the launcher (never while the runtime is started), always after a SaveStore backup,
// and writes through a temp file + full structural/diff validation so a bad write cannot replace the original.
import { fileIo as fs } from '@kit.CoreFileKit';

export class SaveFieldDef {
  key: string;
  label: string;
  hash: number;
  kind: string;       // 'int' | 'float' | 'bool'
  min: number;
  max: number;
  scale: number;      // stored value = displayed value * scale (hearts: 1 displayed heart = 4 stored quarters)
  integer: boolean;
  note: string;

  constructor(key: string, label: string, hash: number, kind: string, min: number, max: number, scale: number,
    integer: boolean, note: string) {
    this.key = key; this.label = label; this.hash = hash; this.kind = kind;
    this.min = min; this.max = max; this.scale = scale; this.integer = integer; this.note = note;
  }
}

export class SaveFieldValue {
  key: string;
  label: string;
  kind: string;
  min: number;
  max: number;
  scale: number;
  integer: boolean;
  note: string;
  present: boolean = false;
  stored: number = 0;
  value: number = 0;
  text: string = '';
  origText: string = '';   // text as read from the save; untouched fields are never rewritten (avoids float32 round-trip drift)
  offset: number = -1;

  constructor(def: SaveFieldDef) {
    this.key = def.key; this.label = def.label; this.kind = def.kind; this.min = def.min; this.max = def.max;
    this.scale = def.scale; this.integer = def.integer; this.note = def.note;
  }
}

export class SaveSnapshot {
  version: number = 0;
  size: number = 0;
  fields: SaveFieldValue[] = [];
}

const VERSION_1_9_0: number = 0x4730;

export const SAVE_FIELD_DEFS: SaveFieldDef[] = [
  new SaveFieldDef('rupees', '卢比', 0x23149bf8, 'int', 0, 999999, 1, true, '0–999999'),
  new SaveFieldDef('max_hearts', '最大心心（颗）', 0x2906f327, 'int', 1, 30, 4, true, '1–30 颗；存档内按 1/4 心存储'),
  new SaveFieldDef('current_hearts', '当前心心（颗）', 0xbe9bc993, 'int', 0.25, 30, 4, false, '0.25 芯步进，不超过最大心心'),
  new SaveFieldDef('stamina', '最大精力', 0x3adff047, 'float', 0, 3000, 1, false, '初始 1000，上限 3000（3 圈）'),
  new SaveFieldDef('koroks', '克洛格种子计数', 0x8a94e07a, 'int', 0, 900, 1, true, '0–900；只改计数，不补地图点位'),
  new SaveFieldDef('hinox', '独眼巨人讨伐计数', 0x54679940, 'int', 0, 99, 1, true, '0–99'),
  new SaveFieldDef('talus', '岩石巨人讨伐计数', 0x698266be, 'int', 0, 99, 1, true, '0–99'),
  new SaveFieldDef('molduga', '莫尔德拉吉克讨伐计数', 0x441b7231, 'int', 0, 99, 1, true, '0–99'),
  new SaveFieldDef('playtime', '游玩时间（秒）', 0x73c29681, 'int', 0, 999999999, 1, true, '只改统计显示，不改存档时间戳'),
  new SaveFieldDef('motorcycle', '大师摩托（已获得）', 0xc9328299, 'bool', 0, 1, 1, true, '0 = 否，1 = 是'),
];

function readBytes(path: string): Uint8Array {
  const file = fs.openSync(path, fs.OpenMode.READ_ONLY);
  try {
    const size = fs.statSync(path).size;
    const buf = new ArrayBuffer(size);
    let done = 0;
    while (done < size) {
      const n = fs.readSync(file.fd, buf, { offset: done, length: size - done });
      if (n <= 0) break;
      done += n;
    }
    if (done !== size) throw new Error('存档读取不完整（' + done + '/' + size + '）');
    return new Uint8Array(buf);
  } finally {
    fs.closeSync(file);
  }
}

function writeBytesAtomic(path: string, bytes: Uint8Array): void {
  const tmp = path + '.edit.tmp';
  try { if (fs.accessSync(tmp)) fs.unlinkSync(tmp); } catch (e) { /* best effort */ }
  const file = fs.openSync(tmp, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
  try {
    const n = fs.writeSync(file.fd, bytes.buffer);
    if (n !== bytes.byteLength) throw new Error('临时存档写入不完整（' + n + '/' + bytes.byteLength + '）');
    try { fs.fsyncSync(file.fd); } catch (e) { /* fsync is best-effort */ }
  } finally {
    fs.closeSync(file);
  }
  try {
    fs.renameSync(tmp, path);
  } catch (e) {
    fs.copyFileSync(tmp, path);
    try { fs.unlinkSync(tmp); } catch (e2) { /* best effort */ }
  }
}

function checkHeader(bytes: Uint8Array): number {
  if (bytes.byteLength < 24 || (bytes.byteLength - 16) % 8 !== 0) throw new Error('存档大小不符合 1.9.0 记录表格式');
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const version = dv.getUint32(0, true);
  if (version !== VERSION_1_9_0) throw new Error('只支持 1.9.0 Switch 存档（版本头 0x4730，当前 0x' + version.toString(16) + '）');
  if (dv.getUint32(4, true) !== 0xffffffff || dv.getUint32(8, true) !== 1) throw new Error('存档头标记不匹配');
  if (dv.getUint32(bytes.byteLength - 4, true) !== 0xffffffff) throw new Error('存档尾标记不匹配');
  return version;
}

// Map every known field hash to the offset of its 4-byte value (the first occurrence; scalar fields repeat once).
function findValueOffsets(bytes: Uint8Array): Map<number, number> {
  const wanted: Map<number, boolean> = new Map<number, boolean>();
  for (let i = 0; i < SAVE_FIELD_DEFS.length; i++) wanted.set(SAVE_FIELD_DEFS[i].hash, true);
  const found: Map<number, number> = new Map<number, number>();
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  for (let off = 12; off + 8 <= bytes.byteLength - 4; off += 8) {
    const h = dv.getUint32(off, true);
    if (wanted.has(h) && !found.has(h)) found.set(h, off + 4);
  }
  return found;
}

export class SaveEditor {
  static defOf(key: string): SaveFieldDef | undefined {
    for (let i = 0; i < SAVE_FIELD_DEFS.length; i++) {
      if (SAVE_FIELD_DEFS[i].key === key) return SAVE_FIELD_DEFS[i];
    }
    return undefined;
  }

  static read(path: string): SaveSnapshot {
    const bytes = readBytes(path);
    const version = checkHeader(bytes);
    const offsets = findValueOffsets(bytes);
    const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    const snap = new SaveSnapshot();
    snap.version = version;
    snap.size = bytes.byteLength;
    for (let i = 0; i < SAVE_FIELD_DEFS.length; i++) {
      const def = SAVE_FIELD_DEFS[i];
      const f = new SaveFieldValue(def);
      const off = offsets.get(def.hash);
      if (off !== undefined) {
        f.present = true;
        f.offset = off;
        f.stored = dv.getUint32(off, true);
        f.value = f.kind === 'float' ? dv.getFloat32(off, true) : (f.kind === 'bool' ? (f.stored !== 0 ? 1 : 0) : f.stored / f.scale);
        f.text = f.kind === 'float' ? String(Math.round(f.value * 100) / 100) : String(f.value);
        f.origText = f.text;
      }
      snap.fields.push(f);
    }
    return snap;
  }

  // Apply edited field values. Returns the number of written fields. Throws Error with a user-readable message on any
  // validation failure (the original file is untouched until the final atomic rename).
  static apply(path: string, fields: SaveFieldValue[]): number {
    const original = readBytes(path);
    checkHeader(original);
    const offsets = findValueOffsets(original);
    const out = new Uint8Array(original.byteLength);
    out.set(original);
    const dv = new DataView(out.buffer, out.byteOffset, out.byteLength);
    const changedOffsets: number[] = [];
    let written = 0;
    let maxHearts = -1;
    let curHearts = -1;

    // 1) Validate every present field against its definition (looked up by key, never by array position).
    for (let i = 0; i < fields.length; i++) {
      const f = fields[i];
      if (!f.present || f.offset < 0) continue;
      const def = SaveEditor.defOf(f.key);
      if (def === undefined) throw new Error('未知字段「' + f.label + '」，已中止');
      const off = offsets.get(def.hash);
      if (off === undefined || off !== f.offset) throw new Error('字段「' + f.label + '」定位不一致，已中止');
      const text = f.text.trim();
      const parsed = Number(text);
      if (text.length === 0 || isNaN(parsed)) throw new Error('「' + f.label + '」不是有效数字');
      if (parsed < def.min || parsed > def.max) throw new Error('「' + f.label + '」超出范围 ' + def.min + '–' + def.max);
      if (f.key === 'max_hearts' && Math.floor(parsed) !== parsed) throw new Error('最大心心必须是整数颗（1–30）');
      if (f.key === 'current_hearts') {
        const quarters = parsed * 4;
        if (Math.abs(quarters - Math.round(quarters)) > 1e-6) throw new Error('当前心心必须以 0.25 颗为步进');
      }
      if (def.integer && def.scale === 1 && Math.floor(parsed) !== parsed) {
        throw new Error('「' + f.label + '」必须是整数');
      }
      if (f.key === 'max_hearts') maxHearts = Math.round(parsed * 4);
      if (f.key === 'current_hearts') curHearts = Math.round(parsed * 4);
    }
    if (maxHearts >= 0 && curHearts >= 0 && curHearts > maxHearts) {
      throw new Error('当前心心不能大于最大心心（最大 ' + (maxHearts / 4) + ' 颗）');
    }

    // 2) Write only fields whose displayed text differs from the snapshot. Untouched fields keep their exact bytes
    //    (important for float32 fields whose display text is rounded, e.g. max stamina).
    for (let i = 0; i < fields.length; i++) {
      const f = fields[i];
      if (!f.present || f.offset < 0) continue;
      const def = SaveEditor.defOf(f.key);
      if (def === undefined) continue;
      const text = f.text.trim();
      if (text === f.origText.trim()) continue;
      const parsed = Number(text);
      const off = f.offset;
      const before = dv.getUint32(off, true);
      let bits: number;
      if (def.kind === 'float') {
        dv.setFloat32(off, parsed, true);
        bits = dv.getUint32(off, true);
      } else if (def.kind === 'bool') {
        dv.setUint32(off, parsed !== 0 ? 1 : 0, true);
        bits = dv.getUint32(off, true);
      } else {
        let raw = Math.round(parsed * def.scale);
        if (raw < 0) raw = 0;
        dv.setUint32(off, raw >>> 0, true);
        bits = dv.getUint32(off, true);
      }
      if (bits !== before) {
        changedOffsets.push(off);
        written++;
      }
    }
    if (written === 0) return 0;

    // Structural re-check and exact diff guard: the bytes that differ from the original must be confined to the
    // 4-byte value slot of the fields we intended to change.
    checkHeader(out);
    let diffCount = 0;
    for (let i = 0; i < original.byteLength; i++) {
      if (original[i] === out[i]) continue;
      let allowed = false;
      for (let k = 0; k < changedOffsets.length; k++) {
        const o = changedOffsets[k];
        if (i >= o && i < o + 4) { allowed = true; break; }
      }
      if (!allowed) throw new Error('校验失败：出现了非目标字节变化，已中止写入');
      diffCount++;
    }
    if (diffCount === 0) throw new Error('校验失败：没有检测到有效变化');

    writeBytesAtomic(path, out);
    return written;
  }
}