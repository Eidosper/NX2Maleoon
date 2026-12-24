// In-process memory scanner/freezer (OHOS). Own implementation; no third-party scanner code is linked or copied.
// Design: queue a command from UI/NAPI, scan or filter inside ohos_memscan_frame() on the game thread in bounded
// time slices (4 MB/frame), keep at most 200k candidates, and validate every write against the current guest ranges.
#include "ohos_memscan.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "rt.h"

#define MEMSCAN_MAXCAND 200000
#define MEMSCAN_BUDGET (4u * 1024u * 1024u)
#define MEMSCAN_RANGES 160
#define MEMSCAN_KREGIONS 128

typedef struct { uint64_t lo, hi; } MRange;
typedef struct {
    uint64_t addr;
    uint64_t cur;
    uint64_t old;
    uint64_t hold;
    uint8_t frozen;
    uint8_t write_once;
} MCand;
typedef struct {
    int kind;   // 1 start, 2 next, 3 clear
    int type, mode;
    double v1, v2;
} MCmd;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static MCand *g_cand;
static int g_ncand, g_cap;
static MRange g_range[MEMSCAN_RANGES];
static int g_nrange;
static int g_ri;
static uint64_t g_rel, g_total, g_done;
static bool g_scanning;
static bool g_in_world;
static int g_type = OHOS_MEM_U32;
static int g_mode = OHOS_MEM_EQ;
static double g_v1, g_v2;
static uint64_t g_t1, g_t2;  // encoded target values (exact integer compares, float tolerance via g_v1/g_v2)
static bool g_has_cmd;
static MCmd g_cmd;
static char g_msg[128] = "";

extern int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);

static int type_width(int t) {
    switch (t) {
        case OHOS_MEM_U8: case OHOS_MEM_S8: return 1;
        case OHOS_MEM_U16: case OHOS_MEM_S16: return 2;
        case OHOS_MEM_U32: case OHOS_MEM_S32: case OHOS_MEM_F32: return 4;
        default: return 8;
    }
}
static bool type_float(int t) { return t == OHOS_MEM_F32 || t == OHOS_MEM_F64; }
static bool type_signed(int t) { return t == OHOS_MEM_S8 || t == OHOS_MEM_S16 || t == OHOS_MEM_S32 || t == OHOS_MEM_S64; }

static double decode(uint64_t raw, int t) {
    switch (t) {
        case OHOS_MEM_U8: return (double)(uint8_t)raw;
        case OHOS_MEM_S8: return (double)(int8_t)raw;
        case OHOS_MEM_U16: return (double)(uint16_t)raw;
        case OHOS_MEM_S16: return (double)(int16_t)raw;
        case OHOS_MEM_U32: return (double)(uint32_t)raw;
        case OHOS_MEM_S32: return (double)(int32_t)raw;
        case OHOS_MEM_U64: return (double)raw;
        case OHOS_MEM_S64: return (double)(int64_t)raw;
        case OHOS_MEM_F32: { float f; memcpy(&f, &raw, 4); return (double)f; }
        default: { double d; memcpy(&d, &raw, 8); return d; }
    }
}
static uint64_t encode(double v, int t) {
    uint64_t raw = 0;
    switch (t) {
        case OHOS_MEM_U8: { uint8_t x = (uint8_t)v; memcpy(&raw, &x, 1); break; }
        case OHOS_MEM_S8: { int8_t x = (int8_t)v; memcpy(&raw, &x, 1); break; }
        case OHOS_MEM_U16: { uint16_t x = (uint16_t)v; memcpy(&raw, &x, 2); break; }
        case OHOS_MEM_S16: { int16_t x = (int16_t)v; memcpy(&raw, &x, 2); break; }
        case OHOS_MEM_U32: { uint32_t x = (uint32_t)v; memcpy(&raw, &x, 4); break; }
        case OHOS_MEM_S32: { int32_t x = (int32_t)v; memcpy(&raw, &x, 4); break; }
        case OHOS_MEM_U64: raw = (uint64_t)v; break;
        case OHOS_MEM_S64: { int64_t x = (int64_t)v; memcpy(&raw, &x, 8); break; }
        case OHOS_MEM_F32: { float f = (float)v; memcpy(&raw, &f, 4); break; }
        default: { double d = v; memcpy(&raw, &d, 8); break; }
    }
    return raw;
}
static uint64_t read_raw(uint64_t addr, int width) {
    uint64_t raw = 0;
    memcpy(&raw, (const void *)(uintptr_t)addr, (size_t)width);
    return raw;
}
static void write_raw(uint64_t addr, int width, uint64_t raw) {
    memcpy((void *)(uintptr_t)addr, &raw, (size_t)width);
}
static bool range_contains(uint64_t a, uint64_t n) {
    uint64_t e = a + n;
    if (e < a) return false;
    for (int i = 0; i < g_nrange; i++)
        if (a >= g_range[i].lo && e <= g_range[i].hi) return true;
    return false;
}
static bool ranges_overlap(uint64_t lo, uint64_t hi) {
    for (int i = 0; i < g_nrange; i++)
        if (lo < g_range[i].hi && hi > g_range[i].lo) return true;
    return false;
}
static void add_range(uint64_t lo, uint64_t size) {
    if (!size || g_nrange >= MEMSCAN_RANGES) return;
    uint64_t hi = lo + size;
    if (hi < lo || lo < GUEST_LO || hi > GUEST_HI) return;
    if (ranges_overlap(lo, hi)) return;   // heap usually also appears in kernel regions: keep one copy
    g_range[g_nrange++] = (MRange){lo, hi};
    g_total += size;
}

