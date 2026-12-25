// nvn_probe.h — LARECOMP_PROBE=1: the game-visible NVN event probe, shared by the NVN path and the MLN shim path.
//
// One log format on both backends ("[probe] ..."), so an NVN run and an MLN run can be diffed directly:
//   ev / rc lines : what the game asked, in order (ReportCounter type + addr + the memory's contents before our write
//                   and what we wrote; SyncWait / FenceSync / AcquireTexture / InvalidateMappedRange / dispatch ...)
//   stats lines   : per-interval call counts (flushed from the same place as the backend's own stats line).
// Everything is a no-op unless LARECOMP_PROBE is set (and not "0").  Probe only: it never changes what the game sees.
#ifndef NVN_PROBE_H
#define NVN_PROBE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int nvn_probe_on(void);
void nvn_probe_cnt(const char *name);
void nvn_probe_ev(const char *tag, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
// ReportCounter audit: type/addr, the two words found at addr before our write (p0/p1), and what we wrote (w0/w1).
void nvn_probe_rc(const char *who, uint32_t type, uint64_t addr, uint64_t p0, uint64_t p1, uint64_t w0, uint64_t w1);
// Print the per-interval counters as one "[probe] stats who=... f=... t=...ms | name=count ..." line and reset them.
void nvn_probe_flush(const char *who, uint64_t frame);

#ifdef __cplusplus
}
#endif

#endif