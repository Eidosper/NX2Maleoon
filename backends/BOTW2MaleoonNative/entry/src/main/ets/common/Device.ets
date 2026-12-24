// The device facts the pages share: the screen's sides and the game version the native runtime was built for.
import { display } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { setDisplayHdrInfo } from '../components/Settings/SettingsModel';
import botw from 'libbotwrecomp.so';

// HDR capabilities of the panel (display.hdrFormats / getBrightnessInfo): mask bits 1=HDR10, 2=HDR Vivid, 4=HLG,
// 8=AI HDR. Also stores it for botwrecomp_launcher.ini so the runtime's performance overlay can display it.
export function logDisplayHdr(tag: string): number {
  try {
    const d = display.getDefaultDisplaySync();
    const formats = d.hdrFormats;
    let mask = 0;
    if (formats !== undefined) {
      for (let i = 0; i < formats.length; i++) {
        const f = Number(formats[i]);
        if (f === 2) mask |= 1;
        else if (f === 3) mask |= 2;
        else if (f === 1) mask |= 4;
        else if (f === 8) mask |= 8;
      }
    }
    let sdrNits = 0;
    let maxHeadroom = 1;
    try {
      const bi = display.getBrightnessInfo(d.id);
      if (bi !== undefined) {
        sdrNits = bi.sdrNits ?? 0;
        maxHeadroom = bi.maxHeadroom ?? 1;
      }
    } catch (e) {
      // (API unavailable: keep defaults)
    }
    const peakNits = Math.round(sdrNits * maxHeadroom);
    setDisplayHdrInfo(mask, peakNits, formats !== undefined, Math.round(sdrNits), maxHeadroom);
    hilog.info(0x4D47, 'NGDisplay',
      '%{public}s: hdrFormats=%{public}s mask=%{public}d sdrNits=%{public}d maxHeadroom=%{public}s peakNits=%{public}d',
      tag, formats === undefined ? 'undefined' : JSON.stringify(formats), mask, Math.round(sdrNits),
      String(maxHeadroom), peakNits);
    return mask;
  } catch (e) {
    hilog.error(0x4D47, 'NGDisplay', '%{public}s hdr: %{public}s', tag, String(e));
    return 0;
  }
}

// Debug visibility for the 30/60/120 Hz work: current panel rate, supported rates and size.
export function logDisplayRefresh(tag: string): void {
  try {
    const d = display.getDefaultDisplaySync();
    const rates = d.supportedRefreshRates;
    hilog.info(0x4D47, 'NGDisplay', '%{public}s: refreshRate=%{public}s supported=%{public}s size=%{public}sx%{public}s',
      tag, String(d.refreshRate), rates === undefined ? 'undefined' : JSON.stringify(rates), String(d.width), String(d.height));
  } catch (e) {
    hilog.error(0x4D47, 'NGDisplay', '%{public}s: %{public}s', tag, String(e));
  }
}

// The game version the native runtime was built for: the settings page shows the options for it.
export function runtimeGameVersion(): string {
  try {
    return botw.gameVersion();
  } catch (e) {
    return '1.0.0';
  }
}

export function screenLongSide(): number {
  try {
    const d = display.getDefaultDisplaySync();
    return Math.max(d.width, d.height);
  } catch (e) {
    return 1920;
  }
}

export function screenShortSide(): number {
  try {
    const d = display.getDefaultDisplaySync();
    return Math.min(d.width, d.height);
  } catch (e) {
    return 0;
  }
}

// Fastest refresh rate the panel offers (supportedRefreshRates needs API 20+, fallback to the current rate).
export function screenMaxRefreshHz(): number {
  try {
    const d = display.getDefaultDisplaySync();
    let hz = 0;
    const rates = d.supportedRefreshRates;
    if (rates !== undefined) {
      for (let i = 0; i < rates.length; i++) {
        if (rates[i] > hz) hz = rates[i];
      }
    }
    if (hz <= 0) hz = d.refreshRate;
    return hz > 0 ? Math.round(hz) : 60;
  } catch (e) {
    return 60;
  }
}
