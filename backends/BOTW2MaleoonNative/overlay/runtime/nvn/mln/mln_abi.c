// MLN ABI shims + shadow tracer.
//
// MLN shims (milestone 1/M2): register one shim per graphics import (same names the legacy NVN HLE layer exports),
// forwarding each call into the MLN object model / command buffers.  mln_abi_available() stays 0 until a complete
// shim set is wired, so the backend switch keeps the legacy path meanwhile.
//
// Shadow tracer (LARECOMP_MLN_SHADOW=1, runs on the legacy path): every graphics import resolved through
// hle_lookup_impl is handed a generic trampoline; it counts per-symbol invocations and every 5 s logs the busiest
// ones with their rate.  This is the M1 call-surface inventory of the save standing spot (no behaviour change).
#include "mln.h"
#include "mln_shim.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// dispatch.c (overlay fork)
HostFn hle_lookup_legacy(const char *name);
const char *hle_slot_name(uint64_t pc);

int mln_abi_available(void) {
    // S15: MLN takes over only when the Vulkan emission layer is switched on for the A/B run (default: legacy).
    const char *e = getenv("LARECOMP_MLN_VK");
    return e && *e && strcmp(e, "0") != 0;
}

// ---- shadow tracer ----
#define MLN_SHADOW_MAX 4096
static unsigned long long g_shadow_cnt[MLN_SHADOW_MAX];
static unsigned long long g_shadow_prev[MLN_SHADOW_MAX];
static int g_shadow_started;

static int shadow_enabled(void) {
    const char *e = getenv("LARECOMP_MLN_SHADOW");
    return e && *e && strcmp(e, "0") != 0;
}

void mln_abi_env_changed(void) { /* shadow state is read from the env on every lookup */ }

// ---- NVN argument trace (legacy path, LARECOMP_MLN_SHADOW=1 + LARECOMP_MLN_TRACE=1): ring of the last 512 nvn* calls
#define MLN_TRACE_RING 512
#define MLN_TRACE_TAIL 24
static struct { uint32_t slot, _p; uint64_t a[4]; } g_tr[MLN_TRACE_RING];
static uint32_t g_tr_n;
static int tr_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("LARECOMP_MLN_TRACE"); on = e && *e && strcmp(e, "0") != 0; } return on; }
static int calls_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("LARECOMP_MLN_CALLS"); on = e && *e && strcmp(e, "0") != 0; } return on; }

