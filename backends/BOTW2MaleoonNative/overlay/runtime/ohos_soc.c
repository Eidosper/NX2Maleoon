// BOTWRecomp OHOS: CPU topology probe and experimental affinity/QoS profiles (see ohos_soc.h).
//
// Profiles (botwrecomp_launcher.ini: cpu_affinity = ..., or BOTW_CPU_AFFINITY env for development):
//   off            P0 baseline: no affinity / no QoS (default)
//   qos            P1: no affinity; render + guest main get OH_QoS_SetThreadQoS(QOS_USER_INTERACTIVE)
//   render_prime   P2: render thread -> prime cluster (highest max-frequency cluster)
//   critical_big   P3: render + guest main -> all clusters except little
//   split          P4: render -> middle clusters (exclude little & prime); guest main -> prime cluster
//   all_big        P5: every runtime thread that passes our hooks -> all clusters except little
//   little         P6: render + guest main -> little cluster (negative control, expected slower)
//   split_qos      P7: split + QoS interactive on render + guest main
//
// All masks come from sysfs at runtime. If the topology cannot be read or has fewer than 2 clusters, every
// non-off profile logs the reason and leaves scheduling untouched (affinity_effective=0).
#define _GNU_SOURCE
#include "ohos_soc.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "rt.h"

#define SOC_MAX_CPUS 128
#define SOC_MAX_CLUSTERS 12
#define SOC_TOPOLOGY_PATH "cache/soc-topology.txt"
#define SOC_TOPOLOGY_TMP  "cache/soc-topology.txt.tmp"

typedef struct {
    int cpus[SOC_MAX_CPUS];
    int n;
    int max_khz;
    int first_cpu;
    int mid_cpu;
    char name[24];
} SocCluster;

typedef struct {
    bool topology_ok;
    bool affinity_effective;
    int ncpu;              // highest online CPU index + 1 / proc processor count
    int online_count;
    int max_khz[SOC_MAX_CPUS];
    bool online[SOC_MAX_CPUS];
    int core_id[SOC_MAX_CPUS];
    int pkg_id[SOC_MAX_CPUS];
    bool has_sibling[SOC_MAX_CPUS];
    int sibling_id[SOC_MAX_CPUS];
    int sibling_groups;
    int nclusters;
    SocCluster cl[SOC_MAX_CLUSTERS];
    cpu_set_t online_set;
    char model[160];
    char hardware[160];
    char profile[32];
    char updated[32];
} SocState;

static SocState g;
static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_file_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_inited;

static void write_topology_file(void);

// First successful affinity/QoS application rewrites cache/soc-topology.txt so the diagnostics page shows
// affinity_effective=1 for this run.
static void mark_affinity_effective(void) {
    if (__atomic_exchange_n(&g.affinity_effective, true, __ATOMIC_ACQ_REL)) return;
    pthread_mutex_lock(&g_file_mu);
    write_topology_file();
    pthread_mutex_unlock(&g_file_mu);
}

static void log_line(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LOG("%s", buf);
}

static bool read_text(const char *path, char *out, size_t cap) {
    if (cap == 0) return false;
    out[0] = 0;
    FILE *f = fopen(path, "re");
    if (!f) return false;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = 0;
    while (n > 0) {
        unsigned char c = (unsigned char)out[n - 1];
        if (c == '\n' || c == '\r' || c == 0 || c == ' ' || c == '\t') out[--n] = 0;
        else break;
    }
    return n > 0;
}

static int read_long(const char *path, int *out) {
    char buf[64];
    if (!read_text(path, buf, sizeof buf)) return 0;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) return 0;
    *out = (int)v;
    return 1;
}

static bool profile_valid(const char *p) {
    static const char *const ok[] = {
        "off", "qos", "render_prime", "critical_big", "split", "all_big", "little", "split_qos",
    };
    for (unsigned i = 0; i < sizeof ok / sizeof *ok; i++)
        if (strcmp(p, ok[i]) == 0) return true;
    return false;
}

