// movie:: (nnMedia) implemented with FFmpeg: an Android MediaExtractor/MediaCodec-style API.
// The game owns the objects (vtable at +0); we keep host state at +8.
//
// Extractor slots: 2 SetDataSource(const char* path), 4 GetTrackCount(int*), 5 GetTrackConfiguration(int, MediaData*),
//   6 SelectTrack(int), 9 GetSampleTrackIndex(size_t*), 10 Read(Buffer*), 11 Advance(), 12 GetSampleTime(int64*),
//   15 SetDataSource(DataSource*, const char* path) (2019 SDK only: BOTW's 2017 one ends at 13; the slots it has are
//   the same, read from both SDKs' vtables).
// Decoder slots: 2 Configure(MediaData*), 3 RegisterClientEvents(EventType*[4]), 4 GetOutputFormat(MediaData*),
//   6 Start, 9 AcquireInputBufferIndex(int*, int*), 10 GetInputBuffer(int, Buffer*),
//   11 SendInputBufferForDecode(int, int off, int size, int64 time, uint32 flags),
//   12 AcquireOutputBufferIndex(int*, int64*, uint32*, int*), 13 GetOutputBuffer(int, Buffer*),
//   15 ReleaseOutputBufferIndex(int), 18 GetOutputBufferFormat(int, MediaData*).
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "../hle.h"
#include "../settings.h"
#include "movie_ohdec.h"
#include "movie_webm.h"

#define MOVIE_EOS 4u

// ------------------------------------------------------------------ MediaData (8-byte handle)
typedef struct { char *key; char *sval; int64_t ival; bool is_str; } MdEntry;
typedef struct { MdEntry e[32]; int n; void *codecpar; } MediaData;

static MediaData *md(uint64_t guest) {
    MediaData **p = (MediaData **)(uintptr_t)guest;
    if (!*p) *p = calloc(1, sizeof(MediaData));
    return *p;
}
static void md_clear(MediaData *m) {
    for (int i = 0; i < m->n; i++) { free(m->e[i].key); free(m->e[i].sval); }
    m->n = 0;
    m->codecpar = NULL;
}
static MdEntry *md_slot(MediaData *m, const char *k) {
    for (int i = 0; i < m->n; i++) if (!strcmp(m->e[i].key, k)) return &m->e[i];
    if (m->n == 32) return NULL;
    MdEntry *e = &m->e[m->n++];
    memset(e, 0, sizeof *e);
    e->key = strdup(k);
    return e;
}
static void md_set_int(MediaData *m, const char *k, int64_t v) { MdEntry *e = md_slot(m, k); if (e) { e->ival = v; e->is_str = false; } }
static void md_set_str(MediaData *m, const char *k, const char *v) {
    MdEntry *e = md_slot(m, k);
    if (e) { free(e->sval); e->sval = strdup(v); e->is_str = true; }
}

HLE_FUNC("_ZN5movie9MediaDataC1Ev", md_ctor) { *(uint64_t *)(uintptr_t)c->x[0] = (uint64_t)(uintptr_t)calloc(1, sizeof(MediaData)); }
HLE_FUNC("_ZN5movie9MediaDataC1ERKS0_", md_copy) {
    MediaData *src = md(c->x[1]), *dst = calloc(1, sizeof(MediaData));
    for (int i = 0; i < src->n; i++) {
        dst->e[i].key = strdup(src->e[i].key);
        dst->e[i].sval = src->e[i].sval ? strdup(src->e[i].sval) : NULL;
        dst->e[i].ival = src->e[i].ival;
        dst->e[i].is_str = src->e[i].is_str;
    }
    dst->n = src->n;
    dst->codecpar = src->codecpar;
    *(uint64_t *)(uintptr_t)c->x[0] = (uint64_t)(uintptr_t)dst;
}
HLE_FUNC("_ZN5movie9MediaDataD1Ev", md_dtor) {
    MediaData *m = *(MediaData **)(uintptr_t)c->x[0];
    if (m) { md_clear(m); free(m); }
    *(uint64_t *)(uintptr_t)c->x[0] = 0;
}
HLE_FUNC("_ZN5movie9MediaData5ClearEv", md_clear_hle) { md_clear(md(c->x[0])); }
HLE_FUNC("_ZNK5movie9MediaData9FindInt32EPKcPi", md_find_int32) {
    MediaData *m = md(c->x[0]);
    const char *k = (const char *)(uintptr_t)c->x[1];
    for (int i = 0; i < m->n; i++)
        if (!m->e[i].is_str && !strcmp(m->e[i].key, k)) { *(int32_t *)(uintptr_t)c->x[2] = (int32_t)m->e[i].ival; c->x[0] = 1; return; }
    c->x[0] = 0;
}
HLE_FUNC("_ZNK5movie9MediaData10FindStringEPKcPS2_", md_find_string) {
    MediaData *m = md(c->x[0]);
    const char *k = (const char *)(uintptr_t)c->x[1];
    for (int i = 0; i < m->n; i++)
        if (m->e[i].is_str && !strcmp(m->e[i].key, k)) { *(uint64_t *)(uintptr_t)c->x[2] = (uint64_t)(uintptr_t)m->e[i].sval; c->x[0] = 1; return; }
    c->x[0] = 0;
}
// FindRect(key, left, top, right, bottom) (BOTW's 2017 SDK; Android's MediaFormat "crop"): the whole picture, from
// the format's width / height, when there is one
HLE_FUNC("_ZNK5movie9MediaData8FindRectEPKcPiS3_S3_S3_", md_find_rect) {
    MediaData *m = md(c->x[0]);
    int64_t w = -1, h = -1;
    for (int i = 0; i < m->n; i++) {
        if (m->e[i].is_str) continue;
        if (!strcmp(m->e[i].key, "width")) w = m->e[i].ival;
        if (!strcmp(m->e[i].key, "height")) h = m->e[i].ival;
    }
    if (w <= 0 || h <= 0) { c->x[0] = 0; return; }
    *(int32_t *)(uintptr_t)c->x[2] = 0, *(int32_t *)(uintptr_t)c->x[3] = 0;
    *(int32_t *)(uintptr_t)c->x[4] = (int32_t)w - 1, *(int32_t *)(uintptr_t)c->x[5] = (int32_t)h - 1;
    c->x[0] = 1;
}

// ------------------------------------------------------------------ Buffer (8-byte handle in the 2017 SDK, 0x40 in 2019's)
typedef struct {
    uint64_t base, capacity;
    int32_t offset, size;
    int64_t i64;
    uint32_t u32;
    int32_t i32;
} MBuffer;

static MBuffer *mbuf(uint64_t guest) {
    MBuffer **p = (MBuffer **)(uintptr_t)guest;
    if (!*p) *p = calloc(1, sizeof(MBuffer));
    return *p;
}
#define BUF(x) mbuf(x)

