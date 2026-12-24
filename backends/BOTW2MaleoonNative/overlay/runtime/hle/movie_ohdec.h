/*
 * BOTW cutscene video decoder for OHOS.
 *
 * Primary path: HarmonyOS AVCodecKit synchronous-mode hardware VP9 decoder
 * (OH_VideoDecoder, API 20+).  Fallback: bundled libvpx software VP9 decoder.
 * Both produce canonical NV12 frames (stride = (width + 255) & ~255).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MovieDec MovieDec;

typedef struct MovieFrame {
    uint8_t *nv12;      // malloc'ed; ownership passes to the callback
    int width;
    int height;
    int stride;
    int64_t pts;
} MovieFrame;

typedef void (*MovieFrameFn)(void *ctx, MovieFrame *f);

MovieDec *movie_dec_create(int width, int height, int fps, bool allow_hw,
                           char *err, size_t err_size);
void movie_dec_destroy(MovieDec *d);
bool movie_dec_is_hardware(const MovieDec *d);
const char *movie_dec_backend_name(const MovieDec *d);

// Sends one compressed VP9 packet, or an EOS marker when eos is true.
// Emitted frames are delivered through fn before this function returns.
// Returns the number of frames emitted, or a negative value on error.
int movie_dec_send(MovieDec *d, const uint8_t *data, size_t size, int64_t pts,
                   bool keyframe, bool eos, MovieFrameFn fn, void *ctx);