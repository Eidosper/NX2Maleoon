// OpenHarmony (OHOS) host layer (runtime/platform.h), arm64, musl libc.
// Adapted from upstream runtime/platform/android.c (MIT): the guest window, page write tracking, signals and child
// processes are the same Linux/musl code; Android-only pieces (JNI: vibrate, keep-alive service, wifi/multicast locks,
// device stats, ADPF, driver dialog, logcat) are dropped or stubbed. Logs go to hilog (tag BOTWRecomp) through the
// same stdio pipe pump, and optionally to <data root>/botwrecomp.log.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <hilog/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>
#include <unwind.h>

#include "../input_bind.h"
#include "../ohos_soc.h"
#include "../paths.h"
#include "../platform.h"
#include "../rt.h"
#include "../../android/common/guest_window.h"

uint64_t g_guest_lo;  // the window's start (rt.h GUEST_LO), set by plat_reserve_guest before main()

#define OH_LOG_DOMAIN 0xD004
#define OH_LOG_TAG "BOTWRecomp"

// ---- log file (Settings: log file; diagnostics): <data root>/botwrecomp.log
static pthread_mutex_t g_logf_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_logf;
static char g_early[64 << 10];
static size_t g_early_n;

static void log_keep(char *buf, size_t cap, size_t *n, const char *stamp, size_t sn, const char *line, size_t ln) {
    if (*n + sn + ln + 1 > cap) return;
    memcpy(buf + *n, stamp, sn);
    memcpy(buf + *n + sn, line, ln);
    *n += sn + ln;
    buf[(*n)++] = '\n';
}

static void log_file_line(const char *line) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char stamp[24];
    int sn = snprintf(stamp, sizeof stamp, "%02d:%02d:%02d.%03ld ", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000);
    size_t ln = strlen(line);
    pthread_mutex_lock(&g_logf_lock);
    if (g_logf) {
        fprintf(g_logf, "%s%s\n", stamp, line);
        fflush(g_logf);
    } else if (!g_early_n && g_early[0] != 2) {
        log_keep(g_early, sizeof g_early, &g_early_n, stamp, (size_t)sn, line, ln);
    }
    pthread_mutex_unlock(&g_logf_lock);
}

// The log in a file as well (device.c / launcher.mm call android_log_file under __ANDROID__; kept for the same
// setting on OHOS): on/off switches <data root>/botwrecomp.log.
void android_log_file(bool on) {
    char root[1100];
    snprintf(root, sizeof root, "%s/botwrecomp.log", rt_data_root());
    pthread_mutex_lock(&g_logf_lock);
    if (!on) {
        if (g_logf) fclose(g_logf);
        g_logf = NULL;
    } else if (!g_logf) {
        bool fresh = access(root, F_OK) != 0;
        g_logf = fopen(root, "a");
        if (g_logf && fresh) {
            if (g_early_n) fwrite(g_early, 1, g_early_n, g_logf);
            g_early_n = 0;
            g_early[0] = 2;  // (marker: early buffer handed over)
        }
    }
    pthread_mutex_unlock(&g_logf_lock);
}

// ---- no-op device hooks the shared runtime still calls (Android JNI services do not exist here)
void plat_game_running(bool on) { (void)on; }
void plat_multicast_lock(bool on) { (void)on; }
void plat_wifi_lock(bool on) { (void)on; }
void plat_thread_unpin(void) { ohos_affinity_reset_current(); }
void plat_render_thread_pin(void) { ohos_affinity_on_render_thread(); }
float plat_max_refresh_hz(void) {
    // Set by the ArkTS shell from display.getDefaultDisplaySync().supportedRefreshRates (screenMaxRefreshHz in
    // common/Device.ets -> botw.setDisplayMaxHz): 120 on a 120 Hz panel. framepace_120_ok() needs >= 110.
    const char *e = getenv("BOTWRECOMP_DISPLAY_MAX_HZ");
    float hz = e && *e ? (float)atof(e) : 0;
    return hz > 0 ? hz : 0;
}