HLE_FUNC("_ZN5movie6BufferC1Ev", buf_ctor) { *(MBuffer **)(uintptr_t)c->x[0] = calloc(1, sizeof(MBuffer)); }
HLE_FUNC("_ZN5movie6BufferC2Ev", buf_ctor_c2) { buf_ctor(c); }
HLE_FUNC("_ZN5movie6BufferC1EPvm", buf_ctor_ext) {
    MBuffer *b = calloc(1, sizeof(MBuffer));
    b->base = c->x[1];
    b->capacity = c->x[2];
    b->size = (int32_t)c->x[2];
    *(MBuffer **)(uintptr_t)c->x[0] = b;
}
HLE_FUNC("_ZN5movie6BufferC2EPvm", buf_ctor_ext_c2) { buf_ctor_ext(c); }
HLE_FUNC("_ZN5movie6BufferC1Em", buf_ctor_alloc) {
    MBuffer *b = calloc(1, sizeof(MBuffer));
    b->base = (uint64_t)(uintptr_t)calloc(1, c->x[1] + 64);
    b->capacity = c->x[1];
    b->size = (int32_t)c->x[1];
    *(MBuffer **)(uintptr_t)c->x[0] = b;
}
HLE_FUNC("_ZN5movie6BufferC2Em", buf_ctor_alloc_c2) { buf_ctor_alloc(c); }
HLE_FUNC("_ZN5movie6BufferC1ERKS0_", buf_copy) {
    MBuffer *b = calloc(1, sizeof(MBuffer));
    *b = *BUF(c->x[1]);
    *(MBuffer **)(uintptr_t)c->x[0] = b;
}
HLE_FUNC("_ZN5movie6BufferC2ERKS0_", buf_copy_c2) { buf_copy(c); }
HLE_FUNC("_ZN5movie6BufferaSERKS0_", buf_assign) { *BUF(c->x[0]) = *BUF(c->x[1]); }
HLE_FUNC("_ZN5movie6BufferD1Ev", buf_dtor) {
    free(*(MBuffer **)(uintptr_t)c->x[0]);
    *(uint64_t *)(uintptr_t)c->x[0] = 0;
}
HLE_FUNC("_ZN5movie6BufferD2Ev", buf_dtor_d2) { buf_dtor(c); }
HLE_FUNC("_ZNK5movie6Buffer4BaseEv", buf_base) { c->x[0] = BUF(c->x[0])->base; }
HLE_FUNC("_ZNK5movie6Buffer4DataEv", buf_data) { MBuffer *b = BUF(c->x[0]); c->x[0] = b->base + (uint64_t)(b->offset > 0 ? b->offset : 0); }
HLE_FUNC("_ZNK5movie6Buffer4SizeEv", buf_size) { c->x[0] = (uint32_t)BUF(c->x[0])->size; }
HLE_FUNC("_ZNK5movie6Buffer6OffsetEv", buf_offset) { c->x[0] = (uint32_t)BUF(c->x[0])->offset; }
HLE_FUNC("_ZNK5movie6Buffer8CapacityEv", buf_capacity) { c->x[0] = BUF(c->x[0])->capacity; }
// (BOTW's 2017 SDK: the same, not const)
HLE_FUNC("_ZN5movie6Buffer4BaseEv", buf_base_old) { buf_base(c); }
HLE_FUNC("_ZN5movie6Buffer4DataEv", buf_data_old) { buf_data(c); }
HLE_FUNC("_ZN5movie6Buffer4SizeEv", buf_size_old) { buf_size(c); }
HLE_FUNC("_ZN5movie6Buffer6OffsetEv", buf_offset_old) { buf_offset(c); }
HLE_FUNC("_ZN5movie6Buffer8CapacityEv", buf_capacity_old) { buf_capacity(c); }
HLE_FUNC("_ZN5movie6Buffer11SetCapacityEm", buf_set_cap) { BUF(c->x[0])->capacity = c->x[1]; }
HLE_FUNC("_ZN5movie6Buffer8SetRangeEii", buf_set_range) { BUF(c->x[0])->offset = (int32_t)c->x[1]; BUF(c->x[0])->size = (int32_t)c->x[2]; }
HLE_FUNC("_ZN5movie6Buffer18SetDataAndCapacityEPvm", buf_set_data) {
    MBuffer *b = BUF(c->x[0]);
    b->base = c->x[1];
    b->capacity = c->x[2];
}
HLE_FUNC("_ZN5movie6Buffer12SetInt64DataEl", buf_set_i64) { BUF(c->x[0])->i64 = (int64_t)c->x[1]; }
HLE_FUNC("_ZNK5movie6Buffer12GetInt64DataEv", buf_get_i64) { c->x[0] = (uint64_t)BUF(c->x[0])->i64; }
HLE_FUNC("_ZN5movie6Buffer12GetInt64DataEv", buf_get_i64_old) { buf_get_i64(c); }
HLE_FUNC("_ZN5movie6Buffer13SetUint32DataEj", buf_set_u32) { BUF(c->x[0])->u32 = (uint32_t)c->x[1]; }
HLE_FUNC("_ZNK5movie6Buffer13GetUint32DataEv", buf_get_u32) { c->x[0] = BUF(c->x[0])->u32; }
HLE_FUNC("_ZN5movie6Buffer13GetUint32DataEv", buf_get_u32_old) { buf_get_u32(c); }
HLE_FUNC("_ZN5movie6Buffer12SetInt32DataEi", buf_set_i32) { BUF(c->x[0])->i32 = (int32_t)c->x[1]; }
HLE_FUNC("_ZNK5movie6Buffer12GetInt32DataEv", buf_get_i32) { c->x[0] = (uint32_t)BUF(c->x[0])->i32; }
HLE_FUNC("_ZN5movie6Buffer12GetInt32DataEv", buf_get_i32_old) { buf_get_i32(c); }

HLE_FUNC("_ZN5movie12SetAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", movie_set_allocator) { (void)c; }
HLE_FUNC("_ZN5movie17SetThreadPriorityEi", movie_set_thread_priority) { (void)c; }
HLE_FUNC("_ZN5movie17GetThreadPriorityEv", movie_get_thread_priority) { c->x[0] = 16; }

// ------------------------------------------------------------------ helpers
static uint64_t make_vtable(HostFn *fns, int n, const char *prefix) {
    uint64_t *t = hle_alloc(64 * 8);
    char name[96];
    for (int i = 0; i < 64; i++) {
        snprintf(name, sizeof name, "<%s slot %d>", prefix, i);
        t[i] = hle_register(name, i < n ? fns[i] : NULL);
    }
    return (uint64_t)(uintptr_t)t;
}

// The game reads the audio and video tracks from different threads; FFmpeg's demuxer is not thread-safe.
static pthread_mutex_t ex_lock = PTHREAD_MUTEX_INITIALIZER;