static bool ini_get(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool found = false;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char k[64] = {0}, v[256] = {0};
        if (sscanf(line, " %63[^= ] = %255[^\r\n]", k, v) < 2) continue;
        if (strcmp(k, key) != 0) continue;
        char *e = v + strlen(v);
        while (e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) --e;
        *e = 0;
        snprintf(out, cap, "%s", v);
        found = true;
        break;
    }
    fclose(f);
    return found;
}

static void read_profile(void) {
    // Baseline build: QoS interactive is on by default (measured ~0.5-1.3ms lower render_cpu). Environment wins
    // (BOTW_CPU_AFFINITY=off disables); a launcher.ini profile other than "off" overrides the default.
    snprintf(g.profile, sizeof g.profile, "qos");
    const char *e = getenv("BOTW_CPU_AFFINITY");
    if (e && *e && profile_valid(e)) {
        snprintf(g.profile, sizeof g.profile, "%s", e);
        return;
    }
    char path[1200], v[64] = {0};
    const char *root = getenv("LARECOMP_DATA_ROOT");
    if (root && *root) snprintf(path, sizeof path, "%s/botwrecomp_launcher.ini", root);
    else snprintf(path, sizeof path, "botwrecomp_launcher.ini");
    if (ini_get(path, "cpu_affinity", v, sizeof v) && profile_valid(v) && strcmp(v, "off") != 0)
        snprintf(g.profile, sizeof g.profile, "%s", v);
}

// Parse "0-3,8,10-11" into a cpu_set_t. Returns number of CPUs set.
static int parse_cpu_list(const char *s, cpu_set_t *set) {
    CPU_ZERO(set);
    int count = 0;
    const char *p = s;
    while (*p) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (!*p) break;
        char *end = NULL;
        long a = strtol(p, &end, 10);
        if (end == p) break;
        p = end;
        long b = a;
        if (*p == '-') {
            p++;
            b = strtol(p, &end, 10);
            if (end == p) break;
            p = end;
        }
        if (a < 0) a = 0;
        if (b >= SOC_MAX_CPUS) b = SOC_MAX_CPUS - 1;
        for (long c = a; c <= b; c++) {
            if (!CPU_ISSET((int)c, set)) {
                CPU_SET((int)c, set);
                count++;
            }
        }
        if (*p == ',') p++;
        else if (*p && !isspace((unsigned char)*p)) break;
    }
    return count;
}

static void cluster_add(SocCluster *cl, int cpu) {
    if (cl->n == 0) cl->first_cpu = cpu;
    cl->cpus[cl->n++] = cpu;
}

static void cluster_sort(SocCluster *cl) {
    for (int i = 0; i < cl->n; i++)
        for (int j = i + 1; j < cl->n; j++)
            if (cl->cpus[j] < cl->cpus[i]) {
                int t = cl->cpus[i]; cl->cpus[i] = cl->cpus[j]; cl->cpus[j] = t;
            }
    cl->first_cpu = cl->n ? cl->cpus[0] : -1;
    cl->mid_cpu = cl->n ? cl->cpus[cl->n / 2] : -1;
}

static void format_cpu_list(const SocCluster *cl, char *out, size_t cap) {
    size_t off = 0;
    out[0] = 0;
    for (int i = 0; i < cl->n && off + 8 < cap; i++)
        off += (size_t)snprintf(out + off, cap - off, "%s%d", i ? "," : "", cl->cpus[i]);
}

static void format_cpu_ranges(const SocCluster *cl, char *out, size_t cap) {
    size_t off = 0;
    out[0] = 0;
    for (int i = 0; i < cl->n && off + 16 < cap;) {
        int a = cl->cpus[i], b = a;
        while (i + 1 < cl->n && cl->cpus[i + 1] == b + 1) b = cl->cpus[++i];
        if (off) off += (size_t)snprintf(out + off, cap - off, ",");
        if (b != a) off += (size_t)snprintf(out + off, cap - off, "%d-%d", a, b);
        else off += (size_t)snprintf(out + off, cap - off, "%d", a);
        i++;
    }
}

