// Debug-only probe helper: decodes a short slice of a WebM movie through the
// same Webm demuxer + MovieDec stack that runtime/hle/movie.c uses.
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "movie_webm.h"
#include "movie_ohdec.h"

#if defined(__OHOS__)
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#endif

int botw_probe_codec_caps(char *out, size_t out_size) {
#if defined(__OHOS__)
    char hw[96] = "(none)", sw[96] = "(none)";
    OH_AVCapability *c = OH_AVCodec_GetCapabilityByCategory(OH_AVCODEC_MIMETYPE_VIDEO_VP9, false, HARDWARE);
    if (c) {
        const char *n = OH_AVCapability_GetName(c);
        snprintf(hw, sizeof hw, "%s", n ? n : "?");
    }
    c = OH_AVCodec_GetCapabilityByCategory(OH_AVCODEC_MIMETYPE_VIDEO_VP9, false, SOFTWARE);
    if (c) {
        const char *n = OH_AVCapability_GetName(c);
        snprintf(sw, sizeof sw, "%s", n ? n : "?");
    }
    snprintf(out, out_size, "{\"mime\":\"%s\",\"hw\":\"%s\",\"sw\":\"%s\"}",
             OH_AVCODEC_MIMETYPE_VIDEO_VP9, hw, sw);
    return 0;
#else
    snprintf(out, out_size, "{\"error\":\"not OHOS\"}");
    return -1;
#endif
}

typedef struct TestCtx {
    int frames;
    int bad_dims;
    int64_t first_pts;
    int64_t last_pts;
    double luma_sum;
    uint64_t samples;
    int min_y;
    int max_y;
} TestCtx;

static void on_frame(void *opaque, MovieFrame *f) {
    TestCtx *c = (TestCtx *)opaque;
    if (f->width != 1920 && f->width <= 0) c->bad_dims++;
    c->frames++;
    if (c->first_pts < 0) c->first_pts = f->pts;
    c->last_pts = f->pts;
    // Sample luma to prove the frame is not empty/black garbage.
    if (f->nv12) {
        int step = 64;
        int w = f->width, h = f->height, stride = f->stride;
        int minv = 255, maxv = 0;
        for (int y = 0; y < h; y += step) {
            const uint8_t *row = f->nv12 + (size_t)y * stride;
            for (int x = 0; x < w; x += step) {
                int v = row[x];
                if (v < minv) minv = v;
                if (v > maxv) maxv = v;
                c->luma_sum += v;
                c->samples++;
            }
        }
        if (minv < c->min_y) c->min_y = minv;
        if (maxv > c->max_y) c->max_y = maxv;
    }
    free(f->nv12);
}

int botw_probe_movie_decode(const char *path, int max_packets, int disable_hw,
                            char *out, size_t out_size) {
    if (!out || out_size == 0) return -1;
    out[0] = 0;
    Webm *w = webm_open_file(path);
    if (!w) {
        snprintf(out, out_size, "{\"ok\":false,\"error\":\"webm open failed\"}");
        return -1;
    }
    char err[200] = {0};
    int fps = webm_fps(w);
    MovieDec *d = movie_dec_create(webm_width(w), webm_height(w), fps, disable_hw == 0,
                                   err, sizeof err);
    if (!d) {
        snprintf(out, out_size, "{\"ok\":false,\"stage\":\"create\",\"error\":\"%s\"}",
                 err[0] ? err : "decoder create failed");
        webm_close(w);
        return -1;
    }
    const char *backend0 = movie_dec_backend_name(d);
    char backend[96];
    snprintf(backend, sizeof backend, "%s", backend0 ? backend0 : "?");
    int is_hw = movie_dec_is_hardware(d) ? 1 : 0;

    TestCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.first_pts = -1;
    ctx.min_y = 255;
    ctx.max_y = 0;

    int fed = 0, send_err = 0, last_ret = 0;
    char send_err_msg[96] = {0};
    WebmPacket p;
    int r = 0;
    while ((max_packets <= 0 || fed < max_packets) && (r = webm_next(w, &p)) > 0) {
        int n = movie_dec_send(d, p.data, p.size, p.pts_us, p.keyframe, false, on_frame, &ctx);
        if (n < 0) {
            send_err = 1;
            snprintf(send_err_msg, sizeof send_err_msg, "send(packet %d, size %zu) returned %d",
                     fed, p.size, n);
            break;
        }
        last_ret = n;
        fed++;
    }
    if ((max_packets <= 0 || fed < max_packets) && r < 0 && !send_err) {
        send_err = 1;
        snprintf(send_err_msg, sizeof send_err_msg, "webm parse error at packet %d", fed);
    }
    int eos_ret = 0;
    if (!send_err) {
        eos_ret = movie_dec_send(d, NULL, 0, 0, false, true, on_frame, &ctx);
        if (eos_ret < 0) {
            send_err = 1;
            snprintf(send_err_msg, sizeof send_err_msg, "eos returned %d", eos_ret);
        }
    }
    int ww = webm_width(w), wh = webm_height(w), wd = (int)(webm_duration_us(w) / 1000);
    webm_close(w);
    movie_dec_destroy(d);

    double avg = ctx.samples ? ctx.luma_sum / (double)ctx.samples : 0.0;
    snprintf(out, out_size,
             "{\"ok\":%s,\"backend\":\"%s\",\"hardware\":%d,\"size\":\"%dx%d\",\"fps\":%d,"
             "\"fed\":%d,\"frames\":%d,\"firstPtsUs\":%lld,\"lastPtsUs\":%lld,"
             "\"avgY\":%.1f,\"minY\":%d,\"maxY\":%d,\"badDims\":%d,"
             "\"lastSendRet\":%d,\"eosRet\":%d,\"error\":\"%s\"}",
             send_err ? "false" : "true", backend, is_hw, ww, wh, fps, fed, ctx.frames,
             (long long)ctx.first_pts, (long long)ctx.last_pts, avg, ctx.min_y, ctx.max_y,
             ctx.bad_dims, last_ret, eos_ret, send_err_msg);
    return send_err ? -1 : 0;
}