static void *self_state(Cpu *c) { return (void *)(uintptr_t)((uint64_t *)(uintptr_t)c->x[0])[1]; }

static void signal_guest_event(Cpu *c, uint64_t event) {
    if (!event) return;
    uint64_t saved[8];
    memcpy(saved, c->x, sizeof saved);
    c->x[0] = event;
    guest_call(c, guest_sym("_ZN2nn2os11SignalEventEPNS0_9EventTypeE"));
    memcpy(c->x, saved, sizeof saved);
}

static void ok(Cpu *c) { c->x[0] = 0; }

// ------------------------------------------------------------------ Extractor
typedef struct {
    Webm *w;
    uint8_t *mem;  // the movie bytes read through the RomFS index (no loose extracted/romfs/Movie on OHOS legacy data)
    WebmPacket pkt;
    bool selected;
    bool have_pkt, eof;
    bool skippable;  // the launch opening (forced on the first launch, no save yet): A / B / + ends it
} Extractor;

#include "movie_blank.inc"

static double now_mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void ex_close(Extractor *e) {
    if (e->w) webm_close(e->w);
    e->w = NULL;
    free(e->mem);  // Webm only borrows a memory source (webm_open_memory)
    e->mem = NULL;
    e->have_pkt = false;
    e->eof = false;
}

// The built-in black movie (movie_blank.inc), read from memory: for a dump without its Movie folder, where the game
// crashed on the failed open (#470).
static bool ex_open_blank(Extractor *e) {
    ex_close(e);
    e->w = webm_open_memory(k_blank_webm, sizeof k_blank_webm);
    return e->w != NULL;
}

static bool g_skip_held;           // ex_fill: A / B held at the last look
static double g_skip_pressed_at;    // when they were pressed (0 = not yet)

static void ex_fill(Extractor *e) {
    if (!e->w) return;
    if (e->skippable && !e->eof) {
        // the game skips the opening with Plus (once a save exists); A and B do too (we press Plus for it)
        extern uint64_t input_buttons_now(void);
        extern volatile int g_inject_plus;
        bool held = g_skip_held;
        double pressed_at = g_skip_pressed_at;
        uint64_t b = input_buttons_now();
        bool now = (b & ((1u << 0) | (1u << 1) | (1u << 10))) != 0;  // A / B / Plus
        if (now && !held) {
            LOG("[movie] opening: A/B/+ -> Plus (skip)\n");
            if (b & 3) g_inject_plus = 1;
            if (!pressed_at) pressed_at = now_mono();
        }
        held = now;
        // With no save file yet the game ignores Plus (first viewing can't be skipped): if the movie still plays
        // half a second after the press, jump to its last half second so it ends the normal way (ending the
        // stream outright makes the game restart it).
        int64_t dur = webm_duration_us(e->w);
        if (pressed_at && now_mono() - pressed_at > 0.5 && dur > 1000000) {
            pressed_at = 0;
            int64_t to = dur - 500000;
            if (webm_seek(e->w, to) > 0) {
                e->have_pkt = false;
                LOG("[movie] opening: still playing -> seek to the end\n");
            }
            e->skippable = false;  // (done: later presses on the title / file select are the menus' own)
        }
        g_skip_held = held, g_skip_pressed_at = pressed_at;
    }
    while (!e->have_pkt && !e->eof) {
        int r = webm_next(e->w, &e->pkt);
        if (r == 1) {
            if (e->selected) e->have_pkt = true;
            continue;
        }
        if (r < 0) LOG("[movie] webm parse error\n");
        e->eof = true;
    }
}

static void ex_set_data_source(Cpu *c) {
    Extractor *e = self_state(c);
    const char *path = (const char *)(uintptr_t)c->x[2];
    // "content://Movie/Demo101_0.webm" -> extracted/romfs/Movie/Demo101_0.webm (any "<mount>:/" or "<mount>://")
    const char *rel = path && strstr(path, ":/") ? strstr(path, ":/") + 2 : path;
    while (rel && *rel == '/') rel++;
    char host[1024];
    snprintf(host, sizeof host, "%s/%s", g_romfs_dir, rel ? rel : "");
    {   // the DLC's ("aoc:/Movie/..."): loose beside its data image (services/fs.c fs_aoc_image: <dir>/aoc.bin -> <dir>/romfs)
        extern const char *fs_aoc_image(void);
        const char *aoc = path && !strncmp(path, "aoc:", 4) ? fs_aoc_image() : NULL;
        const char *slash = aoc ? strrchr(aoc, '/') : NULL;
        if (slash) snprintf(host, sizeof host, "%.*s/romfs/%s", (int)(slash - aoc), aoc, rel ? rel : "");
    }
    LOG("[movie] open %s -> %s\n", path ? path : "(null)", host);
    if (getenv("LARECOMP_MOVIE_MISSING") && strstr(host, getenv("LARECOMP_MOVIE_MISSING")) && strrchr(host, '/'))
        snprintf(strrchr(host, '/') + 1, 16, "missing.webm");  // (test: a movie the dump lacks)
    else if (access(host, R_OK) != 0) {  // (a player's own romfs/ used in place: its names' case may differ)
        char *slash = strrchr(host, '/');
        DIR *dir = NULL;
        if (slash) { *slash = 0; dir = opendir(host); *slash = '/'; }
        for (struct dirent *de; dir && (de = readdir(dir));)
            if (!strcasecmp(de->d_name, slash + 1)) {
                snprintf(slash + 1, sizeof host - (size_t)(slash + 1 - host), "%s", de->d_name);
                LOG("[movie] found as %s\n", host);
                break;
            }
        if (dir) closedir(dir);
    }
    ex_close(e);  // (a source set again)
    bool stand_in = false;
    e->w = webm_open_file(host);
    if (!e->w && rel && *rel) {
        // OHOS data reuse: the legacy TOTKRFS1 image has no loose extracted/romfs/Movie — read the movie through
        // the runtime's RomFS index (fs_romfs_read works for the legacy image synthesized in memory).
        extern uint8_t *fs_romfs_read(const char *path, size_t *size);
        size_t msize = 0;
        uint8_t *buf = fs_romfs_read(rel, &msize);
        if (buf) {
            e->w = webm_open_memory(buf, msize);
            if (e->w) {
                e->mem = buf;
                LOG("[movie] %s read through the RomFS index: %zu bytes\n", rel, msize);
            } else {
                free(buf);
            }
        }
    }
    if (!e->w) {
        // A movie that isn't there crashed the game (#113): use another movie beside it from its last moments, or the
        // built-in black movie (a dump without its Movie folder, #470).
        char *slash = strrchr(host, '/');
        DIR *dir = NULL;
        if (slash && !getenv("LARECOMP_MOVIE_NONE")) { *slash = 0; dir = opendir(host); *slash = '/'; }  // (test: none beside it)
        for (struct dirent *de; dir && (de = readdir(dir));) {
            size_t n = strlen(de->d_name);
            if (n < 5 || strcasecmp(de->d_name + n - 5, ".webm")) continue;
            char other[1024];
            snprintf(other, sizeof other, "%.*s/%s", (int)(slash - host), host, de->d_name);
            if (strcmp(other, host) == 0) continue;
            e->w = webm_open_file(other);
            if (e->w) {
                LOG("[movie] cannot open %s: %s in its place, from its end\n", host, de->d_name);
                stand_in = true;
                break;
            }
        }
        if (dir) closedir(dir);
        if (!stand_in) {  // (no movie beside it either - a dump without its Movie folder, #470: a black one, built in)
            if (!ex_open_blank(e)) {
                LOG("[movie] cannot open %s, nor any movie beside it, nor the black one\n", host);
                c->x[0] = 1;
                return;
            }
            LOG("[movie] cannot open %s, nor any movie beside it: a black one in its place\n", host);
        }
    }
    e->selected = false;
    e->have_pkt = false;
    e->eof = false;
    // the opening at launch can always be skipped (with no save yet the game forces it)
    e->skippable = rel && strstr(rel, "movie/opening.webm");
    if (e->skippable) g_skip_pressed_at = 0;  // (a press that ended the title's attract replay isn't for this one)
    if (stand_in && webm_duration_us(e->w) > 500000) {
        int64_t to = webm_duration_us(e->w) - 300000;
        if (to >= 0) webm_seek(e->w, to);
    }
    LOG("[movie] webm: %dx%d %d fps, %.2f s, video track %d\n", webm_width(e->w), webm_height(e->w),
        webm_fps(e->w), (double)webm_duration_us(e->w) / 1e6, webm_has_video(e->w));
    c->x[0] = 0;
}