static void *shadow_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(5);
        struct { unsigned long long rate; unsigned long long cum; const char *name; } top[32], tot = {0, 0, NULL};
        int n = 0;
        for (int i = 0; i < MLN_SHADOW_MAX; i++) {
            unsigned long long c = __atomic_load_n(&g_shadow_cnt[i], __ATOMIC_RELAXED);
            if (!c) continue;
            unsigned long long d = c - g_shadow_prev[i];
            g_shadow_prev[i] = c;
            tot.cum += c, tot.rate += d;
            const char *name = hle_slot_name((uint64_t)HLE_BASE + 16ull * (uint64_t)i);
            if (!name || !d) continue;
            if (n < 32) {
                top[n].rate = d; top[n].cum = c; top[n].name = name; n++;
            } else {
                int m = 0;
                for (int k = 1; k < 32; k++) if (top[k].rate < top[m].rate) m = k;
                if (d > top[m].rate) { top[m].rate = d; top[m].cum = c; top[m].name = name; }
            }
        }
        for (int a = 0; a < n; a++)
            for (int b = a + 1; b < n; b++)
                if (top[b].rate > top[a].rate) { typeof(top[0]) t = top[a]; top[a] = top[b]; top[b] = t; }
        char line[2048];
        int len = snprintf(line, sizeof line, "[mln-shadow] total=%llu/s cum=%llu |", tot.rate / 5, tot.cum);
        for (int a = 0; a < n && len < (int)sizeof line - 64; a++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %s=%llu/s", top[a].name, top[a].rate / 5);
        LOG("%s\n", line);
        // (M1 full inventory: cumulative count of every nvn* slot ever hit, whole surface, every tick;
        //  the host log drops lines past ~4 KB, so it is split into <= 1100-char parts on name boundaries)
        static char all[32768];
        int al = 0;
        for (int i = 0; i < MLN_SHADOW_MAX && al < (int)sizeof all - 96; i++) {
            unsigned long long c = __atomic_load_n(&g_shadow_cnt[i], __ATOMIC_RELAXED);
            const char *name = c ? hle_slot_name((uint64_t)HLE_BASE + 16ull * (uint64_t)i) : NULL;
            if (name) al += snprintf(all + al, sizeof all - (size_t)al, " %s=%llu", name, c);
        }
        for (int off = 0, part = 0; off < al; part++) {
            int end = off + 1100;
            if (end >= al) end = al;
            else {
                while (end > off && all[end] != ' ') end--;
                if (end == off) end = off + 1100;
            }
            LOG("[mln-shadow-all] part=%d %.*s\n", part, end - off, all + off);
            off = end;
        }
        if (tr_on()) {
            uint32_t n = g_tr_n < MLN_TRACE_RING ? g_tr_n : MLN_TRACE_RING;
            if (n > MLN_TRACE_TAIL) n = MLN_TRACE_TAIL;
            for (uint32_t k = g_tr_n - n; k < g_tr_n; k++) {
                uint32_t j = k & (MLN_TRACE_RING - 1);
                const char *nm = hle_slot_name((uint64_t)HLE_BASE + 16ull * g_tr[j].slot);
                LOG("[mln-trace] #%u %s x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n", k, nm ? nm : "?",
                    (unsigned long long)g_tr[j].a[0], (unsigned long long)g_tr[j].a[1], (unsigned long long)g_tr[j].a[2], (unsigned long long)g_tr[j].a[3]);
            }
        }
    }
    return NULL;
}

static void mln_shadow_entry(Cpu *c) {
    uint64_t pc = c->pc;
    int i = (int)((pc - HLE_BASE) / 16);
    if (i >= 0 && i < MLN_SHADOW_MAX) __atomic_fetch_add(&g_shadow_cnt[i], 1, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&g_shadow_started, 1, __ATOMIC_SEQ_CST) == 0) {
        LOG("[mln-shadow] tracer on\n");
        pthread_t t;
        if (pthread_create(&t, NULL, shadow_thread, NULL) == 0) pthread_detach(t);
    }
    if (tr_on() && i >= 0 && i < MLN_SHADOW_MAX) {
        uint32_t k = g_tr_n++ & (MLN_TRACE_RING - 1);
        g_tr[k].slot = (uint32_t)i; g_tr[k].a[0] = c->x[0]; g_tr[k].a[1] = c->x[1]; g_tr[k].a[2] = c->x[2]; g_tr[k].a[3] = c->x[3];
    }
    const char *name = hle_slot_name(pc);
    HostFn fn = name ? hle_lookup_legacy(name) : NULL;
    if (fn) fn(c);
}

// ---- MLN-mode call ledger + argument ring (LARECOMP_MLN_TRACE=1): what the game calls while MLN is driving ----
#define MLN_LED_MAX 256
#define MLN_TR_RING 256
#define MLN_TR_TAIL 16
static struct { const char *name; unsigned long long n; } g_led[MLN_LED_MAX];
static unsigned long long g_tr_prev[MLN_LED_MAX];
static int g_led_n;
static volatile int g_led_started;
static struct { const char *name; uint64_t a[4]; uint64_t lr; } g_mtr[MLN_TR_RING];
static uint32_t g_mtr_n;
static pthread_mutex_t g_led_mu = PTHREAD_MUTEX_INITIALIZER;

