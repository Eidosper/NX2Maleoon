// NX2Maleoon save mods: see save_mod.h.
#include "save_mod.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform.h"

#ifndef LOG
#define LOG(...) fprintf(stderr, __VA_ARGS__)
#endif

#define SM_PATH 2048
#define SM_MAX_SLOTS 64
#define SM_VISIBLE_AUTO 5  // the game's own normal-mode autosave folders (0,2,3,4,5)

typedef struct { int autosave; int slots; int interval; } SaveModCfg;

static SaveModCfg sm_cfg = {1, 5, 0};
static bool sm_cfg_logged;
static uint64_t sm_last_auto_ns;  // monotonic time of the last accepted autosave Commit (this process)

// ------------------------------------------------------------------ small helpers
static void sm_mkdir(const char *p) { mkdir(p, 0755); }
static void sm_mkdir_p(const char *p) {
    char d[SM_PATH];
    snprintf(d, sizeof d, "%s", p);
    for (char *q = d + 1; *q; q++)
        if (*q == '/') { *q = 0; sm_mkdir(d); *q = '/'; }
    sm_mkdir(d);
}
static void sm_mkdir_parent(const char *p) {
    char d[SM_PATH];
    snprintf(d, sizeof d, "%s", p);
    char *s = strrchr(d, '/');
    if (s && s != d) { *s = 0; sm_mkdir_p(d); }
}
static bool sm_is_dir(const char *p) { struct stat sb; return !stat(p, &sb) && S_ISDIR(sb.st_mode); }
static bool sm_exists(const char *p) { struct stat sb; return !stat(p, &sb); }
static void sm_rm_rf(const char *p) {
    DIR *d = opendir(p);
    if (!d) { unlink(p); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char c[SM_PATH];
        snprintf(c, sizeof c, "%s/%s", p, e->d_name);
        sm_rm_rf(c);
    }
    closedir(d);
    rmdir(p);
}
static bool sm_copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return false;
    sm_mkdir_parent(dst);
    int out = open(dst, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    bool ok = out >= 0;
    char buf[65536];
    ssize_t n;
    while (ok && (n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) ok = false;
    if (n < 0) ok = false;
    close(in);
    if (out >= 0) { if (ok && fsync(out)) ok = false; close(out); }
    if (!ok) unlink(dst);
    return ok;
}
// The folder holding save_0 (where autosave.conf and save_history/ live): "save/save_0" -> "save".
static void sm_save_dir(const char *save_root, char *out, size_t n) {
    snprintf(out, n, "%s", save_root ? save_root : "");
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') out[--len] = 0;
    char *s = strrchr(out, '/');
    if (s) *s = 0;
    else snprintf(out, n, ".");
}

// ------------------------------------------------------------------ config
static void sm_trim(char *s) {
    char *a = s;
    while (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n') a++;
    if (a != s) memmove(s, a, strlen(a) + 1);
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
}
static int sm_ci_equal(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        int x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == 0 && *b == 0;
}
static int sm_env_int(const char *name, int cur) {
    const char *v = getenv(name);
    if (!v || !*v) return cur;
    char *end = NULL;
    long x = strtol(v, &end, 10);
    if (end == v) return cur;
    return (int)x;
}
static void sm_load_cfg(const char *save_root, SaveModCfg *out) {
    SaveModCfg c = {1, SM_VISIBLE_AUTO, 0};
    char dir[SM_PATH], path[SM_PATH];
    sm_save_dir(save_root, dir, sizeof dir);
    // next to the save folder (files/autosave.conf, the runtime's data root), so a save-point restore of files/save keeps it
    if (!strcmp(dir, ".")) snprintf(path, sizeof path, "autosave.conf");
    else snprintf(path, sizeof path, "%s/../autosave.conf", dir);
    FILE *f = fopen(path, "rb");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char *hash = strpbrk(line, "#;");
            if (hash) *hash = 0;
            sm_trim(line);
            if (!*line) continue;
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            char *k = line, *v = eq + 1;
            sm_trim(k);
            sm_trim(v);
            if (sm_ci_equal(k, "autosave")) c.autosave = atoi(v) ? 1 : 0;
            else if (sm_ci_equal(k, "autosave_slots")) c.slots = atoi(v);
            else if (sm_ci_equal(k, "autosave_interval")) c.interval = atoi(v);
        }
        fclose(f);
    }
    c.autosave = sm_env_int("LARECOMP_AUTOSAVE", c.autosave) ? 1 : 0;
    c.slots = sm_env_int("LARECOMP_AUTOSAVE_SLOTS", c.slots);
    c.interval = sm_env_int("LARECOMP_AUTOSAVE_INTERVAL", c.interval);
    if (c.slots < SM_VISIBLE_AUTO) c.slots = SM_VISIBLE_AUTO;  // (the game always keeps its 5 visible autosaves)
    if (c.slots > SM_MAX_SLOTS) c.slots = SM_MAX_SLOTS;
    if (c.interval < 0) c.interval = 0;
    if (c.interval > 604800) c.interval = 604800;
    if (!sm_cfg_logged || c.autosave != sm_cfg.autosave || c.slots != sm_cfg.slots || c.interval != sm_cfg.interval) {
        sm_cfg_logged = true;
        sm_cfg = c;
        LOG("[save-mod] config: autosave=%d autosave_slots=%d autosave_interval=%ds (file %s, env LARECOMP_AUTOSAVE* overrides)\n",
            c.autosave, c.slots, c.interval, path);
    }
    *out = c;
}