static void log_line(const char *line) {
    OH_LOG_Print(LOG_APP, LOG_INFO, OH_LOG_DOMAIN, OH_LOG_TAG, "%{public}s", line);
    log_file_line(line);
}

// ---- stdio -> hilog: the runtime logs with fprintf(stderr); a thread forwards the lines (same as android.c)
static void *log_pump(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[4096];
    size_t n = 0;
    const char *path = getenv("LARECOMP_LOG_FILE");
    int out = path ? open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) : -1;
    for (;;) {
        ssize_t r = read(fd, buf + n, sizeof buf - 1 - n);
        if (r <= 0) break;
        if (out >= 0 && write(out, buf + n, (size_t)r) < 0) { close(out); out = -1; }
        n += (size_t)r;
        char *start = buf, *nl;
        while ((nl = memchr(start, '\n', (size_t)(buf + n - start)))) {
            *nl = 0;
            log_line(start);
            start = nl + 1;
        }
        n = (size_t)(buf + n - start);
        memmove(buf, start, n);
        if (n == sizeof buf - 1) {
            buf[n] = 0;
            log_line(buf);
            n = 0;
        }
    }
    return NULL;
}

static void log_to_hilog(void) {
    static bool done;
    if (done) return;
    done = true;
    int p[2];
    if (pipe(p) != 0) return;
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    dup2(p[1], STDOUT_FILENO);
    dup2(p[1], STDERR_FILENO);
    close(p[1]);
    pthread_t t;
    if (pthread_create(&t, NULL, log_pump, (void *)(intptr_t)p[0]) == 0) pthread_detach(t);
}

// ---- guest address space
// Same as android.c: the window goes in a free hole of the process's address space (guest_window.c, /proc/self/maps).
bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    log_to_hilog();
    if (!g_guest_lo) {
        uint64_t base = gw_reserve(hi - lo, GW_ALIGN, GW_FLOOR, GW_VA_LIMIT);
        if (!base) {
            fprintf(stderr, "FATAL: no room for the guest window (%#llx bytes below 2^39)\n", (unsigned long long)(hi - lo));
            return false;
        }
        g_guest_lo = base;
        fprintf(stderr, "[ohos] guest window %#llx-%#llx\n", (unsigned long long)base, (unsigned long long)(base + hi - lo));
        plat_crash_handler_install();
        return true;
    }
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)lo) { munmap(p, hi - lo); return false; }
    return true;
}

static uint64_t wt_lo, wt_hi;  // (page write tracking, below)
static uint8_t *wt_state;
static uint32_t *wt_wgen;        // per-page monotonic write-fault generation (b395: cheap token for plan UBO cache)
static uint32_t wt_all_epoch;    // bumped whenever tracking loses per-page protection globally
static void wt_lock(void);
static void wt_unlock(void);

bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    if (wt_state && lo < wt_hi && hi > wt_lo) {
        uint64_t a = lo < wt_lo ? wt_lo : lo, e = hi > wt_hi ? wt_hi : hi;
        wt_lock();
        memset(wt_state + ((a - wt_lo) >> 12), 0, (size_t)((e - a) >> 12));
        wt_all_epoch++;
        wt_unlock();
    }
    return mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                -1, 0) == (void *)(uintptr_t)lo;
}

void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

// ---- page write tracking (plat_written_pages): same mprotect/SIGSEGV scheme as android.c (see there for the why)
static uint64_t wt_frun = 256;
static uint64_t wt_n_runs, wt_n_run_pages;
static atomic_flag wt_spin = ATOMIC_FLAG_INIT;
static bool wt_broken;
static void wt_lock(void) { while (atomic_flag_test_and_set_explicit(&wt_spin, memory_order_acquire)) {} }
static void wt_unlock(void) { atomic_flag_clear_explicit(&wt_spin, memory_order_release); }

