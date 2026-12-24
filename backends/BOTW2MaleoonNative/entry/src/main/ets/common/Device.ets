// The one device fact the shell needs: the panel's fastest refresh rate. The runtime's framepace asks for the fastest
// rate the panel offers when deciding whether 120 fps is possible (set through botw.setDisplayMaxHz).
// (Log helper kept for the entry's "what panel is this" hilog line.)
import { display } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';

export function logDisplayRefresh(tag: string): void {
  try {
    const d = display.getDefaultDisplaySync();
    const rates = d.supportedRefreshRates;
    hilog.info(0x4D47, 'NX2M', '%{public}s: refreshRate=%{public}s supported=%{public}s size=%{public}sx%{public}s',
      tag, String(d.refreshRate), rates === undefined ? 'undefined' : JSON.stringify(rates), String(d.width), String(d.height));
  } catch (e) {
    hilog.error(0x4D47, 'NX2M', '%{public}s: %{public}s', tag, String(e));
  }
}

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