static void read_cpuinfo_basics(void) {
    // /proc/cpuinfo gives a reliable logical CPU count even if sysfs cpufreq is restricted.
    char line[512];
    FILE *f = fopen("/proc/cpuinfo", "re");
    int max_proc = -1, procs = 0;
    bool seen[SOC_MAX_CPUS] = {0};
    if (f) {
        while (fgets(line, sizeof line, f)) {
            int id = -1;
            if (sscanf(line, "processor : %d", &id) == 1 || sscanf(line, "processor\t: %d", &id) == 1) {
                if (id >= 0 && id < SOC_MAX_CPUS) seen[id] = true;
                if (id > max_proc) max_proc = id;
                procs++;
            } else if (!g.hardware[0] && (strncmp(line, "Hardware", 8) == 0 || strncmp(line, "Model", 5) == 0)) {
                char *colon = strchr(line, ':');
                if (colon) {
                    snprintf(g.hardware, sizeof g.hardware, "%s", colon + 1);
                    char *e = g.hardware + strlen(g.hardware);
                    while (e > g.hardware && isspace((unsigned char)e[-1])) *--e = 0;
                    char *b = g.hardware;
                    while (*b && isspace((unsigned char)*b)) b++;
                    if (b != g.hardware) memmove(g.hardware, b, strlen(b) + 1);
                }
            }
        }
        fclose(f);
    }
    g.ncpu = max_proc + 1;
    if (g.ncpu < procs) g.ncpu = procs;
    if (g.ncpu <= 0) g.ncpu = 1;
    if (g.ncpu > SOC_MAX_CPUS) g.ncpu = SOC_MAX_CPUS;
}