// slot 2, SetDataSource(const char* path): the path in x1 (slot 15's is in x2)
static void ex_set_data_source_path(Cpu *c) {
    c->x[2] = c->x[1];
    ex_set_data_source(c);
}

static void ex_get_track_count(Cpu *c) {
    Extractor *e = self_state(c);
    *(int32_t *)(uintptr_t)c->x[1] = (e->w && webm_has_video(e->w)) ? 1 : 0;
    c->x[0] = 0;
}

static void ex_get_track_config(Cpu *c) {
    Extractor *e = self_state(c);
    int i = (int)c->x[1];
    MediaData *m = md(c->x[2]);
    md_clear(m);
    if (!e->w || i != 0 || !webm_has_video(e->w)) { c->x[0] = 1; return; }
    md_set_str(m, "mime", "video/x-vnd.on2.vp9");
    md_set_int(m, "width", webm_width(e->w));
    md_set_int(m, "height", webm_height(e->w));
    md_set_int(m, "frame-rate", webm_fps(e->w));
    int64_t dur = webm_duration_us(e->w);
    if (dur > 0) md_set_int(m, "durationUs", dur);
    c->x[0] = 0;
}

static void ex_select_track(Cpu *c) {
    Extractor *e = self_state(c);
    int i = (int)c->x[1];
    if (e->w && i == 0) e->selected = true;
    c->x[0] = 0;
}

static void ex_get_sample_track(Cpu *c) {
    Extractor *e = self_state(c);
    ex_fill(e);
    if (!e->have_pkt) { c->x[0] = 1; return; }
    *(uint64_t *)(uintptr_t)c->x[1] = 0;
    c->x[0] = 0;
}

static void ex_read(Cpu *c) {
    Extractor *e = self_state(c);
    MBuffer *b = BUF(c->x[1]);
    ex_fill(e);
    if (!e->have_pkt) { c->x[0] = 1; return; }
    uint32_t n = (uint32_t)e->pkt.size;
    if (n > b->capacity) { LOG("[movie] packet %u > buffer %llu\n", n, b->capacity); n = (uint32_t)b->capacity; }
    memcpy((void *)(uintptr_t)b->base, e->pkt.data, n);
    b->offset = 0;
    b->size = (int32_t)n;
    c->x[0] = 0;
}

static void ex_advance(Cpu *c) {
    Extractor *e = self_state(c);
    e->have_pkt = false;
    c->x[0] = 0;
}

static void ex_get_sample_time(Cpu *c) {
    Extractor *e = self_state(c);
    ex_fill(e);
    if (!e->have_pkt) { c->x[0] = 1; return; }
    *(int64_t *)(uintptr_t)c->x[1] = e->pkt.pts_us;
    c->x[0] = 0;
}

// slot 8: SeekTo(int64 timeUs)
static void ex_seek(Cpu *c) {
    Extractor *e = self_state(c);
    if (!e->w) { c->x[0] = 1; return; }
    e->have_pkt = false;
    e->eof = false;
    webm_seek(e->w, (int64_t)c->x[1]);
    c->x[0] = 0;
}

// slot 14: GetCachedDuration(out1, int64* durationUs) -- local files are fully cached
static void ex_cached_duration(Cpu *c) {
    Extractor *e = self_state(c);
    int64_t dur = e->w && webm_duration_us(e->w) > 0 ? webm_duration_us(e->w) : INT64_MAX / 4;
    if (c->x[1]) *(int64_t *)(uintptr_t)c->x[1] = 1;
    if (c->x[2]) *(int64_t *)(uintptr_t)c->x[2] = dur;
    c->x[0] = 0;
}

// Movie objects of this boot (host side; a reboot mid-movie closes them): vtables live in the HLE heap.
static uint64_t g_ex_vt, g_dec_vt;
#define MAX_MOVIE_OBJS 32
static void *g_movie_objs[2][MAX_MOVIE_OBJS];  // [0] Extractor, [1] Decoder
static pthread_mutex_t g_movie_lock = PTHREAD_MUTEX_INITIALIZER;
static void movie_track(int kind, void *p, bool add) {
    pthread_mutex_lock(&g_movie_lock);
    for (int i = 0; i < MAX_MOVIE_OBJS; i++)
        if (g_movie_objs[kind][i] == (add ? NULL : p)) { g_movie_objs[kind][i] = add ? p : NULL; break; }
    pthread_mutex_unlock(&g_movie_lock);
}

static void ex_dtor(Cpu *c) {
    Extractor *e = self_state(c);
    if (e) ex_close(e);
    if (e) movie_track(0, e, false);
    c->x[0] = 0;
}

static void movie_log_slot(Cpu *c) {
    static int n;
    if (n++ < 20) LOG("[movie] unimplemented virtual (lr=%llx)\n", c->x[30]);
    c->x[0] = 0;
}

