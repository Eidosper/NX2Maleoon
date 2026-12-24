#include "movie_webm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define ID_EBML 0x1A45DFA3ull
#define ID_SEGMENT 0x18538067ull
#define ID_INFO 0x1549A966ull
#define ID_TRACKS 0x1654AE6Bull
#define ID_CLUSTER 0x1F43B675ull
#define ID_TRACK_ENTRY 0xAEull
#define ID_VIDEO 0xE0ull
#define ID_PIXEL_WIDTH 0xB0ull
#define ID_PIXEL_HEIGHT 0xBAull
#define ID_TRACK_NUMBER 0xD7ull
#define ID_TRACK_TYPE 0x83ull
#define ID_CODEC_ID 0x86ull
#define ID_DEFAULT_DURATION 0x23E383ull
#define ID_TIMECODE_SCALE 0x2AD7B1ull
#define ID_DURATION 0x4489ull
#define ID_TIMECODE 0xE7ull
#define ID_SIMPLE_BLOCK 0xA3ull
#define ID_BLOCK_GROUP 0xA0ull
#define ID_BLOCK 0xA1ull
#define ID_REFERENCE_BLOCK 0xFBull

typedef struct Elem {
    uint64_t id;
    uint64_t size;
    bool unknown;
    uint64_t payload;
} Elem;

struct Webm {
    const uint8_t *data;
    size_t size;
    bool mapped;
    int fd;
    uint8_t *owned;

    int width;
    int height;
    int fps;
    uint64_t timecode_scale;
    int64_t duration_us;
    int video_track;
    bool have_video;

    uint64_t segment_end;
    uint64_t first_cluster_pos;
    uint64_t pos;         // next element to read
    uint64_t cluster_end;
    int64_t cluster_tc;
    bool in_cluster;
    bool eof;
    bool warned_lacing;
};

static bool ebml_id(const Webm *w, uint64_t pos, uint64_t *out, int *len) {
    if (pos >= w->size) return false;
    uint8_t b = w->data[pos];
    if (b == 0) return false;
    int n = 1;
    while (n <= 4 && !(b & (0x80 >> (n - 1)))) n++;
    if (n > 4 || pos + (uint64_t)n > w->size) return false;
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | w->data[pos + i];
    *out = v;
    *len = n;
    return true;
}

static bool ebml_size(const Webm *w, uint64_t pos, uint64_t *out, bool *unknown, int *len) {
    if (pos >= w->size) return false;
    uint8_t b = w->data[pos];
    if (b == 0) return false;
    int n = 1;
    while (n <= 8 && !(b & (0x80 >> (n - 1)))) n++;
    if (n > 8 || pos + (uint64_t)n > w->size) return false;
    uint64_t v = b & (uint8_t)((0x80 >> (n - 1)) - 1);
    for (int i = 1; i < n; i++) v = (v << 8) | w->data[pos + i];
    *unknown = (v == ((1ull << (7 * n)) - 1));
    *out = v;
    *len = n;
    return true;
}

static bool elem_at(const Webm *w, uint64_t pos, Elem *e, uint64_t limit) {
    uint64_t id;
    int idlen;
    if (!ebml_id(w, pos, &id, &idlen)) return false;
    uint64_t size;
    bool unknown;
    int szlen;
    if (!ebml_size(w, pos + (uint64_t)idlen, &size, &unknown, &szlen)) return false;
    uint64_t payload = pos + (uint64_t)idlen + (uint64_t)szlen;
    if (payload > limit) return false;
    if (!unknown && size > limit - payload) return false;
    e->id = id;
    e->size = size;
    e->unknown = unknown;
    e->payload = payload;
    return true;
}