void plat_write_tracking_enable(uint64_t lo, uint64_t hi) {
    if (wt_state || getenv("LARECOMP_NO_WRITE_TRACKING")) return;
    lo &= ~0xFFFull;
    hi = (hi + 0xFFF) & ~0xFFFull;
    uint8_t *s = calloc((size_t)((hi - lo) >> 12), 1);
    uint32_t *g = calloc((size_t)((hi - lo) >> 12), sizeof(uint32_t));
    if (!s || !g) { free(s); free(g); return; }
    wt_lo = lo; wt_hi = hi;
    wt_state = s;
    wt_wgen = g;
    {
        const char *e = getenv("LARECOMP_WT_FAULT_RUN_KB");
        long kb = e ? atol(e) : 1024;
        wt_frun = kb < 4 ? 1 : (uint64_t)kb >> 2;
    }
    fprintf(stderr, "[ohos] page write tracking on %#llx-%#llx (a fault reopens up to %llu KB each way)\n",
            (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)wt_frun << 2);
}

static uint64_t wt_odd, wt_odd_addr;
static int wt_odd_repeats;
static volatile int wt_reopened;

static bool wt_reopen_all(void) {
    if (mprotect((void *)(uintptr_t)wt_lo, wt_hi - wt_lo, PROT_READ | PROT_WRITE)) return false;
    memset(wt_state, 0, (size_t)((wt_hi - wt_lo) >> 12));
    wt_all_epoch++;
    wt_reopened++;
    return true;
}

static bool wt_fault(uint64_t a) {
    if (!wt_state || a < wt_lo || a >= wt_hi) return false;
    uint64_t p = (a - wt_lo) >> 12, np = (wt_hi - wt_lo) >> 12;
    bool ours = false;
    wt_lock();
    if (wt_state[p] == 1) wt_odd_repeats = 0;
    else if (wt_odd_addr == a && ++wt_odd_repeats > 8) { wt_unlock(); return false; }
    else if (wt_odd_addr != a) wt_odd_addr = a, wt_odd_repeats = 0;
    if (wt_state[p] != 1) wt_odd++;
    if (wt_state[p] == 1) {
        uint64_t s = p, e = p + 1;
        while (s > 0 && p - s < wt_frun && wt_state[s - 1] == 1) s--;
        while (e < np && e - p <= wt_frun && wt_state[e] == 1) e++;
        for (uint64_t k = s; k < e; k++) { wt_state[k] = 2; wt_wgen[k]++; }
        wt_n_runs++, wt_n_run_pages += e - s;
        if (mprotect((void *)(uintptr_t)(wt_lo + (s << 12)), (size_t)(e - s) << 12, PROT_READ | PROT_WRITE))
            ours = wt_reopen_all();
        else ours = true;
        wt_unlock();
        return ours;
    }
    for (uint64_t k = p; k < p + 2 && k < np; k++) {
        if (k != p && wt_state[k] != 1) continue;
        if (k == p && wt_state[k] == 0) {
            if (mprotect((void *)(uintptr_t)(wt_lo + (k << 12)), 4096, PROT_READ | PROT_WRITE)) {
                if (errno == ENOMEM && wt_reopen_all()) ours = true;
                break;
            }
            wt_wgen[k]++;
            ours = true;
            continue;
        }
        wt_state[k] = 2;
        wt_wgen[k]++;
        if (mprotect((void *)(uintptr_t)(wt_lo + (k << 12)), 4096, PROT_READ | PROT_WRITE)) {
            ours = wt_reopen_all();
            break;
        }
        ours = true;
    }
    wt_unlock();
    return ours;
}

static int plat_write_tracking_state(uint64_t a, uint64_t *odd) {
    *odd = wt_odd;
    if (!wt_state || a < wt_lo || a >= wt_hi) return -1;
    return wt_state[(a - wt_lo) >> 12];
}