static void build_ranges(void) {
    g_nrange = 0;
    g_total = g_done = 0;
    uint64_t heap = kernel_heap_size();
    if (heap) add_range(HEAP_BASE, heap);
    uint64_t a[MEMSCAN_KREGIONS], s[MEMSCAN_KREGIONS];
    int n = kernel_data_regions(a, s, MEMSCAN_KREGIONS);
    for (int i = 0; i < n && g_nrange < MEMSCAN_RANGES; i++) add_range(a[i], s[i]);
}

static int64_t sign_extend(uint64_t raw, int t) {
    switch (t) {
        case OHOS_MEM_S8: return (int64_t)(int8_t)raw;
        case OHOS_MEM_S16: return (int64_t)(int16_t)raw;
        case OHOS_MEM_S32: return (int64_t)(int32_t)raw;
        default: return (int64_t)raw;
    }
}

// Exact integer compares for all integer widths (u64/s64 keep full 64 bits); floats use the documented tolerance.
static bool match_raw(int mode, uint64_t old_raw, uint64_t new_raw, int type) {
    if (type_float(type)) {
        double oldv = decode(old_raw, type), newv = decode(new_raw, type);
        double eps = fmax(1e-4, fabs(g_v1) * 1e-5);
        switch (mode) {
            case OHOS_MEM_EQ: return fabs(newv - g_v1) <= eps;
            case OHOS_MEM_NE: return fabs(newv - g_v1) > eps;
            case OHOS_MEM_GT: return newv > g_v1 + eps;
            case OHOS_MEM_LT: return newv < g_v1 - eps;
            case OHOS_MEM_BETWEEN: return newv >= g_v1 - eps && newv <= g_v2 + eps;
            case OHOS_MEM_CHANGED: return new_raw != old_raw;
            case OHOS_MEM_UNCHANGED: return new_raw == old_raw;
            default: return false;
        }
    }
    if (type_signed(type)) {
        int64_t oldv = sign_extend(old_raw, type), newv = sign_extend(new_raw, type);
        int64_t t1 = sign_extend(g_t1, type), t2 = sign_extend(g_t2, type);
        switch (mode) {
            case OHOS_MEM_EQ: return newv == t1;
            case OHOS_MEM_NE: return newv != t1;
            case OHOS_MEM_GT: return newv > t1;
            case OHOS_MEM_LT: return newv < t1;
            case OHOS_MEM_BETWEEN: return newv >= t1 && newv <= t2;
            case OHOS_MEM_CHANGED: return newv != oldv;
            case OHOS_MEM_UNCHANGED: return newv == oldv;
            default: return false;
        }
    }
    switch (mode) {
        case OHOS_MEM_EQ: return new_raw == g_t1;
        case OHOS_MEM_NE: return new_raw != g_t1;
        case OHOS_MEM_GT: return new_raw > g_t1;
        case OHOS_MEM_LT: return new_raw < g_t1;
        case OHOS_MEM_BETWEEN: return new_raw >= g_t1 && new_raw <= g_t2;
        case OHOS_MEM_CHANGED: return new_raw != old_raw;
        case OHOS_MEM_UNCHANGED: return new_raw == old_raw;
        default: return false;
    }
}

static void clear_candidates(void) {
    g_ncand = 0;
    g_scanning = false;
    g_done = g_total = 0;
}