static void read_sysfs_topology(void) {
    cpu_set_t online;
    CPU_ZERO(&online);
    char buf[512];
    int n_online = 0;
    if (read_text("/sys/devices/system/cpu/online", buf, sizeof buf))
        n_online = parse_cpu_list(buf, &online);
    if (n_online == 0) {
        // Fallback: the CPUs this process is actually allowed to run on.
        if (sched_getaffinity(0, sizeof online, &online) == 0) {
            for (int c = 0; c < SOC_MAX_CPUS; c++)
                if (CPU_ISSET(c, &online)) n_online++;
        }
    }
    if (n_online == 0) {
        for (int c = 0; c < g.ncpu; c++) CPU_SET(c, &online);
        n_online = g.ncpu;
    }
    // Intersect with our own affinity mask (a container / system profile may restrict some CPUs).
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof allowed, &allowed) == 0) {
        for (int c = 0; c < SOC_MAX_CPUS; c++)
            if (CPU_ISSET(c, &online) && !CPU_ISSET(c, &allowed)) CPU_CLR(c, &online);
    }
    g.online_set = online;
    g.online_count = 0;
    for (int c = 0; c < SOC_MAX_CPUS; c++) {
        if (CPU_ISSET(c, &online)) {
            g.online[c] = true;
            g.online_count++;
            if (c + 1 > g.ncpu) g.ncpu = c + 1;
        }
    }

    // Per-CPU max frequency (kHz). Missing files stay 0 and are handled by the clustering fallback.
    for (int c = 0; c < g.ncpu; c++) {
        if (!g.online[c]) continue;
        char path[160];
        int khz = 0;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        if (!read_long(path, &khz) || khz <= 0) {
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", c);
            if (!read_long(path, &khz) || khz <= 0) khz = 0;
        }
        g.max_khz[c] = khz;
    }

    // Group by max frequency into clusters (equal max_khz = one cluster).
    g.nclusters = 0;
    bool any_freq = false;
    for (int c = 0; c < g.ncpu; c++) {
        if (!g.online[c]) continue;
        int khz = g.max_khz[c];
        if (khz > 0) any_freq = true;
        int idx = -1;
        if (khz > 0) {
            for (int k = 0; k < g.nclusters; k++)
                if (g.cl[k].max_khz == khz) { idx = k; break; }
        }
        if (idx < 0) {
            if (g.nclusters < SOC_MAX_CLUSTERS) {
                idx = g.nclusters++;
                memset(&g.cl[idx], 0, sizeof g.cl[idx]);
                g.cl[idx].max_khz = khz;
                g.cl[idx].first_cpu = g.cl[idx].mid_cpu = -1;
            } else {
                // More distinct frequencies than slots: put it in the highest cluster.
                idx = g.nclusters - 1;
            }
        }
        cluster_add(&g.cl[idx], c);
    }
    if (!any_freq && g.nclusters > 0) {
        // No cpufreq at all: one "all" cluster; affinity profiles cannot pick fast/slow clusters.
        g.cl[0].max_khz = 0;
    }
    // Sort clusters ascending by max frequency (0/unknown last logically as little, but if mixed missing freq
    // treat missing as 0 so it sorts first - conservative: never pick an unknown cluster as prime).
    for (int i = 0; i < g.nclusters; i++)
        for (int j = i + 1; j < g.nclusters; j++)
            if (g.cl[j].max_khz < g.cl[i].max_khz) {
                SocCluster t = g.cl[i]; g.cl[i] = g.cl[j]; g.cl[j] = t;
            }

    // Names by position: little / effbig / perf / prime (or little / big for 2 clusters).
    for (int i = 0; i < g.nclusters; i++) {
        SocCluster *cl = &g.cl[i];
        cluster_sort(cl);
        if (g.nclusters == 1) snprintf(cl->name, sizeof cl->name, "all");
        else if (i == 0) snprintf(cl->name, sizeof cl->name, "little");
        else if (g.nclusters == 2) snprintf(cl->name, sizeof cl->name, "big");
        else if (i == g.nclusters - 1) snprintf(cl->name, sizeof cl->name, "prime");
        else if (i == g.nclusters - 2) snprintf(cl->name, sizeof cl->name, "perf");
        else snprintf(cl->name, sizeof cl->name, "effbig");
    }

    // SMT / siblings.
    g.sibling_groups = 0;
    for (int c = 0; c < g.ncpu; c++) {
        g.core_id[c] = -1;
        g.pkg_id[c] = -1;
        g.sibling_id[c] = -1;
        if (!g.online[c]) continue;
        char path[160], sbuf[64];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/core_id", c);
        read_long(path, &g.core_id[c]);
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", c);
        read_long(path, &g.pkg_id[c]);
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", c);
        if (read_text(path, sbuf, sizeof sbuf)) {
            g.has_sibling[c] = true;
            // The sibling-list string identifies the group; assign a compact group id.
            int found = -1;
            for (int prev = 0; prev < c; prev++) {
                if (!g.online[prev] || !g.has_sibling[prev]) continue;
                // Re-read is cheap enough (only once at init) but simpler: group by core_id + package when valid.
                if (g.core_id[c] >= 0 && g.core_id[prev] == g.core_id[c] && g.pkg_id[prev] == g.pkg_id[c]) {
                    found = g.sibling_id[prev];
                    break;
                }
            }
            if (found < 0) found = g.sibling_groups++;
            g.sibling_id[c] = found;
        } else if (g.core_id[c] >= 0) {
            int found = -1;
            for (int prev = 0; prev < c; prev++) {
                if (g.online[prev] && g.core_id[prev] == g.core_id[c] && g.pkg_id[prev] == g.pkg_id[c]) {
                    found = g.sibling_id[prev];
                    break;
                }
            }
            if (found < 0) found = g.sibling_groups++;
            g.sibling_id[c] = found;
            g.has_sibling[c] = true;
        }
    }

    g.topology_ok = g.nclusters >= 2;
}