void plat_write_prepare(uint64_t addr, uint64_t size) {
    if (!wt_state || !size || addr + size <= wt_lo || addr >= wt_hi) return;
    uint64_t a = addr < wt_lo ? wt_lo : addr, e = addr + size > wt_hi ? wt_hi : addr + size;
    uint64_t p0 = (a - wt_lo) >> 12, p1 = (e - wt_lo + 0xFFF) >> 12;
    wt_lock();
    for (uint64_t p = p0; p < p1;) {
        if (wt_state[p] != 1) { p++; continue; }
        uint64_t q = p;
        while (q < p1 && wt_state[q] == 1) { wt_state[q] = 2; wt_wgen[q]++; q++; }
        mprotect((void *)(uintptr_t)(wt_lo + (p << 12)), (q - p) << 12, PROT_READ | PROT_WRITE);
        p = q;
    }
    wt_unlock();
}

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    if (!wt_state || addr < wt_lo || addr + size > wt_hi) return -1;
    *page = 4096;
    {
        static int logged;
        if (wt_reopened != logged) {
            logged = wt_reopened;
            fprintf(stderr, "[ohos] page write tracking: out of memory mappings, the window reopened whole (%d)\n", logged);
        }
    }
    uint64_t p0 = (addr - wt_lo) >> 12, p1 = (addr + size - wt_lo + 0xFFF) >> 12;
    int n = 0;
    wt_lock();
    for (uint64_t p = p0; p < p1;) {
        if (wt_state[p] == 1) { p++; continue; }
        uint64_t q = p;
        for (; q < p1 && wt_state[q] != 1; q++) {
            if (n < max) pages[n] = wt_lo + (q << 12);
            n++;
        }
        if (!wt_broken) {
            for (uint64_t k = p; k < q; k++) wt_state[k] = 1;
            if (mprotect((void *)(uintptr_t)(wt_lo + (p << 12)), (q - p) << 12, PROT_READ)) {
                if (errno == ENOMEM && wt_reopen_all()) { wt_unlock(); return -1; }
                for (uint64_t k = p; k < q; k++) wt_state[k] = 0;
                mprotect((void *)(uintptr_t)(wt_lo + (p << 12)), (q - p) << 12, PROT_READ | PROT_WRITE);
                wt_broken = true;
                fprintf(stderr, "[ohos] page write tracking: mprotect failed (%d), no new pages tracked\n", errno);
            }
        }
        p = q;
    }
    wt_unlock();
    return n > max ? max : n;
}

int plat_pages_token(uint64_t addr, uint64_t size, uint64_t *out) {
    if (!wt_state || !size || addr < wt_lo || addr >= wt_hi || addr + size > wt_hi) return 0;
    uint64_t p0 = (addr - wt_lo) >> 12, p1 = (addr + size - wt_lo + 0xFFF) >> 12;
    uint64_t h = 1469598103934665603ull ^ ((uint64_t)wt_all_epoch * 0x9e3779b97f4a7c15ull);
    wt_lock();
    for (uint64_t p = p0; p < p1; p++) {
        if (wt_state[p] != 1) { wt_unlock(); return 0; }
        h = (h ^ (uint64_t)wt_wgen[p]) * 1099511628211ull;
    }
    wt_unlock();
    *out = h | 1;
    return 1;
}

void plat_pages_rearm(uint64_t addr, uint64_t size) {
    if (!wt_state || !size || addr < wt_lo || addr >= wt_hi || addr + size > wt_hi) return;
    uint64_t p0 = (addr - wt_lo) >> 12, p1 = (addr + size - wt_lo + 0xFFF) >> 12;
    wt_lock();
    for (uint64_t p = p0; p < p1;) {
        if (wt_state[p] == 1) { p++; continue; }
        uint64_t q = p;
        while (q < p1 && wt_state[q] != 1) q++;
        if (!mprotect((void *)(uintptr_t)(wt_lo + (p << 12)), (size_t)(q - p) << 12, PROT_READ)) {
            for (uint64_t k = p; k < q; k++) wt_state[k] = 1;
        }
        p = q;
    }
    wt_unlock();
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)(uintptr_t)addr, size, p);
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -8);  // (fails quietly if not allowed)
}

// ---- process
void plat_init(void) { log_to_hilog(); }

// "The executable": a file in the app's data root (files/res/botwrecompohos) so runtime/paths.c finds shipped
// resources (fonts, icon, ...) next to it as on the desktop.
bool plat_exe_path(char *buf, size_t size) {
    const char *root = getenv("LARECOMP_DATA_ROOT");
    if (!root || !*root) return false;
    return (size_t)snprintf(buf, size, "%s/res/botwrecompohos", root) < size;
}

