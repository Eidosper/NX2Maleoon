/*
 * Minimal WebM/Matroska (EBML) demuxer for BOTW cutscenes.
 *
 * Only what the 1.9.0 cutscenes need is implemented: one VP9 video track,
 * 16-bit relative block timecodes, SimpleBlock and BlockGroup frames, and a
 * cluster-level backward seek.  Audio tracks (none in the 1.9.0 dump) are
 * skipped.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Webm Webm;

typedef struct WebmPacket {
    const uint8_t *data;   // points into the mapped file; valid until seek/close
    size_t size;
    int64_t pts_us;
    bool keyframe;
} WebmPacket;

Webm *webm_open_file(const char *path);
Webm *webm_open_memory(const uint8_t *data, size_t size);
void webm_close(Webm *w);

int webm_has_video(const Webm *w);
int webm_width(const Webm *w);
int webm_height(const Webm *w);
int webm_fps(const Webm *w);
int64_t webm_duration_us(const Webm *w);

// Returns 1 with a video packet, 0 at end of stream, -1 on a parse error.
int webm_next(Webm *w, WebmPacket *out);

// Rewinds to the last cluster whose timecode is <= time_us.
int webm_seek(Webm *w, int64_t time_us);