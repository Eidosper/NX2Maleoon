// nvn_probe.c — LARECOMP_PROBE=1 event probe shared by the NVN path and the MLN shim path (see nvn_probe.h).
#include "nvn_probe.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROBE_LOG(...) do { fprintf(stderr, "[probe] " __VA_ARGS__); } while (0)

static int g_on = -1;
static uint64_t g_t0;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t probe_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int nvn_probe_on(void) {
    if (g_on < 0) {
        const char *e = getenv("LARECOMP_PROBE");
        int on = e && *e && strcmp(e, "0") != 0;
        g_on = on ? 1 : 0;
        if (on) {
            g_t0 = probe_ns();
            PROBE_LOG("on\n");
        }
    }
    return g_on;
}

static uint64_t probe_ms(void) {
    uint64_t now = probe_ns();
    return now >= g_t0 ? (now - g_t0) / 1000000ull : 0;
}

// ------------------------------------------------------------------ per-interval counters

#define PROBE_MAX_CNT 40
static struct { const char *name; unsigned long long n; } g_cnt[PROBE_MAX_CNT];
static int g_ncnt;

void nvn_probe_cnt(const char *name) {
    if (!name || !nvn_probe_on()) return;
    pthread_mutex_lock(&g_mu);
    int i = 0;
    for (; i < g_ncnt; i++) if (strcmp(g_cnt[i].name, name) == 0) break;
    if (i == g_ncnt && g_ncnt < PROBE_MAX_CNT) { g_cnt[g_ncnt].name = name; g_cnt[g_ncnt].n = 0; g_ncnt++; }
    if (i < g_ncnt) g_cnt[i].n++;
    pthread_mutex_unlock(&g_mu);
}

void nvn_probe_flush(const char *who, uint64_t frame) {
    if (!nvn_probe_on()) return;
    char line[1024];
    int len = snprintf(line, sizeof line, "stats who=%s f=%llu t=%llums |", who ? who : "?", (unsigned long long)frame,
                       (unsigned long long)probe_ms());
    int any = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_ncnt && len < (int)sizeof line - 64; i++) {
        unsigned long long v = g_cnt[i].n;
        g_cnt[i].n = 0;
        if (!v) continue;
        any = 1;
        len += snprintf(line + len, sizeof line - (size_t)len, " %s=%llu", g_cnt[i].name, v);
    }
    pthread_mutex_unlock(&g_mu);
    if (any) PROBE_LOG("%s\n", line);
}

// ------------------------------------------------------------------ rate-limited event lines

#define PROBE_MAX_EV 24
static struct { const char *tag; unsigned long long n; } g_ev[PROBE_MAX_EV];
static int g_nev;

void nvn_probe_ev(const char *tag, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    if (!tag || !nvn_probe_on()) return;
    unsigned long long n = 0;
    pthread_mutex_lock(&g_mu);
    int i = 0;
    for (; i < g_nev; i++) if (strcmp(g_ev[i].tag, tag) == 0) break;
    if (i == g_nev && g_nev < PROBE_MAX_EV) { g_ev[g_nev].tag = tag; g_ev[g_nev].n = 0; g_nev++; }
    if (i < g_nev) { n = g_ev[i].n++; }
    else { pthread_mutex_unlock(&g_mu); return; }
    pthread_mutex_unlock(&g_mu);
    if (n < 24 || (n % 256) == 0)
        PROBE_LOG("ev %s t=%llums n=%llu a=0x%llx b=0x%llx c=0x%llx d=0x%llx\n", tag, (unsigned long long)probe_ms(), n,
                  (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);
}

// ------------------------------------------------------------------ ReportCounter audit

#define PROBE_MAX_RC 48
static struct { uint64_t addr; uint32_t type; uint64_t w0, w1; unsigned long long n; int used; } g_rc[PROBE_MAX_RC];
static unsigned long long g_rc_total, g_rc_lines;
static int g_rc_overflow;

void nvn_probe_rc(const char *who, uint32_t type, uint64_t addr, uint64_t p0, uint64_t p1, uint64_t w0, uint64_t w1) {
    if (!nvn_probe_on()) return;
    int log = 0, fresh = 0;
    unsigned long long n = 0, tot;
    pthread_mutex_lock(&g_mu);
    int i = 0;
    for (; i < PROBE_MAX_RC; i++) if (g_rc[i].used && g_rc[i].addr == addr && g_rc[i].type == type) break;
    if (i == PROBE_MAX_RC) {
        for (i = 0; i < PROBE_MAX_RC; i++) if (!g_rc[i].used) break;
        if (i < PROBE_MAX_RC) {
            g_rc[i].used = 1; g_rc[i].addr = addr; g_rc[i].type = type; g_rc[i].w0 = w0; g_rc[i].w1 = w1; g_rc[i].n = 0;
            fresh = 1;
        } else {
            g_rc_overflow++;
        }
    }
    tot = ++g_rc_total;
    if (i < PROBE_MAX_RC) {
        if (!fresh && (g_rc[i].n < 3 || p0 != g_rc[i].w0 || p1 != g_rc[i].w1)) log = 1;
        g_rc[i].w0 = w0; g_rc[i].w1 = w1;
        n = ++g_rc[i].n;
    } else if ((g_rc_overflow % 4096) == 1) {
        log = 1;
    }
    if (log && g_rc_lines >= 12000) log = 0;
    if (log) g_rc_lines++;
    pthread_mutex_unlock(&g_mu);
    if (log)
        PROBE_LOG("rc who=%s t=%llums #=%llu type=%u addr=0x%llx prev=0x%llx/0x%llx -> 0x%llx/0x%llx n=%llu%s\n",
                  who ? who : "?", (unsigned long long)probe_ms(), tot, (unsigned)type, (unsigned long long)addr,
                  (unsigned long long)p0, (unsigned long long)p1, (unsigned long long)w0, (unsigned long long)w1, n,
                  fresh ? " (new)" : "");
}