void plat_exec(char *const argv[]) { (void)argv; }  // (an app process can't replace itself: the caller reports it)

// ---- diagnostics (same as android.c; no Android driver dialog)
static __thread char fatal_message[1024];
void rt_fatal_message(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(fatal_message, sizeof fatal_message, format, args);
    va_end(args);
    fprintf(stderr, "FATAL: %s", fatal_message);
    rt_fatal_trace();
}

const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di) || !di.dli_sname) return NULL;
    if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_saddr;
    return di.dli_sname;
}

void plat_fatal_notice(void) {
    extern void vk_pass_ring_dump(void);
    vk_pass_ring_dump();
    fflush(stderr);
    char message[1400];
    snprintf(message, sizeof message, "BOTWRecomp stopped because of an error.\n\n%s\n\n"
             "Please include a screenshot of this message in your bug report.\nMore details: hilog, tag BOTWRecomp.",
             fatal_message[0] ? fatal_message : "The runtime encountered a fatal error.");
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "BOTWRecomp", message, NULL);
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

typedef struct { void **pcs; int n, max; } Trace;
static _Unwind_Reason_Code trace_step(struct _Unwind_Context *ctx, void *arg) {
    Trace *t = arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc && t->n < t->max) t->pcs[t->n++] = (void *)pc;
    return t->n < t->max ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void plat_print_backtrace(void) {
    void *bt[64];
    Trace t = {bt, 0, 64};
    _Unwind_Backtrace(trace_step, &t);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    for (int i = 0; i < t.n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *s = plat_symbol(pc, &off);
        if (!s && ours) s = rt_host_fn_name(pc, &off);
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (%s+%llx)\n", i, (unsigned long long)pc, s, (unsigned long long)off,
                       mod, (unsigned long long)moff);
        else fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
    }
}

// The game's code reading the null page (an address under 64 KB): the load answers zero and the code goes on.
// Same as android.c (aarch64 instruction decode; ucontext_t.uc_mcontext is the kernel sigcontext with _GNU_SOURCE).
static bool null_read(ucontext_t *uc, uint64_t fa, uint64_t pc) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_NULL_READS") != NULL;
    if (off || fa >= 0x10000 || (pc & 3)) return false;
    bool game = pc >= GUEST_LO && pc < GUEST_HI;
    if (!game) {
        Dl_info di = {0};
        game = dladdr((void *)(uintptr_t)pc, &di) && di.dli_fname && strstr(di.dli_fname, "botwgame");
    }
    if (!game) return false;
    uint32_t in = *(const uint32_t *)(uintptr_t)pc;
    int rt = in & 31, rt2 = -1;
    if ((in & 0x3B000000u) == 0x39000000u) {
        int opc = (in >> 22) & 3, size = in >> 30;
        if (opc == 0 || (opc == 2 && size == 3)) return false;
    } else if ((in & 0x3B200C00u) == 0x38000000u || (in & 0x3B200C00u) == 0x38200800u) {
        int opc = (in >> 22) & 3, size = in >> 30;
        if (opc == 0 || (opc == 2 && size == 3)) return false;
    } else if ((in & 0x3BC00000u) == 0x29400000u) {
        rt2 = (in >> 10) & 31;
    } else return false;
    if (rt < 31) uc->uc_mcontext.regs[rt] = 0;
    if (rt2 >= 0 && rt2 < 31) uc->uc_mcontext.regs[rt2] = 0;
    uc->uc_mcontext.pc = pc + 4;
    static uint64_t seen[32];
    static int nseen;
    bool known = false;
    for (int i = 0; i < nseen && !known; i++) known = seen[i] == pc;
    if (!known && nseen < 32) {
        seen[nseen++] = pc;
        Dl_info di = {0};
        uint64_t mo = dladdr((void *)(uintptr_t)pc, &di) ? pc - (uint64_t)(uintptr_t)di.dli_fbase : pc;
        fprintf(stderr, "[ohos] the game's code read address %#llx: zero, and on (%s+%llx, lr %llx)\n",
                (unsigned long long)fa, game && pc >= GUEST_LO && pc < GUEST_HI ? "guest" : "botwgame.so",
                (unsigned long long)mo, (unsigned long long)uc->uc_mcontext.regs[30]);
    }
    return true;
}