static void *mln_tr_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(5);
        char line[1900];
        uint32_t n = 0, total = 0;
        struct { const char *name; uint64_t a[4], lr; uint32_t seq; } snap[MLN_TR_TAIL];
        static char all[65536];
        int al = 0;
        int tr = tr_on(), ca = calls_on();
        pthread_mutex_lock(&g_led_mu);
        if (tr) {
            int len = snprintf(line, sizeof line, "[mln-tr] tick calls=%u |", g_mtr_n);
            for (int i = 0; i < g_led_n && len < (int)sizeof line - 96; i++) {
                unsigned long long c = g_led[i].n, d = c - g_tr_prev[i];
                g_tr_prev[i] = c;
                if (d) len += snprintf(line + len, sizeof line - (size_t)len, " %s=%llu/s(%llu)", g_led[i].name, d / 5, c);
            }
            n = g_mtr_n < MLN_TR_RING ? g_mtr_n : MLN_TR_RING;
            total = g_mtr_n;
            if (n > MLN_TR_TAIL) n = MLN_TR_TAIL;
            for (uint32_t k = 0; k < n; k++) {
                uint32_t seq = total - n + k, j = seq & (MLN_TR_RING - 1);
                snap[k].name = g_mtr[j].name; snap[k].a[0] = g_mtr[j].a[0]; snap[k].a[1] = g_mtr[j].a[1];
                snap[k].a[2] = g_mtr[j].a[2]; snap[k].a[3] = g_mtr[j].a[3]; snap[k].lr = g_mtr[j].lr; snap[k].seq = seq;
            }
        }
        if (ca) {  // b195: full cumulative ledger, split so the host log (4KB cap) keeps every symbol
            for (int i = 0; i < g_led_n && al < (int)sizeof all - 96; i++)
                al += snprintf(all + al, sizeof all - (size_t)al, " %s=%llu", g_led[i].name ? g_led[i].name : "?", g_led[i].n);
        }
        pthread_mutex_unlock(&g_led_mu);
        if (tr) {
            LOG("%s\n", line);
            for (uint32_t k = 0; k < n; k++)
                LOG("[mln-tr] #%u %s x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx lr=0x%llx\n", snap[k].seq, snap[k].name ? snap[k].name : "?",
                    (unsigned long long)snap[k].a[0], (unsigned long long)snap[k].a[1], (unsigned long long)snap[k].a[2],
                    (unsigned long long)snap[k].a[3], (unsigned long long)snap[k].lr);
        }
        if (ca) {
            for (int off = 0, part = 0; off < al; part++) {
                int end = off + 1100;
                if (end >= al) end = al;
                else {
                    while (end > off && all[end] != ' ') end--;
                    if (end == off) end = off + 1100;
                }
                LOG("[mln-calls-all] part=%d %.*s\n", part, end - off, all + off);
                off = end;
            }
        }
    }
    return NULL;
}

int g_mln_trace_fast = -1;
void mln_trace_note(const char *name, Cpu *c) {
    static int on = -1, tr = -1;
    if (on < 0) { tr = tr_on(); on = tr || calls_on(); g_mln_trace_fast = on; }
    if (!on) return;
    if (!g_led_started) {
        if (__atomic_exchange_n(&g_led_started, 1, __ATOMIC_SEQ_CST) == 0) {
            LOG("[mln-tr] tracer on\n");
            pthread_t t;
            if (pthread_create(&t, NULL, mln_tr_thread, NULL) == 0) pthread_detach(t);
        }
    }
    if (tr) {
        uint32_t j = __atomic_fetch_add(&g_mtr_n, 1, __ATOMIC_RELAXED) & (MLN_TR_RING - 1);
        g_mtr[j].name = name; g_mtr[j].a[0] = c->x[0]; g_mtr[j].a[1] = c->x[1]; g_mtr[j].a[2] = c->x[2]; g_mtr[j].a[3] = c->x[3];
        g_mtr[j].lr = c->x[30];
    }
    pthread_mutex_lock(&g_led_mu);
    int i = 0;
    for (; i < g_led_n; i++) if (g_led[i].name == name) break;
    if (i == g_led_n && g_led_n < MLN_LED_MAX) { g_led[g_led_n].name = name; g_led[g_led_n].n = 0; g_led_n++; }
    if (i < g_led_n) g_led[i].n++;
    pthread_mutex_unlock(&g_led_mu);
}

