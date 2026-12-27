// NX2Maleoon save mods: autosave switch / interval throttle / extra autosave history kept on disk.
//
// The game's save slots are fixed (normal mode: folder 1 is the manual save, folders 0,2,3,4,5 are the 5 autosaves;
// Master Mode: folders 6,7). A save being written is one Commit window of fs.c's journal (save_journal.h). At Commit
// this hook looks at which slot folder the window changed and whether that slot's caption.sav says IsSaveByAuto:
//   - autosave = 0 in autosave.conf: an autosave window is rolled back with the journal (the last committed save stays;
//     the game still thinks it saved);
//   - autosave_interval = N (> 0): an autosave less than N real seconds after the last accepted one is rolled back;
//   - autosave_slots = N (> 5): after each accepted autosave, a copy of the slot just written is kept in
//     <save dir>/save_history/auto-NNNNN and the newest N copies are kept (the newest 5 duplicate the game's visible
//     autosave slots, so N total autosaves are retained: 5 in the game + N-5 older ones only in the history).
// Config file: <runtime data root>/autosave.conf (the folder that holds save/, e.g.
// /data/storage/el2/base/haps/entry/files/autosave.conf). Keys autosave, autosave_slots, autosave_interval; optional,
// read at every Commit. Environment overrides for tests: LARECOMP_AUTOSAVE, LARECOMP_AUTOSAVE_SLOTS,
// LARECOMP_AUTOSAVE_INTERVAL.
#pragma once
#include <stdbool.h>
#include "save_journal.h"

#ifdef __cplusplus
extern "C" {
#endif

// At every Commit of a save folder (called under fs.c's save_mutex, after the game's last write of the window).
// Returns what sj_commit would: false = the journal couldn't be dropped.
bool save_mod_commit(SaveJournal *sj, const char *save_root);

#ifdef __cplusplus
}
#endif