static void build_cpu_mask(int cluster_index, cpu_set_t *set) {
    CPU_ZERO(set);
    if (cluster_index < 0 || cluster_index >= g.nclusters) return;
    for (int i = 0; i < g.cl[cluster_index].n; i++) CPU_SET(g.cl[cluster_index].cpus[i], set);
}

static void build_non_little(cpu_set_t *set) {
    CPU_ZERO(set);
    for (int k = 1; k < g.nclusters; k++)
        for (int i = 0; i < g.cl[k].n; i++) CPU_SET(g.cl[k].cpus[i], set);
}

static void build_middle(cpu_set_t *set) {
    // Clusters strictly between little and prime: used by split (P4) for the render thread.
    CPU_ZERO(set);
    for (int k = 1; k < g.nclusters - 1; k++)
        for (int i = 0; i < g.cl[k].n; i++) CPU_SET(g.cl[k].cpus[i], set);
    if (CPU_COUNT(set) == 0 && g.nclusters >= 2) {
        // 2 clusters: no middle; use the lower (big) cluster, guest main gets prime/last.
        build_cpu_mask(1, set);
    }
}

static void write_topology_file(void) {
    mkdir("cache", 0755);
    char out[8192];
    size_t off = 0;
    int smt = (g.sibling_groups > 0 && g.sibling_groups < g.online_count) ? 1 : 0;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(g.updated, sizeof g.updated, "%Y-%m-%dT%H:%M:%S", &tm);
#define AP(...) do { if (off < sizeof out) { int _n = snprintf(out + off, sizeof out - off, __VA_ARGS__); if (_n > 0) off += (size_t)_n < sizeof out - off ? (size_t)_n : sizeof out - off - 1; } } while (0)
    AP("magic=BOTWSOC1\n");
    AP("model=%s\n", g.model[0] ? g.model : "unknown");
    AP("hardware=%s\n", g.hardware[0] ? g.hardware : "unknown");
    AP("logical=%d\n", g.ncpu);
    AP("online=%d\n", g.online_count);
    AP("clusters=%d\n", g.nclusters);
    AP("smt=%d\n", smt);
    AP("sibling_groups=%d\n", g.sibling_groups);
    AP("affinity_supported=%d\n", g.topology_ok ? 1 : 0);
    AP("affinity_profile=%s\n", g.profile);
    AP("affinity_effective=%d\n", g.affinity_effective ? 1 : 0);
    AP("updated=%s\n", g.updated);
    for (int k = 0; k < g.nclusters; k++) {
        char cpus[512];
        format_cpu_list(&g.cl[k], cpus, sizeof cpus);
        AP("cluster%d_name=%s\n", k, g.cl[k].name);
        AP("cluster%d_cpus=%s\n", k, cpus);
        AP("cluster%d_max_khz=%d\n", k, g.cl[k].max_khz);
        AP("cluster%d_first_cpu=%d\n", k, g.cl[k].first_cpu);
        AP("cluster%d_mid_cpu=%d\n", k, g.cl[k].mid_cpu);
    }
#undef AP
    FILE *f = fopen(SOC_TOPOLOGY_TMP, "wb");
    if (f) {
        bool ok = fwrite(out, 1, off, f) == off && fflush(f) == 0;
        if (fclose(f) != 0) ok = false;
        if (ok) {
            remove(SOC_TOPOLOGY_PATH);
            if (rename(SOC_TOPOLOGY_TMP, SOC_TOPOLOGY_PATH) != 0) remove(SOC_TOPOLOGY_TMP);
        } else {
            remove(SOC_TOPOLOGY_TMP);
        }
    }
}