static uint64_t be_uint(const uint8_t *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

static double be_float(const uint8_t *p, size_t n) {
    if (n == 4) {
        uint32_t u = (uint32_t)be_uint(p, 4);
        float f;
        memcpy(&f, &u, 4);
        return (double)f;
    }
    if (n == 8) {
        uint64_t u = be_uint(p, 8);
        double d;
        memcpy(&d, &u, 8);
        return d;
    }
    return 0.0;
}

static void parse_info(Webm *w, const Elem *parent) {
    uint64_t end = parent->payload + parent->size;
    uint64_t p = parent->payload;
    while (p < end) {
        Elem e;
        if (!elem_at(w, p, &e, end)) break;
        if (e.id == ID_TIMECODE_SCALE && !e.unknown && e.size && e.size <= 8 &&
            e.payload + e.size <= end) {
            uint64_t v = be_uint(w->data + e.payload, (size_t)e.size);
            if (v) w->timecode_scale = v;
        } else if (e.id == ID_DURATION && !e.unknown && (e.size == 4 || e.size == 8) &&
                   e.payload + e.size <= end) {
            double d = be_float(w->data + e.payload, (size_t)e.size);
            if (d > 0) w->duration_us = (int64_t)(d * (double)w->timecode_scale / 1000.0);
        }
        if (e.unknown) break;
        p = e.payload + e.size;
    }
}

static void parse_video(Webm *w, const Elem *parent, uint64_t end, int *vw, int *vh, int *vdur_ns) {
    uint64_t p = parent->payload;
    uint64_t lim = parent->payload + parent->size;
    if (lim > end) lim = end;
    while (p < lim) {
        Elem e;
        if (!elem_at(w, p, &e, lim)) break;
        if (e.id == ID_PIXEL_WIDTH && !e.unknown && e.size && e.size <= 4)
            *vw = (int)be_uint(w->data + e.payload, (size_t)e.size);
        else if (e.id == ID_PIXEL_HEIGHT && !e.unknown && e.size && e.size <= 4)
            *vh = (int)be_uint(w->data + e.payload, (size_t)e.size);
        else if (e.id == ID_DEFAULT_DURATION && !e.unknown && e.size && e.size <= 8)
            *vdur_ns = (int)be_uint(w->data + e.payload, (size_t)e.size);
        if (e.unknown) break;
        p = e.payload + e.size;
    }
}

static void parse_track_entry(Webm *w, const Elem *parent) {
    uint64_t end = parent->payload + parent->size;
    uint64_t p = parent->payload;
    int track_num = 0;
    int track_type = 0;
    int vw = 0, vh = 0, dur_ns = 0;
    bool vp9 = false;
    while (p < end) {
        Elem e;
        if (!elem_at(w, p, &e, end)) break;
        if (e.id == ID_TRACK_NUMBER && !e.unknown && e.size && e.size <= 4)
            track_num = (int)be_uint(w->data + e.payload, (size_t)e.size);
        else if (e.id == ID_TRACK_TYPE && !e.unknown && e.size && e.size <= 4)
            track_type = (int)be_uint(w->data + e.payload, (size_t)e.size);
        else if (e.id == ID_CODEC_ID && !e.unknown && e.size && e.size < 64) {
            char id[64];
            memcpy(id, w->data + e.payload, (size_t)e.size);
            id[e.size] = 0;
            vp9 = strcmp(id, "V_VP9") == 0;
        } else if (e.id == ID_VIDEO && !e.unknown) {
            parse_video(w, &e, end, &vw, &vh, &dur_ns);
        }
        if (e.unknown) break;
        p = e.payload + e.size;
    }
    if (track_type == 1 && vp9 && track_num > 0) {
        w->have_video = true;
        w->video_track = track_num;
        w->width = vw;
        w->height = vh;
        if (dur_ns > 0) {
            int fps = (int)((1000000000ll + dur_ns / 2) / dur_ns);
            if (fps >= 1 && fps <= 240) w->fps = fps;
        }
    }
}

static void parse_tracks(Webm *w, const Elem *parent) {
    uint64_t end = parent->payload + parent->size;
    uint64_t p = parent->payload;
    while (p < end) {
        Elem e;
        if (!elem_at(w, p, &e, end)) break;
        if (e.id == ID_TRACK_ENTRY && !e.unknown) parse_track_entry(w, &e);
        if (e.unknown) break;
        p = e.payload + e.size;
    }
}

static void parse_headers(Webm *w) {
    w->timecode_scale = 1000000;
    w->fps = 30;
    w->video_track = 1;
    w->first_cluster_pos = 0;

    uint64_t p = 0;
    uint64_t seg_payload = 0;
    uint64_t seg_size = 0;
    bool seg_unknown = false;
    Elem e;
    if (!elem_at(w, 0, &e, w->size) || e.id != ID_EBML) return;
    p = e.payload + e.size;
    if (!elem_at(w, p, &e, w->size) || e.id != ID_SEGMENT) return;
    seg_payload = e.payload;
    seg_size = e.size;
    seg_unknown = e.unknown;
    w->segment_end = (seg_unknown || seg_payload + seg_size > w->size) ? w->size
                                                                      : seg_payload + seg_size;
    p = seg_payload;
    while (p < w->segment_end) {
        Elem c;
        if (!elem_at(w, p, &c, w->segment_end)) break;
        if (c.id == ID_INFO && !c.unknown) {
            parse_info(w, &c);
        } else if (c.id == ID_TRACKS && !c.unknown) {
            parse_tracks(w, &c);
        } else if (c.id == ID_CLUSTER) {
            w->first_cluster_pos = p;
            break;
        }
        if (c.unknown) break;
        uint64_t next = c.payload + c.size;
        if (next <= p) break;
        p = next;
    }
    if (!w->first_cluster_pos) w->first_cluster_pos = seg_payload;
    w->pos = w->first_cluster_pos;
}

static Webm *webm_alloc(const uint8_t *data, size_t size) {
    Webm *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->data = data;
    w->size = size;
    w->fd = -1;
    parse_headers(w);
    if (!w->have_video || w->width <= 0 || w->height <= 0) {
        webm_close(w);
        return NULL;
    }
    return w;
}

Webm *webm_open_memory(const uint8_t *data, size_t size) {
    if (!data || size < 16) return NULL;
    return webm_alloc(data, size);
}

Webm *webm_open_file(const char *path) {
    if (!path) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 16) {
        close(fd);
        return NULL;
    }
    size_t size = (size_t)st.st_size;
    void *p = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p != MAP_FAILED) {
        close(fd);
        Webm *w = webm_alloc((const uint8_t *)p, size);
        if (!w) {
            munmap(p, size);
            return NULL;
        }
        w->mapped = true;
        return w;
    }
    // Fallback: read the whole file into memory.
    uint8_t *buf = malloc(size);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t off = 0;
    while (off < size) {
        ssize_t n = pread(fd, buf + off, size - off, (off_t)off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        off += (size_t)n;
    }
    close(fd);
    if (off != size) {
        free(buf);
        return NULL;
    }
    Webm *w = webm_alloc(buf, size);
    if (!w) {
        free(buf);
        return NULL;
    }
    w->owned = buf;
    return w;
}