#define EX_LOCKED(fn) \
    static void fn##_l(Cpu *c) { pthread_mutex_lock(&ex_lock); fn(c); pthread_mutex_unlock(&ex_lock); }
EX_LOCKED(ex_dtor)
EX_LOCKED(ex_get_track_count)
EX_LOCKED(ex_get_track_config)
EX_LOCKED(ex_select_track)
EX_LOCKED(ex_seek)
EX_LOCKED(ex_get_sample_track)
EX_LOCKED(ex_read)
EX_LOCKED(ex_advance)
EX_LOCKED(ex_get_sample_time)
EX_LOCKED(ex_cached_duration)
EX_LOCKED(ex_set_data_source)
EX_LOCKED(ex_set_data_source_path)

HLE_FUNC("_ZN5movie9ExtractorC1ENS_13ContainerTypeE", movie_extractor_ctor) {
    uint64_t vt = g_ex_vt;
    if (!vt) {
        HostFn f[16] = {ex_dtor_l, ex_dtor_l, ex_set_data_source_path_l, movie_log_slot, ex_get_track_count_l,
                        ex_get_track_config_l, ex_select_track_l, movie_log_slot, ex_seek_l, ex_get_sample_track_l,
                        ex_read_l, ex_advance_l, ex_get_sample_time_l, movie_log_slot, ex_cached_duration_l,
                        ex_set_data_source_l};
        vt = g_ex_vt = make_vtable(f, 16, "Extractor");
    }
    uint64_t *self = (uint64_t *)(uintptr_t)c->x[0];
    self[0] = vt;
    Extractor *e = calloc(1, sizeof(Extractor));
    self[1] = (uint64_t)(uintptr_t)e;
    movie_track(0, e, true);
}

// ------------------------------------------------------------------ Decoder
#define NIN 4
#define NOUT 6
#define NPENDING 16

typedef struct {
    int idx;
    int64_t time;
    uint32_t flags;
} OutReady;

typedef struct {
    MovieDec *dec;
    bool video;
    uint64_t events[4];  // input available, output available, format changed, error
    uint8_t *in_mem[NIN];
    uint32_t in_cap;
    bool in_busy[NIN];
    uint8_t *out_mem[NOUT];
    uint32_t out_cap, out_size[NOUT];
    bool out_busy[NOUT];
    OutReady ready[NOUT];
    int nready;
    int width, height, stride, sample_rate, channels;
    uint8_t *rgba;
    uint8_t *pending[NPENDING];
    int64_t pending_time[NPENDING];
    int npending;
    bool eos_pending;
    int64_t eos_time;
    bool stopped;  // Stop / destroyed: no more events (see dec_stop)
    bool playing;  // a started video decoder, counted in g_movie_playing
    uint32_t seen;  // the milestones logged (milestone)
    pthread_mutex_t lock;
} Decoder;

// Each decoder's first start, input, decoded frame, output... logged once, always: a movie that freezes the game
// shows in a user's log how far it got.
enum { MS_START = 1, MS_ACQ_IN = 2, MS_SEND = 4, MS_FRAME = 8, MS_ACQ_OUT = 16, MS_GET_OUT = 32, MS_REL_OUT = 64,
       MS_EOS = 128, MS_SEND_ERR = 256 };
static bool milestone(Decoder *d, uint32_t bit) {
    if (__atomic_fetch_or(&d->seen, bit, __ATOMIC_RELAXED) & bit) return false;
    return true;
}
#define MILESTONE(d, bit, ...) \
    do { if (milestone(d, bit)) LOG("[movie] %s decoder: " __VA_ARGS__); } while (0)

// Input / output buffers live in the HLE heap, which only a reboot frees: buffers of destroyed decoders are kept
// for the next movie (the title's attract loop replays the opening, ~37 MB of buffers per showing).
static struct { uint8_t *mem; uint32_t size; } g_buf_pool[64];
static int g_nbuf_pool;
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *buf_get(uint32_t size) {
    pthread_mutex_lock(&g_pool_lock);
    for (int i = 0; i < g_nbuf_pool; i++)
        if (g_buf_pool[i].size == size) {
            uint8_t *m = g_buf_pool[i].mem;
            g_buf_pool[i] = g_buf_pool[--g_nbuf_pool];
            pthread_mutex_unlock(&g_pool_lock);
            return m;
        }
    pthread_mutex_unlock(&g_pool_lock);
    return hle_alloc(size);
}
static void buf_put(uint8_t *m, uint32_t size) {
    if (!m) return;
    pthread_mutex_lock(&g_pool_lock);
    if (g_nbuf_pool < 64) g_buf_pool[g_nbuf_pool++].mem = m, g_buf_pool[g_nbuf_pool - 1].size = size;
    pthread_mutex_unlock(&g_pool_lock);
}

// Signal one of the game's decoder events unless the decoder was stopped. Under the lock so a Stop on another
// thread can't slip between the check and the signal.
static void dec_signal(Cpu *c, Decoder *d, int i) {
    pthread_mutex_lock(&d->lock);
    if (!d->stopped) signal_guest_event(c, d->events[i]);
    pthread_mutex_unlock(&d->lock);
}

typedef struct NvnTexture NvnTexture;
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride);

// The launcher page writes botwrecomp_launcher.ini in the data root (its filesDir): default is hardware decode.
static bool movie_hwdec_enabled(void) {
    const char *force = getenv("LARECOMP_MOVIE_DECODER");
    if (force && *force) return strcasecmp(force, "hardware") == 0 || strcasecmp(force, "hw") == 0;
    const char *env = getenv("BOTWRECOMP_HARDWARE_DECODER");
    if (env && *env) return atoi(env) != 0;
    FILE *f = fopen("botwrecomp_launcher.ini", "r");
    if (!f) return true;
    bool val = true;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n' || !*p) continue;
        if (strncmp(p, "hardware_decoder", 16) == 0) {
            char *eq = strchr(p, '=');
            if (eq) val = atoi(eq + 1) != 0;
        }
    }
    fclose(f);
    return val;
}

static int64_t md_get_int(MediaData *m, const char *key, int64_t def) {
    if (!m) return def;
    for (int i = 0; i < m->n; i++)
        if (!m->e[i].is_str && strcmp(m->e[i].key, key) == 0) return m->e[i].ival;
    return def;
}

static const char *md_get_str(MediaData *m, const char *key) {
    if (!m) return NULL;
    for (int i = 0; i < m->n; i++)
        if (m->e[i].is_str && strcmp(m->e[i].key, key) == 0) return m->e[i].sval;
    return NULL;
}