static bool null_call_native(ucontext_t *uc, uint64_t pc) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_NULL_CALLS") != NULL;
    uint64_t lr = uc->uc_mcontext.regs[30];
    if (off || pc >= 0x10000 || lr < GUEST_LO || lr >= GUEST_HI || (lr & 3)) return false;
    uc->uc_mcontext.regs[0] = 0;
    uc->uc_mcontext.pc = lr;
    static int n;
    if (n++ < 10) fprintf(stderr, "[ohos] the game's code called address %#llx: returned 0 (lr %llx)\n",
                          (unsigned long long)pc, (unsigned long long)lr);
    return true;
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
    if (sig == SIGSEGV && pc < 0x10000) {
        fprintf(stderr, "*** raw fault pc=%llx lr=%llx sp=%llx fp=%llx\n",
                (unsigned long long)pc, (unsigned long long)lr, (unsigned long long)uc->uc_mcontext.sp,
                (unsigned long long)uc->uc_mcontext.regs[29]);
        uint64_t fp = uc->uc_mcontext.regs[29];
        int nf = 0;
        while (fp >= 0x100000000ull && !(fp & 7) && nf < 24) {
            const uint64_t *fr = (const uint64_t *)(uintptr_t)fp;
            uint64_t next = fr[0], ret = fr[1];
            if (!ret) break;
            Dl_info di = {0};
            if (dladdr((void *)(uintptr_t)ret, &di) && di.dli_fname) {
                uint64_t off = ret - (uint64_t)(uintptr_t)di.dli_fbase;
                const char *bn = strrchr(di.dli_fname, '/');
                const char *s = plat_symbol(ret, NULL);
                fprintf(stderr, "*** fp[%d]=%s+%llx %s\n", nf, bn ? bn + 1 : di.dli_fname,
                        (unsigned long long)off, s ? s : "");
            } else {
                fprintf(stderr, "*** fp[%d]=%llx ?\n", nf, (unsigned long long)ret);
            }
            nf++;
            if (next <= fp) break;
            fp = next;
        }
    }
    {
        extern int g_fault_wnr;
        g_fault_wnr = -1;
        struct _aarch64_ctx *h = (struct _aarch64_ctx *)(void *)uc->uc_mcontext.__reserved;
        for (int i = 0; i < 64 && h->magic && h->size; i++, h = (struct _aarch64_ctx *)((char *)h + h->size))
            if (h->magic == ESR_MAGIC) { g_fault_wnr = (int)((((struct esr_context *)h)->esr >> 6) & 1); break; }
    }
    if (rt_fault_watch(fa, pc)) return;
    {
        extern int g_fault_wnr;
        if (sig == SIGSEGV && pc < 0x10000 && null_call_native(uc, pc)) return;
        if (sig == SIGSEGV && g_fault_wnr != 1 && null_read(uc, fa, pc)) return;
    }
    if (sig == SIGSEGV && wt_fault(fa)) return;
    if (sig == SIGSEGV) {
        extern int g_fault_wnr;
        uint64_t odd;
        int st = plat_write_tracking_state(fa, &odd);
        fprintf(stderr, "*** SIGSEGV code %d (%s), write %d, page tracking %d, odd write faults %llu\n", si->si_code,
                si->si_code == SEGV_ACCERR ? "no access" : si->si_code == SEGV_MAPERR ? "not mapped" : "other", g_fault_wnr,
                st, (unsigned long long)odd);
    }
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    if (pc >= GUEST_LO && pc < GUEST_HI) {
        extern Cpu *kernel_current_cpu(void);
        Cpu *c = kernel_current_cpu();
        if (c) {
            memcpy(c->x, uc->uc_mcontext.regs, 31 * sizeof c->x[0]);
            c->sp = uc->uc_mcontext.sp;
            c->pc = pc;
        }
    }
    rt_fault_report(what, fa, pc, lr);
}