static void do_start(int type, int mode, double v1, double v2) {
    clear_candidates();
    g_type = (type >= 0 && type <= 9) ? type : OHOS_MEM_U32;
    g_mode = (mode >= 0 && mode <= 6) ? mode : OHOS_MEM_EQ;
    if (g_mode == OHOS_MEM_CHANGED || g_mode == OHOS_MEM_UNCHANGED) g_mode = OHOS_MEM_EQ;
    g_v1 = v1;
    g_v2 = v2;
    if (g_mode == OHOS_MEM_BETWEEN && g_v2 < g_v1) { double t = g_v1; g_v1 = g_v2; g_v2 = t; }
    g_t1 = encode(g_v1, g_type);
    g_t2 = encode(g_v2, g_type);
    build_ranges();
    g_ri = 0;
    g_rel = 0;
    if (g_total == 0) {
        snprintf(g_msg, sizeof g_msg, "没有可扫描的内存区间");
        return;
    }
    g_scanning = true;
    snprintf(g_msg, sizeof g_msg, "扫描中…");
}

static void do_next(int mode, double v1, double v2) {
    if (g_scanning) { snprintf(g_msg, sizeof g_msg, "扫描尚未完成"); return; }
    if (g_ncand == 0) { snprintf(g_msg, sizeof g_msg, "没有候选可筛选，请先首次扫描"); return; }
    g_mode = (mode >= 0 && mode <= 6) ? mode : OHOS_MEM_EQ;
    g_v1 = v1;
    g_v2 = v2;
    if (g_mode == OHOS_MEM_BETWEEN && g_v2 < g_v1) { double t = g_v1; g_v1 = g_v2; g_v2 = t; }
    g_t1 = encode(g_v1, g_type);
    g_t2 = encode(g_v2, g_type);
    int w = type_width(g_type);
    int keep = 0;
    for (int i = 0; i < g_ncand; i++) {
        MCand *c = &g_cand[i];
        uint64_t raw = read_raw(c->addr, w);
        if (match_raw(g_mode, c->old, raw, g_type)) {
            c->cur = raw;
            c->old = raw;
            g_cand[keep++] = *c;
        }
    }
    g_ncand = keep;
    if (keep == 0) snprintf(g_msg, sizeof g_msg, "没有匹配的候选");
    else snprintf(g_msg, sizeof g_msg, "筛选完成：%d 个候选", keep);
}

static void process_scan_chunk(void) {
    if (!g_scanning) return;
    int w = type_width(g_type);
    uint64_t budget = MEMSCAN_BUDGET;
    while (budget > 0 && g_ri < g_nrange) {
        MRange *r = &g_range[g_ri];
        uint64_t size = r->hi - r->lo;
        if (g_rel + (uint64_t)w > size) { g_ri++; g_rel = 0; continue; }
        uint64_t chunk = size - g_rel;
        if (chunk > budget) chunk = budget;
        uint64_t base = r->lo, start = g_rel, end = g_rel + chunk, pos = start;
        for (; pos + (uint64_t)w <= end; pos += (uint64_t)w) {
            uint64_t raw = read_raw(base + pos, w);
            if (match_raw(g_mode, 0, raw, g_type)) {
                if (g_ncand >= g_cap) {
                    if (g_cap < MEMSCAN_MAXCAND) {
                        int ncap = g_cap ? g_cap * 2 : 4096;
                        if (ncap > MEMSCAN_MAXCAND) ncap = MEMSCAN_MAXCAND;
                        MCand *nb = (MCand *)realloc(g_cand, (size_t)ncap * sizeof *nb);
                        if (nb) { g_cand = nb; g_cap = ncap; }
                    }
                    if (g_ncand >= g_cap) {
                        g_scanning = false;
                        snprintf(g_msg, sizeof g_msg, "候选达到上限 %d，已提前停止；可继续筛选", MEMSCAN_MAXCAND);
                        g_done = g_total;
                        return;
                    }
                }
                MCand *c = &g_cand[g_ncand++];
                c->addr = base + pos;
                c->cur = c->old = c->hold = raw;
                c->frozen = 0;
                c->write_once = 0;
            }
        }
        uint64_t walked = end - start;
        g_rel = end;
        g_done += walked;
        if (g_done > g_total) g_done = g_total;
        budget = walked >= budget ? 0 : budget - walked;
        if (g_rel >= size) { g_ri++; g_rel = 0; }
    }
    if (g_ri >= g_nrange) {
        g_scanning = false;
        g_done = g_total;
        snprintf(g_msg, sizeof g_msg, "扫描完成：%d 个候选", g_ncand);
    }
}

static void apply_writes(void) {
    if (g_scanning) return;
    int w = type_width(g_type);
    for (int i = 0; i < g_ncand; i++) {
        MCand *c = &g_cand[i];
        if (!c->frozen && !c->write_once) continue;
        if (!range_contains(c->addr, (uint64_t)w)) { c->frozen = 0; c->write_once = 0; continue; }
        write_raw(c->addr, w, c->hold);
        c->cur = c->hold;
        c->write_once = 0;
    }
}