static void dec_configure(Cpu *c) {
    Decoder *d = self_state(c);
    MediaData *m = md(c->x[1]);
    const char *mime = md_get_str(m, "mime");
    d->video = !(mime && !strncmp(mime, "audio/", 6));
    if (!d->video) {
        LOG("[movie] Configure: audio decoder not supported (%s)\n", mime ? mime : "?");
        c->x[0] = 1;
        return;
    }
    int w = (int)md_get_int(m, "width", 1920);
    int h = (int)md_get_int(m, "height", 1080);
    int fps = (int)md_get_int(m, "frame-rate", 30);
    if (w <= 0 || h <= 0) {
        LOG("[movie] Configure: bad video size %dx%d\n", w, h);
        c->x[0] = 1;
        return;
    }
    d->width = w;
    d->height = h;
    d->stride = (w + 255) & ~255;
    d->sample_rate = 0;
    d->channels = 0;
    d->in_cap = 4 << 20;
    d->out_cap = (uint32_t)(d->stride * ((d->height + 15) & ~15) * 3 / 2);
    for (int i = 0; i < NIN; i++) d->in_mem[i] = buf_get(d->in_cap);
    for (int i = 0; i < NOUT; i++) d->out_mem[i] = buf_get(d->out_cap);
    char err[200] = {0};
    d->dec = movie_dec_create(w, h, fps, movie_hwdec_enabled(), err, sizeof err);
    if (!d->dec) {
        LOG("[movie] cannot create video decoder: %s\n", err);
        c->x[0] = 1;
        return;
    }
    LOG("[movie] decoder %s configured: %dx%d %d fps\n", movie_dec_backend_name(d->dec), d->width, d->height, fps);
    c->x[0] = 0;
}

static void dec_register_events(Cpu *c) {
    Decoder *d = self_state(c);
    memcpy(d->events, (void *)(uintptr_t)c->x[1], sizeof d->events);
    c->x[0] = 0;
}

static void dec_output_format(Decoder *d, MediaData *m) {
    md_clear(m);
    if (d->video) {
        md_set_str(m, "mime", "video/raw");
        md_set_int(m, "width", d->width);
        md_set_int(m, "height", d->height);
        md_set_int(m, "nv12-y-stride", d->stride);
        md_set_int(m, "nv12-y-offset", 0);
        md_set_int(m, "nv12-uv-offset", d->stride * ((d->height + 15) & ~15));
        md_set_int(m, "nv12-colorspace", 0);
    } else {
        md_set_str(m, "mime", "audio/raw");
        md_set_int(m, "sample-rate", d->sample_rate);
        md_set_int(m, "channel-count", d->channels);
    }
}

static void dec_get_output_format(Cpu *c) { dec_output_format(self_state(c), md(c->x[1])); c->x[0] = 0; }
static void dec_get_output_buffer_format(Cpu *c) { dec_output_format(self_state(c), md(c->x[2])); c->x[0] = 0; }

// Video decoders started and not stopped: a movie is playing. The game shows one of its pictures per frame, so the
// frame rate is held at 30 meanwhile (runtime/hle/framepace.c; from SavageWindRecomp, MIT).
volatile int g_movie_playing;

static void dec_start(Cpu *c) {
    Decoder *d = self_state(c);
    pthread_mutex_lock(&d->lock);
    d->stopped = false;
    if (d->video && !d->playing) d->playing = true, __atomic_add_fetch(&g_movie_playing, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&d->lock);
    MILESTONE(d, MS_START, "started\n", d->video ? "video" : "audio");
    dec_signal(c, d, 0);  // all input buffers are free
    c->x[0] = 0;
}

// slot 6: Stop. The game stops both decoders, stops its renderer threads, deletes the decoders and nulls its
// pointers to them, and only then tells its decoder thread to exit: a stopped hardware decoder must not signal.
static void dec_stop(Cpu *c) {
    Decoder *d = self_state(c);
    static uint64_t clear_event;
    if (!clear_event) clear_event = guest_sym("_ZN2nn2os10ClearEventEPNS0_9EventTypeE");
    pthread_mutex_lock(&d->lock);
    if (d->playing) d->playing = false, __atomic_sub_fetch(&g_movie_playing, 1, __ATOMIC_RELAXED);
    if (!d->stopped) {
        d->stopped = true;
        LOG("[movie] decoder %s stopped\n", d->video ? "video" : "audio");
        uint64_t saved[8];
        memcpy(saved, c->x, sizeof saved);
        for (int i = 0; i < 4; i++)
            if (d->events[i]) { c->x[0] = d->events[i]; guest_call(c, clear_event); }
        memcpy(c->x, saved, sizeof saved);
    }
    pthread_mutex_unlock(&d->lock);
    c->x[0] = 0;
}

static uint64_t n_acq_in, n_send, n_acq_out, n_get_out, n_rel_out, n_frames;
static void movie_stats(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_MOVIE") != NULL;
    if (!on) return;
    static uint64_t last;
    uint64_t now = n_acq_in + n_send + n_acq_out + n_rel_out;
    if (now / 200 != last / 200)
        LOG("[movie] acq_in %llu send %llu frames %llu acq_out %llu get_out %llu rel_out %llu\n", n_acq_in, n_send,
            n_frames, n_acq_out, n_get_out, n_rel_out);
    last = now;
}

static void dec_acquire_input(Cpu *c) {
    Decoder *d = self_state(c);
    n_acq_in++;
    movie_stats();
    pthread_mutex_lock(&d->lock);
    int out_free = 0;
    for (int i = 0; i < NOUT; i++) if (!d->out_busy[i]) out_free++;
    if (out_free < 2 || d->npending) { pthread_mutex_unlock(&d->lock); c->x[0] = 1; return; }  // backpressure
    int idx = -1, free_n = 0;
    for (int i = 0; i < NIN; i++)
        if (!d->in_busy[i]) { if (idx < 0) idx = i; else free_n++; }
    if (idx >= 0) d->in_busy[idx] = true;
    pthread_mutex_unlock(&d->lock);
    if (idx < 0) { c->x[0] = 1; return; }
    MILESTONE(d, MS_ACQ_IN, "first input buffer to the game\n", d->video ? "video" : "audio");
    *(int32_t *)(uintptr_t)c->x[1] = idx;
    if (c->x[2]) *(int32_t *)(uintptr_t)c->x[2] = free_n;
    c->x[0] = 0;
}

static void dec_get_input_buffer(Cpu *c) {
    Decoder *d = self_state(c);
    int i = (int)c->x[1];
    MBuffer *b = BUF(c->x[2]);
    if (i < 0 || i >= NIN) { c->x[0] = 1; return; }
    memset(b, 0, sizeof *b);
    b->base = (uint64_t)(uintptr_t)d->in_mem[i];
    b->capacity = d->in_cap;
    c->x[0] = 0;
}