// ---- crash-time trace dump: the last MLN-entry calls before a fault ------------------------------------------------
void mln_trace_dump_tail(int n) {
    if (n > MLN_TR_RING) n = MLN_TR_RING;
    uint32_t total = g_mtr_n, cnt = total < (uint32_t)n ? total : (uint32_t)n;
    if (!cnt) { LOG("[mln-tr] (empty ring)\n"); return; }
    LOG("[mln-tr] fault dump: last %u of %u calls\n", cnt, total);
    for (uint32_t k = 0; k < cnt; k++) {
        uint32_t seq = total - cnt + k, j = seq & (MLN_TR_RING - 1);
        LOG("[mln-tr] #%u %s x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx lr=0x%llx\n", seq,
            g_mtr[j].name ? g_mtr[j].name : "?", (unsigned long long)g_mtr[j].a[0], (unsigned long long)g_mtr[j].a[1],
            (unsigned long long)g_mtr[j].a[2], (unsigned long long)g_mtr[j].a[3], (unsigned long long)g_mtr[j].lr);
    }
}
// ---- zero-return watchdog for the pointer / address returning entry points -----------------------------------------
void mln_trace_zero_ret(const char *name, Cpu *c) {
    if (c->x[0] != 0 || !name) return;
    if (strncmp(name, "nvn", 3) != 0) return;
    // fast prefilter: only MemoryPool*/Buffer*/Texture* entries can return guest pointers; command-buffer calls are the bulk
    if (name[3] == 'M') {
        if (strcmp(name, "nvnMemoryPoolMap") && strcmp(name, "nvnMemoryPoolGetBufferAddress") && strcmp(name, "nvnMemoryPoolMapVirtual")) return;
    } else if (name[3] == 'B' && name[4] == 'u') {
        if (strcmp(name, "nvnBufferMap") && strcmp(name, "nvnBufferGetAddress")) return;
    } else if (name[3] == 'T' && name[4] == 'e') {
        if (strcmp(name, "nvnTextureGetTextureAddress") && strcmp(name, "nvnTextureMap")) return;
    } else return;
    static struct { const char *nm; unsigned n; } z[16];
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    int i = 0; for (; i < 16 && z[i].nm; i++) if (z[i].nm == name) break;
    if (i == 16) { pthread_mutex_unlock(&mu); return; }
    if (i == 16 || z[i].nm == NULL) { z[i].nm = name; z[i].n = 0; }
    if (z[i].n++ < 6) {
        pthread_mutex_unlock(&mu);
        LOG("[mln-zero] %s returned 0 (x0=0x%llx x1=0x%llx x2=0x%llx lr=0x%llx)\n", name, (unsigned long long)c->x[0],
            (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[30]);
        return;
    }
    pthread_mutex_unlock(&mu);
}
// ---- legacy fallback probe: MLN is active but a nvn* name has no MLN shim, so hle_lookup_impl would run the legacy
// NVN implementation on MLN state.  Wrap it so the log shows which entry ran and with what arguments.
static unsigned long long g_fb_cnt[MLN_SHADOW_MAX];
static void mln_fallback_entry(Cpu *c) {
    uint64_t pc = c->pc;
    int i = (int)((pc - HLE_BASE) / 16);
    const char *name = hle_slot_name(pc);
    HostFn fn = name ? hle_lookup_legacy(name) : NULL;
    if (i >= 0 && i < MLN_SHADOW_MAX) {
        unsigned long long n = __atomic_fetch_add(&g_fb_cnt[i], 1, __ATOMIC_RELAXED);
        if (n < 12 || (n % 20000) == 0)
            LOG("[mln-fb] #%llu legacy %s x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx lr=0x%llx\n", n, name ? name : "?",
                (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                (unsigned long long)c->x[3], (unsigned long long)c->x[30]);
    }
    if (fn) fn(c);
}
HostFn mln_hle_lookup(const char *name) {
    if (!name || strncmp(name, "nvn", 3) != 0) return NULL;  // graphics imports only
    if (mln_backend_active()) {
        HostFn sh = mln_shim_lookup(name);
        if (sh) return sh;
        if (hle_lookup_legacy(name)) return mln_fallback_entry;
        return NULL;
    }
    if (shadow_enabled()) return mln_shadow_entry;
    return NULL;
}