void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

// ---- child processes (same as android.c; on the phone the sandbox normally refuses them: callers report failure)
extern char **environ;

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log_path ? log_path : "/dev/null",
                                     O_WRONLY | O_CREAT | (append_log ? O_APPEND : O_TRUNC), 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return rc ? 0 : (PlatProc)pid;
}

void plat_proc_kill(PlatProc p) {
    kill(-(pid_t)p, SIGKILL);
    waitpid((pid_t)p, NULL, 0);
}

int plat_proc_wait(PlatProc p, bool block) {
    int st = 0;
    pid_t r = waitpid((pid_t)p, &st, block ? 0 : WNOHANG);
    if (r == 0) return -1;
    if (r < 0) return 255;
    return WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 255;
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb, (void)flag, (void)ftw;
    return remove(path);
}
bool plat_remove_tree(const char *dir) { return nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS) == 0; }

void plat_terminate(void) {
    fflush(stderr);
    usleep(100000);
    _exit(0);
}
// ---- OHOS stubs for the mobile platform.h surface (stats/ADPF/vibration: not available yet; values read as unknown)
int __system_property_get(const char *name, char *value) {
    (void)name;
    if (value) value[0] = 0;
    return 0;
}

void plat_vibrate(int amplitude, int ms) { (void)amplitude; (void)ms; }

void plat_device_stats(PlatDeviceStats *out) {
    memset(out, 0, sizeof *out);
    out->batt_temp_c = -1;
    out->batt_pct = -1;
    out->thermal = -1;
    out->headroom = -1;
    out->plugged = -1;
    // The performance overlay's memory row (perf_overlay.mm): this process's RSS and the system's MemAvailable.
    // Keep this cheap and fail-soft; battery/thermal hooks on OHOS are not wired yet and stay "--".
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long size = 0, resident = 0;
        if (fscanf(f, "%lu %lu", &size, &resident) == 2) {
            long pg = sysconf(_SC_PAGESIZE);
            if (pg > 0) out->rss_mb = (uint32_t)((resident * (unsigned long)pg) / (1024 * 1024));
        }
        fclose(f);
    }
    f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[256];
        unsigned long kb = 0;
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "MemAvailable: %lu kB", &kb) == 1) {
                out->avail_mb = (uint32_t)(kb / 1024);
                break;
            }
        }
        fclose(f);
    }
}

void plat_frame_work(uint64_t work_ns, uint64_t target_ns) { (void)work_ns; (void)target_ns; }
void plat_frame_work_gpu(uint64_t cpu_ns, uint64_t gpu_ns, uint64_t target_ns, uint64_t game_ns) {
    (void)cpu_ns; (void)gpu_ns; (void)target_ns; (void)game_ns;
}
void plat_render_work(uint64_t work_ns, uint64_t target_ns) { (void)work_ns; (void)target_ns; }
void plat_adpf_stats(PlatAdpfStats *out) { memset(out, 0, sizeof *out); out->state = -1; }
void plat_gpu_clock_mhz(int *now_mhz, int *cap_mhz) { if (now_mhz) *now_mhz = 0; if (cap_mhz) *cap_mhz = 0; }

// ---- BOTWRecompAndroid bits that do not apply on OHOS (no adrenotools driver loader)
void vk_android_load(void) {}
const char *vk_driver_rejected(void) { return ""; }  // (the driver system stood in for: none)
bool vk_driver_custom(void) { return false; }         // (a driver the user chose runs: never on OHOS for now)

// (hle/benchmark.c) app version string shown in the benchmark report; the ArkTS shell may set BOTWRECOMP_VERSION.
const char *launcher_app_version(void) {
    static char v[64];
    if (!v[0]) {
        const char *e = getenv("BOTWRECOMP_VERSION");
        snprintf(v, sizeof v, "%s", e && *e ? e : "0.1.0-ohos");
    }
    return v;
}