void webm_close(Webm *w) {
    if (!w) return;
    if (w->mapped) munmap((void *)w->data, w->size);
    free(w->owned);
    free(w);
}

int webm_has_video(const Webm *w) { return w->have_video ? 1 : 0; }
int webm_width(const Webm *w) { return w->width; }
int webm_height(const Webm *w) { return w->height; }
int webm_fps(const Webm *w) { return w->fps; }
int64_t webm_duration_us(const Webm *w) { return w->duration_us; }

// Parses a (Simple)Block header and emits a video frame if the track matches.
// Returns 1 if a video frame was produced, 0 otherwise, -1 on parse error.
static int parse_block(Webm *w, uint64_t payload, uint64_t size, bool simple, bool group_key,
                       uint64_t block_pos, WebmPacket *out) {
    if (block_pos >= w->cluster_end) return 0;
    uint64_t p = payload;
    uint64_t end = payload + size;
    if (end > w->size) return -1;
    uint64_t track = 0;
    if (p >= end) return -1;
    uint8_t b = w->data[p];
    if (b == 0) return -1;
    int n = 1;
    while (n <= 8 && !(b & (0x80 >> (n - 1)))) n++;
    if (n > 8 || p + (uint64_t)n > end) return -1;
    track = b & (uint8_t)((0x80 >> (n - 1)) - 1);
    for (int i = 1; i < n; i++) track = (track << 8) | w->data[p + i];
    p += (uint64_t)n;
    if (p + 2 > end) return -1;
    int16_t rel = (int16_t)((w->data[p] << 8) | w->data[p + 1]);
    p += 2;
    uint8_t flags = 0;
    if (simple) {
        if (p >= end) return -1;
        flags = w->data[p++];
        if (flags & 0x06) {
            if (!w->warned_lacing) {
                fprintf(stderr, "[movie] webm: laced block ignored\n");
                w->warned_lacing = true;
            }
            return 0;
        }
    }
    if (track != (uint64_t)w->video_track) return 0;
    int64_t tc = w->cluster_tc + rel;
    if (tc < 0) tc = 0;
    out->data = w->data + p;
    out->size = (size_t)(end - p);
    out->pts_us = (tc * (int64_t)w->timecode_scale) / 1000;
    out->keyframe = simple ? ((flags & 0x80) != 0) : group_key;
    return 1;
}