static void soc_init_locked(void) {
    memset(&g, 0, sizeof g);
    read_cpuinfo_basics();
    // Model: prefer /proc/device-tree/model (readable on many devices), then env, then cpuinfo Hardware.
    read_text("/proc/device-tree/model", g.model, sizeof g.model);
    if (!g.model[0]) read_text("/sys/firmware/devicetree/base/model", g.model, sizeof g.model);
    const char *m = getenv("BOTWRECOMP_SOC_MODEL");
    if (!g.model[0] && m && *m) snprintf(g.model, sizeof g.model, "%s", m);
    read_sysfs_topology();
    if (!g.model[0]) snprintf(g.model, sizeof g.model, "%s", g.hardware[0] ? g.hardware : "unknown");
    read_profile();

    log_line("[soc] model=%s hardware=%s logical=%d online=%d clusters=%d smt=%d profile=%s supported=%d\n",
             g.model, g.hardware[0] ? g.hardware : "unknown", g.ncpu, g.online_count, g.nclusters,
             (g.sibling_groups > 0 && g.sibling_groups < g.online_count) ? 1 : 0,
             g.profile, g.topology_ok ? 1 : 0);
    for (int k = 0; k < g.nclusters; k++) {
        char ranges[256];
        format_cpu_ranges(&g.cl[k], ranges, sizeof ranges);
        log_line("[soc] cluster%d %-6s cpus=%s max=%dMHz n=%d\n", k, g.cl[k].name, ranges,
                 g.cl[k].max_khz / 1000, g.cl[k].n);
    }
    if (!g.topology_ok && strcmp(g.profile, "off") != 0)
        log_line("[soc] affinity profile=%s requested but topology has %d cluster(s); keeping default scheduling\n",
                 g.profile, g.nclusters);
    write_topology_file();
    log_line("[soc] wrote %s\n", SOC_TOPOLOGY_PATH);
}

