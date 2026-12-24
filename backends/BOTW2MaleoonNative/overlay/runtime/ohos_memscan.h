// In-process memory scanner/freezer for the OHOS launcher's cheat panel (solo world only).
// All guest reads/writes happen on the game thread inside ohos_memscan_frame(), called from rt_coop_frame().
// The ArkTS/NAPI side only queues commands and copies status/results; it never dereferences guest memory.
#ifndef OHOS_MEMSCAN_H
#define OHOS_MEMSCAN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Value types (must match the NAPI/ArkTS mapping).
enum {
    OHOS_MEM_U8 = 0, OHOS_MEM_S8 = 1, OHOS_MEM_U16 = 2, OHOS_MEM_S16 = 3,
    OHOS_MEM_U32 = 4, OHOS_MEM_S32 = 5, OHOS_MEM_U64 = 6, OHOS_MEM_S64 = 7,
    OHOS_MEM_F32 = 8, OHOS_MEM_F64 = 9
};

// Compare modes: first scan supports EQ/NE/GT/LT/BETWEEN; NEXT also supports CHANGED/UNCHANGED.
enum {
    OHOS_MEM_EQ = 0, OHOS_MEM_NE = 1, OHOS_MEM_GT = 2, OHOS_MEM_LT = 3,
    OHOS_MEM_BETWEEN = 4, OHOS_MEM_CHANGED = 5, OHOS_MEM_UNCHANGED = 6
};

bool ohos_memscan_wanted(void);
void ohos_memscan_frame(void);
void ohos_memscan_not_in_world(void);
void ohos_memscan_reset(void);

int ohos_memscan_start(int type, int mode, double v1, double v2);
int ohos_memscan_next(int mode, double v1, double v2);
void ohos_memscan_clear(void);
int ohos_memscan_status(int *scanning, int *count, int *pct, char *msg, int msg_cap);
int ohos_memscan_get(int index, uint64_t *addr, double *value, int *type, int *frozen);
// mode: 0 = write once, 1 = write and freeze, 2 = unfreeze (no write)
int ohos_memscan_set(int index, double value, int mode);

#ifdef __cplusplus
}
#endif

#endif