// Copy a decoded frame (canonical NV12 from movie_ohdec) into an output slot; caller holds the lock.
static bool emit_frame(Decoder *d, const uint8_t *nv12, int64_t time, uint32_t flags) {
    int slot = -1;
    for (int i = 0; i < NOUT; i++) if (!d->out_busy[i]) { slot = i; break; }
    if (slot < 0) return false;
    uint8_t *o = d->out_mem[slot];
    uint32_t size = 0;
    if (flags & MOVIE_EOS) {
        size = 0;
    } else if (d->video) {
        int h = d->height;
        int uv_off = d->stride * ((h + 15) & ~15);
        size = (uint32_t)(uv_off + d->stride * (h / 2));
        if (nv12) memcpy(o, nv12, size);
        else memset(o, 0, size);
    } else {
        return false;  // audio tracks are not exposed
    }
    d->out_busy[slot] = true;
    d->out_size[slot] = size;
    d->ready[d->nready++] = (OutReady){slot, time, flags};
    return true;
}

// Callback from movie_dec_send (synchronous, under d->lock): owns f->nv12.
static void put_raw_frame(void *ctx, MovieFrame *f) {
    Decoder *d = ctx;
    if (!f || !f->nv12) return;
    MILESTONE(d, MS_FRAME, "first frame decoded (%dx%d)\n", d->video ? "video" : "audio", f->width, f->height);
    n_frames++;
    if (d->npending || !emit_frame(d, f->nv12, f->pts, 0)) {
        if (d->npending < NPENDING) {
            d->pending[d->npending] = f->nv12;
            d->pending_time[d->npending++] = f->pts;
        } else {
            LOG("[movie] output queue full, dropping frame\n");
            free(f->nv12);
        }
    } else {
        free(f->nv12);
    }
}

// Emit queued frames (and a pending end-of-stream marker) into free output slots.
static bool flush_pending(Decoder *d) {
    bool any = false;
    while (d->npending && emit_frame(d, d->pending[0], d->pending_time[0], 0)) {
        free(d->pending[0]);
        memmove(d->pending, d->pending + 1, (size_t)(d->npending - 1) * sizeof d->pending[0]);
        memmove(d->pending_time, d->pending_time + 1, (size_t)(d->npending - 1) * sizeof d->pending_time[0]);
        d->npending--;
        any = true;
    }
    if (!d->npending && d->eos_pending && emit_frame(d, NULL, d->eos_time, MOVIE_EOS)) {
        d->eos_pending = false;
        any = true;
    }
    return any;
}

static void dec_send_input(Cpu *c) {
    Decoder *d = self_state(c);
    n_send++;
    int idx = (int)c->x[1], off = (int)c->x[2], size = (int)c->x[3];
    int64_t time = (int64_t)c->x[4];
    uint32_t flags = (uint32_t)c->x[5];
    pthread_mutex_lock(&d->lock);
    bool produced = false;
    bool eos = (flags & MOVIE_EOS) != 0;
    if (d->dec && size > 0 && idx >= 0 && idx < NIN) {
        MILESTONE(d, MS_SEND, "first packet: %d bytes, flags %x\n", d->video ? "video" : "audio", size, flags);
        int n = movie_dec_send(d->dec, d->in_mem[idx] + off, (size_t)size, time, (flags & 1u) != 0, false,
                               put_raw_frame, d);
        if (n < 0) MILESTONE(d, MS_SEND_ERR, "the decoder refused a packet (%d)\n", d->video ? "video" : "audio", n);
        if (n > 0) produced = true;
    }
    if (eos) {
        MILESTONE(d, MS_EOS, "end of the stream\n", d->video ? "video" : "audio");
        if (d->dec) {
            int n = movie_dec_send(d->dec, NULL, 0, time, false, true, put_raw_frame, d);
            if (n < 0) MILESTONE(d, MS_SEND_ERR, "the decoder refused EOS (%d)\n", d->video ? "video" : "audio", n);
            if (n > 0) produced = true;
        }
        d->eos_pending = true;
        d->eos_time = time;
    }
    produced |= flush_pending(d);
    if (idx >= 0 && idx < NIN) d->in_busy[idx] = false;
    pthread_mutex_unlock(&d->lock);
    dec_signal(c, d, 0);
    if (produced) dec_signal(c, d, 1);
    c->x[0] = 0;
}

static void dec_acquire_output(Cpu *c) {
    Decoder *d = self_state(c);
    n_acq_out++;
    pthread_mutex_lock(&d->lock);
    if (!d->nready) { pthread_mutex_unlock(&d->lock); c->x[0] = 1; return; }
    OutReady r = d->ready[0];
    memmove(d->ready, d->ready + 1, (size_t)(--d->nready) * sizeof *d->ready);
    int remaining = d->nready;
    pthread_mutex_unlock(&d->lock);
    MILESTONE(d, MS_ACQ_OUT, "first output to the game\n", d->video ? "video" : "audio");
    *(int32_t *)(uintptr_t)c->x[1] = r.idx;
    if (c->x[2]) *(int64_t *)(uintptr_t)c->x[2] = r.time;
    if (c->x[3]) *(uint32_t *)(uintptr_t)c->x[3] = r.flags;
    if (c->x[4]) *(int32_t *)(uintptr_t)c->x[4] = remaining;
    c->x[0] = 0;
}

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// BT.601 limited-range NV12 -> RGBA (the texture output mode path).
static void nv12_to_rgba(const uint8_t *nv12, int w, int h, int stride, uint8_t *rgba) {
    const uint8_t *uvp = nv12 + (size_t)stride * (size_t)((h + 15) & ~15);
    for (int y = 0; y < h; y++) {
        const uint8_t *yp = nv12 + (size_t)y * stride;
        const uint8_t *uv = uvp + (size_t)(y / 2) * stride;
        uint8_t *o = rgba + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            int yy = (int)yp[x] - 16;
            int u = (int)uv[(x / 2) * 2] - 128;
            int v = (int)uv[(x / 2) * 2 + 1] - 128;
            int r = (298 * yy + 409 * v + 128) >> 8;
            int g = (298 * yy - 100 * u - 208 * v + 128) >> 8;
            int b = (298 * yy + 516 * u + 128) >> 8;
            o[4 * x] = clamp8(r);
            o[4 * x + 1] = clamp8(g);
            o[4 * x + 2] = clamp8(b);
            o[4 * x + 3] = 255;
        }
    }
}