int webm_next(Webm *w, WebmPacket *out) {
    if (!w || w->eof) return 0;
    while (w->pos < w->size) {
        uint64_t elem_pos = w->pos;
        Elem e;
        if (!elem_at(w, elem_pos, &e, w->size)) {
            w->eof = true;
            return 0;
        }
        if (!w->in_cluster) {
            if (e.id == ID_CLUSTER) {
                w->in_cluster = true;
                w->cluster_tc = 0;
                w->cluster_end = e.unknown ? w->size : (e.payload + e.size > w->size ? w->size : e.payload + e.size);
                w->pos = e.payload;
                continue;
            }
            if (e.unknown) {
                w->pos = w->size;
                break;
            }
            uint64_t next = e.payload + e.size;
            if (next <= w->pos) break;
            w->pos = next;
            continue;
        }
        if (elem_pos >= w->cluster_end) {
            w->in_cluster = false;
            w->pos = w->cluster_end;
            continue;
        }
        if (e.id == ID_CLUSTER) {
            w->cluster_tc = 0;
            w->cluster_end = e.unknown ? w->size : (e.payload + e.size > w->size ? w->size : e.payload + e.size);
            w->pos = e.payload;
            continue;
        }
        if (e.id == ID_TIMECODE && !e.unknown && e.size && e.size <= 8) {
            w->cluster_tc = (int64_t)be_uint(w->data + e.payload, (size_t)e.size);
            w->pos = e.payload + e.size;
            continue;
        }
        if (e.id == ID_SIMPLE_BLOCK && !e.unknown) {
            w->pos = e.payload + e.size;
            if (w->pos > w->cluster_end) w->pos = w->cluster_end;
            int r = parse_block(w, e.payload, e.size, true, true, elem_pos, out);
            if (r < 0) return -1;
            if (r > 0) return 1;
            continue;
        }
        if (e.id == ID_BLOCK_GROUP && !e.unknown) {
            uint64_t gend = e.payload + e.size;
            if (gend > w->size) gend = w->size;
            uint64_t gp = e.payload;
            bool have_block = false;
            bool key = true;
            uint64_t block_payload = 0, block_size = 0, block_pos = 0;
            while (gp < gend) {
                Elem b;
                if (!elem_at(w, gp, &b, gend)) break;
                if (b.id == ID_BLOCK && !b.unknown && !have_block) {
                    block_payload = b.payload;
                    block_size = b.size;
                    block_pos = gp;
                    have_block = true;
                } else if (b.id == ID_REFERENCE_BLOCK) {
                    key = false;
                }
                if (b.unknown) break;
                gp = b.payload + b.size;
            }
            w->pos = gend;
            if (w->pos > w->cluster_end) w->pos = w->cluster_end;
            if (have_block) {
                int r = parse_block(w, block_payload, block_size, false, key, block_pos, out);
                if (r < 0) return -1;
                if (r > 0) return 1;
            }
            continue;
        }
        if (e.unknown) {
            // Unknown-size child inside a cluster: skip to cluster end.
            w->pos = w->cluster_end;
            continue;
        }
        uint64_t next = e.payload + e.size;
        if (next <= w->pos) break;
        w->pos = next > w->cluster_end ? w->cluster_end : next;
    }
    w->eof = true;
    return 0;
}

int webm_seek(Webm *w, int64_t time_us) {
    if (!w) return 0;
    if (time_us < 0) time_us = 0;
    w->pos = w->first_cluster_pos;
    w->in_cluster = false;
    w->eof = false;
    w->cluster_tc = 0;
    w->cluster_end = 0;

    uint64_t best = w->first_cluster_pos;
    uint64_t p = w->first_cluster_pos;
    while (p < w->size) {
        Elem e;
        if (!elem_at(w, p, &e, w->size)) break;
        if (e.id == ID_CLUSTER) {
            // Read the cluster Timecode (usually the first child).
            int64_t tc = 0;
            uint64_t cend = e.unknown ? w->size : (e.payload + e.size > w->size ? w->size : e.payload + e.size);
            uint64_t cp = e.payload;
            for (int i = 0; i < 8 && cp < cend; i++) {
                Elem c;
                if (!elem_at(w, cp, &c, cend)) break;
                if (c.id == ID_TIMECODE && !c.unknown && c.size && c.size <= 8) {
                    tc = (int64_t)be_uint(w->data + c.payload, (size_t)c.size);
                    break;
                }
                if (c.unknown) break;
                cp = c.payload + c.size;
            }
            int64_t t_us = (tc * (int64_t)w->timecode_scale) / 1000;
            if (t_us > time_us) break;
            best = p;
            if (e.unknown) break;
            uint64_t next = e.payload + e.size;
            if (next <= p) break;
            p = next;
        } else {
            if (e.unknown) break;
            uint64_t next = e.payload + e.size;
            if (next <= p) break;
            p = next;
        }
    }
    w->pos = best;
    return 1;
}