// ------------------------------------------------------------------ caption.sav: IsSaveByAuto
static uint32_t sm_crc32(const char *s) {
    uint32_t c = 0xffffffffu;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        c ^= *p;
        for (int i = 0; i < 8; i++) c = (c >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(c & 1));
    }
    return ~c;
}
static uint32_t sm_le32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
// 1: the slot's caption.sav says IsSaveByAuto; 0: it says manual; -1: no caption / field not found.
static int sm_caption_is_auto(const char *save_root, int slot) {
    char path[SM_PATH];
    snprintf(path, sizeof path, "%s/%d/caption.sav", save_root, slot);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char buf[65536];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (n < 16 + 8) return -1;
    uint32_t key = sm_crc32("IsSaveByAuto");
    for (size_t off = 12; off + 8 <= n; off += 8) {
        if (sm_le32(buf + off) == key) return sm_le32(buf + off + 4) ? 1 : 0;
    }
    return -1;
}

// ------------------------------------------------------------------ autosave history (autosave_slots > 5)
static int sm_entry_seq(const char *name) {  // "auto-00012" -> 12; -1 if not ours
    if (strncmp(name, "auto-", 5)) return -1;
    const char *p = name + 5;
    if (!*p) return -1;
    long v = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        v = v * 10 + (*p - '0');
        if (v > 999999999L) return -1;
    }
    return (int)v;
}
// Copies the slot folder's files into <save_dir>/save_history/auto-NNNNN, then keeps only `keep` entries (oldest removed).
static void sm_archive(const char *save_root, int slot, int keep) {
    char dir[SM_PATH], hist[SM_PATH], src[SM_PATH];
    sm_save_dir(save_root, dir, sizeof dir);
    snprintf(hist, sizeof hist, "%s/save_history", dir);
    snprintf(src, sizeof src, "%s/%d", save_root, slot);
    if (!sm_is_dir(src)) return;
    if (keep <= 0) return;
    sm_mkdir_p(hist);

    int maxseq = 0;
    DIR *d = opendir(hist);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            int s = sm_entry_seq(e->d_name);
            if (s > maxseq) maxseq = s;
        }
        closedir(d);
    }
    char tmp[SM_PATH], dst[SM_PATH];
    snprintf(tmp, sizeof tmp, "%s/auto-%05d.tmp", hist, maxseq + 1);
    snprintf(dst, sizeof dst, "%s/auto-%05d", hist, maxseq + 1);
    sm_rm_rf(tmp);
    sm_mkdir(tmp);
    bool ok = true;
    DIR *sd = opendir(src);
    if (sd) {
        struct dirent *e;
        while ((e = readdir(sd))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char a[SM_PATH], b[SM_PATH];
            snprintf(a, sizeof a, "%s/%s", src, e->d_name);
            if (!sm_exists(a) || sm_is_dir(a)) continue;  // (slot folders hold files only)
            snprintf(b, sizeof b, "%s/%s", tmp, e->d_name);
            if (!sm_copy_file(a, b)) { ok = false; break; }
        }
        closedir(sd);
    } else {
        ok = false;
    }
    if (!ok || rename(tmp, dst)) {
        sm_rm_rf(tmp);
        LOG("[save-mod] history: couldn't archive slot %d -> %s (errno %d)\n", slot, dst, errno);
        return;
    }
    LOG("[save-mod] history: archived autosave slot %d -> %s\n", slot, dst);

    // prune: keep the newest `keep` auto-NNNNN folders
    int seqs[512], n = 0;
    char names[512][32];
    d = opendir(hist);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < 512) {
            int s = sm_entry_seq(e->d_name);
            if (s < 0) continue;
            seqs[n] = s;
            snprintf(names[n], sizeof names[n], "%s", e->d_name);
            n++;
        }
        closedir(d);
    }
    while (n > keep) {  // find the lowest sequence and remove it
        int lo = 0;
        for (int i = 1; i < n; i++) if (seqs[i] < seqs[lo]) lo = i;
        char old[SM_PATH];
        snprintf(old, sizeof old, "%s/%s", hist, names[lo]);
        sm_rm_rf(old);
        LOG("[save-mod] history: pruned %s (keeping %d)\n", names[lo], keep);
        seqs[lo] = seqs[n - 1];
        memcpy(names[lo], names[n - 1], sizeof names[lo]);
        n--;
    }
}