static void dec_get_output_buffer(Cpu *c) {
    Decoder *d = self_state(c);
    n_get_out++;
    int i = (int)c->x[1];
    MBuffer *b = BUF(c->x[2]);
    if (i < 0 || i >= NOUT) { c->x[0] = 1; return; }
    MILESTONE(d, MS_GET_OUT, "first output buffer: base %llx capacity %llu offset %d\n", d->video ? "video" : "audio",
              (unsigned long long)b->base, (unsigned long long)b->capacity, b->offset);
    if (d->video && b->base && b->capacity == 8) {
        // texture output mode: the buffer points at the game's NVNtexture; write RGBA into it
        NvnTexture *t = *(NvnTexture **)(uintptr_t)b->base;
        int w = d->width, h = d->height;
        if (!d->rgba) d->rgba = malloc((size_t)w * h * 4);
        if (d->rgba) {
            nv12_to_rgba(d->out_mem[i], w, h, d->stride, d->rgba);
            renderer_upload_rgba(t, d->rgba, (uint32_t)w, (uint32_t)h, (uint32_t)w * 4);
        }
        c->x[0] = 0;
        return;
    }
    if (d->video && b->base && b->capacity > 8) {
        // the game's own buffer: the frame is copied in (BOTW's player allocates width x height x 1.5).
        uint64_t room = b->capacity - (uint64_t)(b->offset > 0 ? b->offset : 0);
        uint8_t *dst = (uint8_t *)(uintptr_t)(b->base + (uint64_t)(b->offset > 0 ? b->offset : 0));
        int w = d->width, h = d->height;
        uint32_t n;
        plat_write_prepare((uint64_t)(uintptr_t)dst, room);
        if (room == (uint64_t)w * h * 3 / 2) {
            // BOTW's buffer is width x height x 1.5: NV12 without padding.
            const uint8_t *uv = d->out_mem[i] + (size_t)d->stride * ((h + 15) & ~15);
            for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * w, d->out_mem[i] + (size_t)y * d->stride, (size_t)w);
            for (int y = 0; y < h / 2; y++) memcpy(dst + (size_t)w * h + (size_t)y * w, uv + (size_t)y * d->stride, (size_t)w);
            n = (uint32_t)room;
        } else {
            n = d->out_size[i] < room ? d->out_size[i] : (uint32_t)room;
            memcpy(dst, d->out_mem[i], n);
        }
        static int nlog;
        if (getenv("LARECOMP_LOG_MOVIE") && nlog++ < 4) {
            LOG("[movie] frame into the game's buffer %llx (capacity %llu, offset %d, size %d): %u bytes, stride %d\n",
                (unsigned long long)b->base, (unsigned long long)b->capacity, b->offset, b->size, n, d->stride);
            extern void nvn_log_textures_over(uint64_t lo, uint64_t hi);
            if (nlog == 1) nvn_log_textures_over(b->base, b->base + b->capacity);
        }
        b->size = (int32_t)n;
        c->x[0] = 0;
        return;
    }
    memset(b, 0, sizeof *b);
    b->base = (uint64_t)(uintptr_t)d->out_mem[i];
    b->capacity = d->out_cap;
    b->size = (int32_t)d->out_size[i];
    c->x[0] = 0;
}

static void dec_release_output(Cpu *c) {
    Decoder *d = self_state(c);
    n_rel_out++;
    MILESTONE(d, MS_REL_OUT, "first output released\n", d->video ? "video" : "audio");
    dec_signal(c, d, 0);  // input may be accepted again
    int i = (int)c->x[1];
    pthread_mutex_lock(&d->lock);
    if (i >= 0 && i < NOUT) d->out_busy[i] = false;
    bool produced = flush_pending(d);
    pthread_mutex_unlock(&d->lock);
    if (produced) dec_signal(c, d, 1);
    c->x[0] = 0;
}

static void dec_dtor(Cpu *c) {
    Decoder *d = self_state(c);
    if (!d) { c->x[0] = 0; return; }
    dec_stop(c);
    pthread_mutex_lock(&d->lock);
    if (d->dec) { movie_dec_destroy(d->dec); d->dec = NULL; }
    for (int i = 0; i < NIN; i++) buf_put(d->in_mem[i], d->in_cap), d->in_mem[i] = NULL;
    for (int i = 0; i < NOUT; i++) buf_put(d->out_mem[i], d->out_cap), d->out_mem[i] = NULL;
    for (int i = 0; i < d->npending; i++) free(d->pending[i]);
    d->npending = d->nready = 0;
    free(d->rgba), d->rgba = NULL;
    pthread_mutex_unlock(&d->lock);
    movie_track(1, d, false);  // (d itself stays: the game's object may still point at it)
    c->x[0] = 0;
}

// Reboot: close what a movie left open (decoder hardware sessions, the file), new vtables in the next boot's HLE heap.
RT_ON_RESET(movie_reset) {
    for (int i = 0; i < MAX_MOVIE_OBJS; i++) {
        Extractor *e = g_movie_objs[0][i];
        if (e) { ex_close(e); e->selected = false; }
        Decoder *d = g_movie_objs[1][i];
        if (d) {
            if (d->dec) { movie_dec_destroy(d->dec); d->dec = NULL; }
            for (int j = 0; j < d->npending; j++) free(d->pending[j]);
            d->npending = d->nready = 0;
        }
        g_movie_objs[0][i] = g_movie_objs[1][i] = NULL;
    }
    g_ex_vt = g_dec_vt = 0;
    g_movie_playing = 0;
    g_nbuf_pool = 0;  // (the HLE heap starts over)
    g_skip_held = false, g_skip_pressed_at = 0;
}

static void dec_get_counts(Cpu *c) {  // slot 14: GetOutputBufferSize(int *size, int *alignment) queried after Configure
    Decoder *d = self_state(c);
    if (c->x[1]) *(int32_t *)(uintptr_t)c->x[1] = d ? (int32_t)d->out_cap : 0;
    if (c->x[2]) *(int32_t *)(uintptr_t)c->x[2] = d && d->video ? 32 : 2;
    c->x[0] = 0;
}

HLE_FUNC("_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi", movie_decoder_ctor) {
    uint64_t vt = g_dec_vt;
    if (!vt) {
        HostFn f[19] = {dec_dtor, dec_dtor, dec_configure, dec_register_events, dec_get_output_format,
                        dec_start, dec_stop, ok, ok, dec_acquire_input, dec_get_input_buffer, dec_send_input,
                        dec_acquire_output, dec_get_output_buffer, dec_get_counts, dec_release_output, ok,
                        movie_log_slot, dec_get_output_buffer_format};
        vt = g_dec_vt = make_vtable(f, 19, "Decoder");
    }
    uint64_t *self = (uint64_t *)(uintptr_t)c->x[0];
    if (getenv("LARECOMP_LOG_MOVIE"))
        LOG("[movie] decoder type %u, output format %u, mode %u\n", (unsigned)c->x[1], (unsigned)c->x[2], (unsigned)c->x[3]);
    Decoder *d = calloc(1, sizeof *d);
    movie_track(1, d, true);
    pthread_mutex_init(&d->lock, NULL);
    self[0] = vt;
    self[1] = (uint64_t)(uintptr_t)d;
}
// BOTW's 2017 SDK: no mode / thread arguments (the constructor above doesn't use them).
HLE_FUNC("_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatE", movie_decoder_ctor_old) { movie_decoder_ctor(c); }