void ohos_soc_ensure_init(void) {
    if (__atomic_load_n(&g_inited, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_init_mu);
    if (!g_inited) {
        soc_init_locked();
        __atomic_store_n(&g_inited, true, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_init_mu);
}

// ---- QoS via dlopen("libqos.so") so the runtime does not gain a hard link dependency on newer system libs.
typedef int (*OhosQosSetFn)(int level);
static OhosQosSetFn g_qos_set;
static bool g_qos_tried;

static void qos_set_interactive(const char *role) {
    if (!g_qos_tried) {
        g_qos_tried = true;
        void *lib = dlopen("libqos.so", RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            g_qos_set = (OhosQosSetFn)dlsym(lib, "OH_QoS_SetThreadQoS");
            if (!g_qos_set) log_line("[soc] libqos.so loaded but OH_QoS_SetThreadQoS missing\n");
        } else {
            log_line("[soc] libqos.so unavailable (%s); QoS profile degrades to affinity-only\n", dlerror());
        }
    }
    if (!g_qos_set) return;
    int r = g_qos_set(5);  // QOS_USER_INTERACTIVE = 5 (qos/qos.h)
    static bool logged;
    if (!logged) {
        logged = true;
        log_line("[soc] qos interactive (%s): %s\n", role, r == 0 ? "ok" : "failed");
    }
    if (r == 0) mark_affinity_effective();
}

static void apply_mask(const char *role, const cpu_set_t *mask) {
    if (!g.topology_ok || CPU_COUNT(mask) == 0) {
        log_line("[soc] affinity %s: no valid mask (clusters=%d)\n", role, g.nclusters);
        return;
    }
    int r = sched_setaffinity(0, sizeof *mask, mask);
    char cpus[512];
    char tmp[32];
    size_t off = 0;
    cpus[0] = 0;
    for (int c = 0; c < SOC_MAX_CPUS && off + 8 < sizeof cpus; c++)
        if (CPU_ISSET(c, mask)) off += (size_t)snprintf(cpus + off, sizeof cpus - off, "%s%d", off ? "," : "", c);
    (void)tmp;
    log_line("[soc] affinity %s -> [%s] profile=%s: %s\n", role, cpus, g.profile,
             r == 0 ? "ok" : strerror(errno));
    if (r == 0) mark_affinity_effective();
}

void ohos_affinity_reset_current(void) {
    ohos_soc_ensure_init();
    if (g.online_count > 0) sched_setaffinity(0, sizeof g.online_set, &g.online_set);
    if (!g.topology_ok) return;
    if (strcmp(g.profile, "all_big") == 0) {
        cpu_set_t m;
        build_non_little(&m);
        apply_mask("all-thread", &m);
    }
}

void ohos_affinity_on_render_thread(void) {
    ohos_soc_ensure_init();
    if (!g.topology_ok || strcmp(g.profile, "off") == 0) return;
    cpu_set_t m;
    if (strcmp(g.profile, "render_prime") == 0) {
        build_cpu_mask(g.nclusters - 1, &m);
        apply_mask("render", &m);
    } else if (strcmp(g.profile, "critical_big") == 0) {
        build_non_little(&m);
        apply_mask("render", &m);
    } else if (strcmp(g.profile, "split") == 0 || strcmp(g.profile, "split_qos") == 0) {
        build_middle(&m);
        apply_mask("render", &m);
        if (strcmp(g.profile, "split_qos") == 0) qos_set_interactive("render");
    } else if (strcmp(g.profile, "all_big") == 0) {
        build_non_little(&m);
        apply_mask("render", &m);
    } else if (strcmp(g.profile, "little") == 0) {
        build_cpu_mask(0, &m);
        apply_mask("render", &m);
    } else if (strcmp(g.profile, "qos") == 0) {
        qos_set_interactive("render");
    }
}

void ohos_affinity_on_guest_thread(int is_main) {
    ohos_soc_ensure_init();
    if (!g.topology_ok || strcmp(g.profile, "off") == 0) return;
    cpu_set_t m;
    if (strcmp(g.profile, "all_big") == 0) {
        build_non_little(&m);
        apply_mask(is_main ? "guest-main" : "guest-thread", &m);
        return;
    }
    if (!is_main) return;  // only the guest main thread is a candidate in P1–P4/P6; P5 is handled above
    if (strcmp(g.profile, "critical_big") == 0) {
        build_non_little(&m);
        apply_mask("guest-main", &m);
    } else if (strcmp(g.profile, "split") == 0 || strcmp(g.profile, "split_qos") == 0) {
        build_cpu_mask(g.nclusters - 1, &m);
        apply_mask("guest-main", &m);
        if (strcmp(g.profile, "split_qos") == 0) qos_set_interactive("guest-main");
    } else if (strcmp(g.profile, "little") == 0) {
        build_cpu_mask(0, &m);
        apply_mask("guest-main", &m);
    } else if (strcmp(g.profile, "qos") == 0) {
        qos_set_interactive("guest-main");
    }
}

const char *ohos_soc_summary(void) {
    static char buf[512];
    ohos_soc_ensure_init();
    size_t off = 0;
    off += (size_t)snprintf(buf + off, sizeof buf - off, "model=%s logical=%d online=%d clusters=%d",
                            g.model[0] ? g.model : "unknown", g.ncpu, g.online_count, g.nclusters);
    for (int k = 0; k < g.nclusters && off + 64 < sizeof buf; k++) {
        char ranges[128];
        format_cpu_ranges(&g.cl[k], ranges, sizeof ranges);
        off += (size_t)snprintf(buf + off, sizeof buf - off, " %s=%s@%dMHz", g.cl[k].name, ranges,
                                g.cl[k].max_khz / 1000);
    }
    snprintf(buf + off, sizeof buf - off, " profile=%s effective=%d", g.profile, g.affinity_effective ? 1 : 0);
    return buf;
}

const char *ohos_affinity_profile(void) {
    ohos_soc_ensure_init();
    return g.profile;
}

bool ohos_affinity_effective(void) {
    ohos_soc_ensure_init();
    return g.affinity_effective;
}