bool ohos_memscan_wanted(void) {
    pthread_mutex_lock(&g_lock);
    bool w = g_scanning || g_ncand > 0 || g_has_cmd;
    pthread_mutex_unlock(&g_lock);
    return w;
}

void ohos_memscan_frame(void) {
    pthread_mutex_lock(&g_lock);
    g_in_world = true;
    if (g_has_cmd) {
        MCmd c = g_cmd;
        g_has_cmd = false;
        if (c.kind == 1) do_start(c.type, c.mode, c.v1, c.v2);
        else if (c.kind == 2) do_next(c.mode, c.v1, c.v2);
        else if (c.kind == 3) { clear_candidates(); g_msg[0] = '\0'; }
    }
    process_scan_chunk();
    apply_writes();
    pthread_mutex_unlock(&g_lock);
}

void ohos_memscan_not_in_world(void) {
    pthread_mutex_lock(&g_lock);
    if (g_in_world || g_scanning || g_ncand > 0 || g_has_cmd) {
        bool had_cmd = g_has_cmd;
        bool had_state = g_scanning || g_ncand > 0;
        clear_candidates();
        g_has_cmd = false;
        if (had_cmd) snprintf(g_msg, sizeof g_msg, "请先进入游戏世界再使用内存搜索");
        else if (had_state) snprintf(g_msg, sizeof g_msg, "已离开游戏世界，候选与冻结已清空");
        else g_msg[0] = '\0';
        g_in_world = false;
    }
    pthread_mutex_unlock(&g_lock);
}

void ohos_memscan_reset(void) {
    pthread_mutex_lock(&g_lock);
    clear_candidates();
    g_has_cmd = false;
    g_msg[0] = '\0';
    g_in_world = false;
    pthread_mutex_unlock(&g_lock);
}

int ohos_memscan_start(int type, int mode, double v1, double v2) {
    if (type < 0 || type > 9) return 0;
    pthread_mutex_lock(&g_lock);
    if (g_has_cmd || g_scanning) {
        snprintf(g_msg, sizeof g_msg, "已有扫描在进行，请稍候");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    g_cmd = (MCmd){1, type, mode, v1, v2};
    g_has_cmd = true;
    snprintf(g_msg, sizeof g_msg, "已加入队列…");
    pthread_mutex_unlock(&g_lock);
    return 1;
}

int ohos_memscan_next(int mode, double v1, double v2) {
    pthread_mutex_lock(&g_lock);
    if (g_has_cmd || g_scanning) {
        snprintf(g_msg, sizeof g_msg, "扫描尚未完成");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (g_ncand == 0) {
        snprintf(g_msg, sizeof g_msg, "没有候选可筛选，请先首次扫描");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    g_cmd = (MCmd){2, g_type, mode, v1, v2};
    g_has_cmd = true;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

void ohos_memscan_clear(void) {
    pthread_mutex_lock(&g_lock);
    if (g_has_cmd || g_scanning) {
        clear_candidates();
        g_has_cmd = false;
        g_msg[0] = '\0';
    } else {
        g_ncand = 0;
        g_msg[0] = '\0';
    }
    pthread_mutex_unlock(&g_lock);
}

int ohos_memscan_status(int *scanning, int *count, int *pct, char *msg, int msg_cap) {
    pthread_mutex_lock(&g_lock);
    if (scanning) *scanning = (g_scanning || g_has_cmd) ? 1 : 0;
    if (count) *count = g_ncand;
    if (pct) *pct = g_total > 0 ? (int)((g_done * 100) / g_total) : 0;
    if (msg && msg_cap > 0) { snprintf(msg, (size_t)msg_cap, "%s", g_msg); }
    pthread_mutex_unlock(&g_lock);
    return 1;
}

int ohos_memscan_get(int index, uint64_t *addr, double *value, int *type, int *frozen) {
    pthread_mutex_lock(&g_lock);
    if (index < 0 || index >= g_ncand || g_scanning) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    MCand *c = &g_cand[index];
    if (addr) *addr = c->addr;
    if (value) *value = decode(c->cur, g_type);
    if (type) *type = g_type;
    if (frozen) *frozen = c->frozen ? 1 : 0;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

// mode: 0 = write once (no freeze), 1 = write and freeze (hold every frame), 2 = unfreeze (keep current value, no write).
int ohos_memscan_set(int index, double value, int mode) {
    pthread_mutex_lock(&g_lock);
    if (g_scanning || index < 0 || index >= g_ncand) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    MCand *c = &g_cand[index];
    if (mode == 2) {
        c->frozen = 0;
        c->write_once = 0;
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    c->hold = encode(value, g_type);
    c->frozen = mode == 1 ? 1 : 0;
    c->write_once = 1;
    pthread_mutex_unlock(&g_lock);
    return 1;
}