// ------------------------------------------------------------------ Commit hook
bool save_mod_commit(SaveJournal *sj, const char *save_root) {
    SaveModCfg cfg;
    sm_load_cfg(save_root, &cfg);

    int slot = sj_window_slot(sj);
    int is_auto = -1;
    if (slot >= 0) {
        is_auto = sm_caption_is_auto(save_root, slot);
        if (is_auto < 0) {  // (caption missing/unreadable: the layout all real normal-mode saves seen so far have)
            if (slot == 1) is_auto = 0;
            else if (slot <= 5) is_auto = 1;
        }
    }
    if (slot >= 0 && is_auto == 1) {
        uint64_t now = plat_now_ns();
        bool throttled = cfg.interval > 0 && sm_last_auto_ns && now > sm_last_auto_ns &&
                         (now - sm_last_auto_ns) < (uint64_t)cfg.interval * 1000000000ull;
        bool allow = cfg.autosave && !throttled;
        if (!allow) {
            bool ok = sj_rollback_slots(sj, 1u << slot);
            LOG("[save-mod] autosave slot %d discarded (%s): %s\n", slot,
                !cfg.autosave ? "autosave=0" : "autosave_interval",
                ok ? "rolled back to the last committed save" : "ROLLBACK FAILED");
            return ok;
        }
        bool ok = sj_commit(sj);
        if (ok) {
            sm_last_auto_ns = now;
            LOG("[save-mod] autosave slot %d committed\n", slot);
            // history keeps the newest `slots` accepted autosaves: the newest 5 of them duplicate the game's visible
            // autosave slots, the older slots-5 are the extra ones only the history has
            if (cfg.slots > SM_VISIBLE_AUTO) sm_archive(save_root, slot, cfg.slots);
        }
        return ok;
    }

    if (slot >= 0 && is_auto == 0)
        LOG("[save-mod] manual save slot %d committed (autosave policy not applied)\n", slot);
    return sj_commit(sj);
}