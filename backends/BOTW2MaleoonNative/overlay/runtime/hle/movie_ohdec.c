#include "movie_ohdec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"

#if defined(__OHOS__)
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcapability.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_averrors.h>
#include <multimedia/player_framework/native_avformat.h>
#endif

#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>

#define OH_MAX_PTS_FIFO 64

struct MovieDec {
    int width;
    int height;
    int fps;
    int stride;
    bool hw;
    bool plat_hw;
    char backend[80];
    char hw_name[64];

#if defined(__OHOS__)
    OH_AVCodec *codec;
    bool desc_ready;
    int desc_stride;
    int desc_slice_h;
    int desc_pic_w;
    int desc_pic_h;
    bool saw_eos_output;
    bool warned_format;
    int64_t pts_fifo[OH_MAX_PTS_FIFO];
    int pts_head;
    int pts_tail;
    int pts_count;
#endif

    vpx_codec_ctx_t vpx;
    bool vpx_ok;
};

static int aligned_stride(int w) {
    return (w + 255) & ~255;
}

static void make_frame(MovieDec *d, int width, int height, const uint8_t *y_src, int y_stride,
                       const uint8_t *uv_src, int uv_stride, int64_t pts, MovieFrameFn fn,
                       void *ctx) {
    int stride = d->stride;
    int uv_off = stride * ((height + 15) & ~15);
    size_t total = (size_t)uv_off + (size_t)stride * (size_t)((height + 1) / 2);
    uint8_t *dst = malloc(total);
    if (!dst) return;
    for (int y = 0; y < height; y++)
        memcpy(dst + (size_t)y * stride, y_src + (size_t)y * y_stride, (size_t)width);
    int cw = width;
    uint8_t *duv = dst + uv_off;
    for (int y = 0; y < height / 2; y++)
        memcpy(duv + (size_t)y * stride, uv_src + (size_t)y * uv_stride, (size_t)cw);
    MovieFrame f;
    f.nv12 = dst;
    f.width = width;
    f.height = height;
    f.stride = stride;
    f.pts = pts;
    fn(ctx, &f);
}

/* ------------------------------------------------------------------------- */
/* libvpx software fallback                                                  */
/* ------------------------------------------------------------------------- */

static int vpx_send(MovieDec *d, const uint8_t *data, size_t size, int64_t pts, bool eos,
                    MovieFrameFn fn, void *ctx) {
    int emitted = 0;
    if (eos) {
        vpx_codec_decode(&d->vpx, NULL, 0, NULL, 0);
    } else {
        vpx_codec_err_t r = vpx_codec_decode(&d->vpx, data, (unsigned int)size, NULL, 0);
        if (r != VPX_CODEC_OK && r != VPX_CODEC_CORRUPT_FRAME) {
            LOG("[movie] vpx decode error: %s\n", vpx_codec_error(&d->vpx));
            return -1;
        }
    }
    vpx_codec_iter_t it = NULL;
    for (;;) {
        vpx_image_t *img = vpx_codec_get_frame(&d->vpx, &it);
        if (!img) break;
        if (img->fmt != VPX_IMG_FMT_I420 && img->fmt != VPX_IMG_FMT_YV12) {
            LOG("[movie] vpx unsupported output fmt %d\n", (int)img->fmt);
            continue;
        }
        const uint8_t *ys = img->planes[VPX_PLANE_Y];
        const uint8_t *us = img->planes[VPX_PLANE_V];
        const uint8_t *vs = img->planes[VPX_PLANE_U];
        if (img->fmt == VPX_IMG_FMT_I420) {
            us = img->planes[VPX_PLANE_U];
            vs = img->planes[VPX_PLANE_V];
        }
        int w = (int)img->d_w, h = (int)img->d_h;
        if (w != d->width || h != d->height) {
            w = d->width;
            h = d->height;
        }
        int stride = d->stride;
        int uv_off = stride * ((h + 15) & ~15);
        size_t total = (size_t)uv_off + (size_t)stride * (size_t)((h + 1) / 2);
        uint8_t *dst = malloc(total);
        if (!dst) continue;
        for (int y = 0; y < h; y++)
            memcpy(dst + (size_t)y * stride, ys + (size_t)y * img->stride[0], (size_t)w);
        uint8_t *duv = dst + uv_off;
        int cw = w / 2, ch = h / 2;
        for (int y = 0; y < ch; y++) {
            const uint8_t *u = us + (size_t)y * img->stride[1];
            const uint8_t *v = vs + (size_t)y * img->stride[1];
            uint8_t *row = duv + (size_t)y * stride;
            for (int x = 0; x < cw; x++) {
                row[2 * x] = u[x];
                row[2 * x + 1] = v[x];
            }
        }
        MovieFrame f;
        f.nv12 = dst;
        f.width = w;
        f.height = h;
        f.stride = stride;
        f.pts = pts;
        fn(ctx, &f);
        emitted++;
    }
    return emitted;
}

static bool vpx_init(MovieDec *d, char *err, size_t err_size) {
    vpx_codec_dec_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.threads = 4;
    cfg.w = (unsigned int)d->width;
    cfg.h = (unsigned int)d->height;
    vpx_codec_err_t r = vpx_codec_dec_init(&d->vpx, vpx_codec_vp9_dx(), &cfg, 0);
    if (r != VPX_CODEC_OK) {
        snprintf(err, err_size, "libvpx init failed: %s", vpx_codec_error_detail(&d->vpx));
        return false;
    }
    d->vpx_ok = true;
    return true;
}

/* ------------------------------------------------------------------------- */
/* HarmonyOS OH_VideoDecoder (synchronous buffer mode)                       */
/* ------------------------------------------------------------------------- */

#if defined(__OHOS__)

static void oh_push_pts(MovieDec *d, int64_t pts) {
    if (d->pts_count >= OH_MAX_PTS_FIFO) {
        d->pts_head = (d->pts_head + 1) % OH_MAX_PTS_FIFO;
        d->pts_count--;
    }
    d->pts_fifo[d->pts_tail] = pts;
    d->pts_tail = (d->pts_tail + 1) % OH_MAX_PTS_FIFO;
    d->pts_count++;
}

static int64_t oh_pop_pts(MovieDec *d, int64_t fallback) {
    if (d->pts_count <= 0) return fallback;
    int64_t p = d->pts_fifo[d->pts_head];
    d->pts_head = (d->pts_head + 1) % OH_MAX_PTS_FIFO;
    d->pts_count--;
    return p;
}

static void oh_refresh_desc(MovieDec *d) {
    OH_AVFormat *desc = OH_VideoDecoder_GetOutputDescription(d->codec);
    if (!desc) return;
    int32_t v;
    int32_t stride = d->width, slice_h = d->height, pic_w = d->width, pic_h = d->height;
    int32_t fmt = AV_PIXEL_FORMAT_NV12;
    if (OH_AVFormat_GetIntValue(desc, OH_MD_KEY_VIDEO_STRIDE, &v)) stride = v;
    if (OH_AVFormat_GetIntValue(desc, OH_MD_KEY_VIDEO_SLICE_HEIGHT, &v)) slice_h = v;
    if (OH_AVFormat_GetIntValue(desc, OH_MD_KEY_VIDEO_PIC_WIDTH, &v)) pic_w = v;
    if (OH_AVFormat_GetIntValue(desc, OH_MD_KEY_VIDEO_PIC_HEIGHT, &v)) pic_h = v;
    if (OH_AVFormat_GetIntValue(desc, OH_MD_KEY_PIXEL_FORMAT, &v)) fmt = v;
    if (stride < d->width) stride = d->width;
    if (slice_h < d->height) slice_h = d->height;
    if (pic_w <= 0 || pic_w > stride) pic_w = d->width;
    if (pic_h <= 0 || pic_h > slice_h) pic_h = d->height;
    d->desc_stride = stride;
    d->desc_slice_h = slice_h;
    d->desc_pic_w = pic_w;
    d->desc_pic_h = pic_h;
    d->desc_ready = true;
    if (fmt != AV_PIXEL_FORMAT_NV12 && !d->warned_format) {
        LOG("[movie] OHOS decoder output pixel format is %d (requested NV12=%d)\n", (int)fmt,
            (int)AV_PIXEL_FORMAT_NV12);
        d->warned_format = true;
    }
    OH_AVFormat_Destroy(desc);
}

static int oh_drain(MovieDec *d, MovieFrameFn fn, void *ctx, int64_t first_wait_us,
                    bool *saw_eos) {
    int emitted = 0;
    int64_t wait = first_wait_us;
    for (int guard = 0; guard < 64; guard++) {
        uint32_t idx = 0;
        OH_AVErrCode ret = OH_VideoDecoder_QueryOutputBuffer(d->codec, &idx, wait);
        wait = 0;
        if (ret == AV_ERR_STREAM_CHANGED) {
            oh_refresh_desc(d);
            continue;
        }
        if (ret != AV_ERR_OK) break;
        OH_AVBuffer *buf = OH_VideoDecoder_GetOutputBuffer(d->codec, idx);
        if (!buf) {
            OH_VideoDecoder_FreeOutputBuffer(d->codec, idx);
            break;
        }
        OH_AVCodecBufferAttr attr;
        memset(&attr, 0, sizeof attr);
        OH_AVBuffer_GetBufferAttr(buf, &attr);
        if (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) {
            if (saw_eos) *saw_eos = true;
            d->saw_eos_output = true;
            OH_VideoDecoder_FreeOutputBuffer(d->codec, idx);
            break;
        }
        if (!d->desc_ready) oh_refresh_desc(d);
        uint8_t *src = OH_AVBuffer_GetAddr(buf);
        int pic_w = d->desc_ready ? d->desc_pic_w : d->width;
        int pic_h = d->desc_ready ? d->desc_pic_h : d->height;
        int src_stride = d->desc_ready ? d->desc_stride : d->width;
        int slice_h = d->desc_ready ? d->desc_slice_h : d->height;
        if (pic_w != d->width || pic_h != d->height) {
            // BOTW movies are constant 1920x1080; keep the stream dimensions
            // advertised to the game, but copy only what is available.
            if (pic_w <= 0 || pic_h <= 0) {
                pic_w = d->width;
                pic_h = d->height;
            }
        }
        int64_t pts = attr.pts;
        if (pts < 0) pts = oh_pop_pts(d, 0);
        else (void)oh_pop_pts(d, 0);
        if (src && pic_w > 0 && pic_h > 0) {
            const uint8_t *uv = src + (size_t)src_stride * (size_t)slice_h;
            make_frame(d, d->width, d->height, src, src_stride, uv, src_stride, pts, fn, ctx);
            emitted++;
        }
        OH_VideoDecoder_FreeOutputBuffer(d->codec, idx);
    }
    return emitted;
}

static bool oh_init(MovieDec *d, char *err, size_t err_size) {
    OH_AVCapability *hwcap = NULL;
    OH_AVCapability *swcap = NULL;
    OH_AVCapability *defcap = NULL;
    const char *hw_name = NULL;
    hwcap = OH_AVCodec_GetCapabilityByCategory(OH_AVCODEC_MIMETYPE_VIDEO_VP9, false, HARDWARE);
    if (hwcap) {
        hw_name = OH_AVCapability_GetName(hwcap);
        d->plat_hw = true;
    }
    if (!hw_name) {
        swcap = OH_AVCodec_GetCapabilityByCategory(OH_AVCODEC_MIMETYPE_VIDEO_VP9, false, SOFTWARE);
        if (swcap) {
            hw_name = OH_AVCapability_GetName(swcap);
            d->plat_hw = false;
        }
    }
    if (!hw_name) {
        snprintf(err, err_size, "no platform VP9 decoder capability (hw or sw)");
        LOG("[movie] OHOS: %s\n", err);
        return false;
    }
    snprintf(d->hw_name, sizeof d->hw_name, "%s", hw_name);
    defcap = OH_AVCodec_GetCapability(OH_AVCODEC_MIMETYPE_VIDEO_VP9, false);
    if (defcap) {
        const char *dn = OH_AVCapability_GetName(defcap);
        bool is_hw = OH_AVCapability_IsHardware(defcap);
        LOG("[movie] OHOS VP9 decoder: %s (category=%s), default: %s (hardware=%d)\n",
            hw_name, d->plat_hw ? "hardware" : "software", dn ? dn : "?", (int)is_hw);
    } else {
        LOG("[movie] OHOS VP9 decoder: %s (category=%s)\n",
            hw_name, d->plat_hw ? "hardware" : "software");
    }

    d->codec = OH_VideoDecoder_CreateByName(hw_name);
    if (!d->codec) {
        snprintf(err, err_size, "OH_VideoDecoder_CreateByName(%s) failed", hw_name);
        LOG("[movie] OHOS: %s\n", err);
        return false;
    }
    OH_AVFormat *fmt = OH_AVFormat_Create();
    if (!fmt) {
        snprintf(err, err_size, "OH_AVFormat_Create failed");
        OH_VideoDecoder_Destroy(d->codec);
        d->codec = NULL;
        return false;
    }
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_WIDTH, d->width);
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_HEIGHT, d->height);
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_FRAME_RATE, d->fps > 0 ? d->fps : 30);
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_NV12);
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_ENABLE_SYNC_MODE, 1);
    OH_AVErrCode ret = OH_VideoDecoder_Configure(d->codec, fmt);
    OH_AVFormat_Destroy(fmt);
    if (ret != AV_ERR_OK) {
        snprintf(err, err_size, "OH_VideoDecoder_Configure failed: %d", (int)ret);
        LOG("[movie] OHOS: %s\n", err);
        OH_VideoDecoder_Destroy(d->codec);
        d->codec = NULL;
        return false;
    }
    ret = OH_VideoDecoder_Prepare(d->codec);
    if (ret != AV_ERR_OK) {
        snprintf(err, err_size, "OH_VideoDecoder_Prepare failed: %d", (int)ret);
        LOG("[movie] OHOS: %s\n", err);
        OH_VideoDecoder_Destroy(d->codec);
        d->codec = NULL;
        return false;
    }
    ret = OH_VideoDecoder_Start(d->codec);
    if (ret != AV_ERR_OK) {
        snprintf(err, err_size, "OH_VideoDecoder_Start failed: %d", (int)ret);
        LOG("[movie] OHOS: %s\n", err);
        OH_VideoDecoder_Destroy(d->codec);
        d->codec = NULL;
        return false;
    }
    d->desc_ready = false;
    d->saw_eos_output = false;
    return true;
}

static int oh_send(MovieDec *d, const uint8_t *data, size_t size, int64_t pts, bool keyframe,
                   bool eos, MovieFrameFn fn, void *ctx) {
    uint32_t in_idx = 0;
    OH_AVErrCode ret = AV_ERR_TRY_AGAIN_LATER;
    for (int attempt = 0; attempt < 50; attempt++) {
        ret = OH_VideoDecoder_QueryInputBuffer(d->codec, &in_idx, 1000);
        if (ret == AV_ERR_OK) break;
        if (ret == AV_ERR_TRY_AGAIN_LATER || ret == AV_ERR_TIMEOUT) continue;
        LOG("[movie] OHOS QueryInputBuffer failed: %d\n", (int)ret);
        return -1;
    }
    if (ret != AV_ERR_OK) {
        LOG("[movie] OHOS QueryInputBuffer timeout\n");
        return -1;
    }
    OH_AVBuffer *buf = OH_VideoDecoder_GetInputBuffer(d->codec, in_idx);
    if (!buf) return -1;
    uint8_t *addr = OH_AVBuffer_GetAddr(buf);
    int cap = OH_AVBuffer_GetCapacity(buf);
    if (size && (!addr || (int)size > cap)) {
        LOG("[movie] OHOS input buffer too small: need %zu cap %d\n", size, cap);
        OH_AVCodecBufferAttr attr;
        memset(&attr, 0, sizeof attr);
        attr.flags = AVCODEC_BUFFER_FLAGS_EOS;
        OH_AVBuffer_SetBufferAttr(buf, &attr);
        OH_VideoDecoder_PushInputBuffer(d->codec, in_idx);
        return -1;
    }
    if (size) memcpy(addr, data, size);
    OH_AVCodecBufferAttr attr;
    memset(&attr, 0, sizeof attr);
    attr.offset = 0;
    attr.size = (int32_t)size;
    attr.pts = eos ? 0 : pts;
    attr.flags = AVCODEC_BUFFER_FLAGS_NONE;
    if (keyframe) attr.flags |= AVCODEC_BUFFER_FLAGS_SYNC_FRAME;
    if (eos) attr.flags |= AVCODEC_BUFFER_FLAGS_EOS;
    OH_AVBuffer_SetBufferAttr(buf, &attr);
    ret = OH_VideoDecoder_PushInputBuffer(d->codec, in_idx);
    if (ret != AV_ERR_OK) {
        LOG("[movie] OHOS PushInputBuffer failed: %d\n", (int)ret);
        return -1;
    }
    if (!eos && pts >= 0) oh_push_pts(d, pts);

    int total = 0;
    bool saw_eos = false;
    if (!eos) {
        total += oh_drain(d, fn, ctx, 5000, NULL);
    } else {
        int idle = 0;
        for (int i = 0; i < 500 && !d->saw_eos_output; i++) {
            int n = oh_drain(d, fn, ctx, 3000, &saw_eos);
            if (n < 0) return -1;
            total += n;
            if (saw_eos || d->saw_eos_output) break;
            if (n == 0) {
                if (++idle >= 10) break;
            } else {
                idle = 0;
            }
        }
    }
    return total;
}

static void oh_destroy(MovieDec *d) {
    if (!d->codec) return;
    OH_VideoDecoder_Stop(d->codec);
    OH_VideoDecoder_Destroy(d->codec);
    d->codec = NULL;
}

#endif /* __OHOS__ */

/* ------------------------------------------------------------------------- */
/* Common API                                                                */
/* ------------------------------------------------------------------------- */

MovieDec *movie_dec_create(int width, int height, int fps, bool allow_hw, char *err,
                           size_t err_size) {
    if (err && err_size) err[0] = 0;
    MovieDec *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->width = width;
    d->height = height;
    d->fps = fps > 0 ? fps : 30;
    d->stride = aligned_stride(width);

#if defined(__OHOS__)
    if (allow_hw) {
        char herr[160] = {0};
        if (oh_init(d, herr, sizeof herr)) {
            d->hw = true;
            snprintf(d->backend, sizeof d->backend, "%s (%s)",
                     d->plat_hw ? "OHOS hardware" : "OHOS software", d->hw_name);
            LOG("[movie] decoder: %s\n", d->backend);
            return d;
        }
        LOG("[movie] platform decoder unavailable (%s), falling back to libvpx\n",
            herr[0] ? herr : "unknown");
    } else {
        LOG("[movie] platform decoder disabled by launcher setting, using libvpx\n");
    }
#else
    (void)allow_hw;
#endif

    if (!vpx_init(d, err, err_size)) {
        movie_dec_destroy(d);
        return NULL;
    }
    d->hw = false;
    snprintf(d->backend, sizeof d->backend, "libvpx VP9 software");
    LOG("[movie] decoder: %s\n", d->backend);
    return d;
}

void movie_dec_destroy(MovieDec *d) {
    if (!d) return;
#if defined(__OHOS__)
    oh_destroy(d);
#endif
    if (d->vpx_ok) {
        vpx_codec_destroy(&d->vpx);
        d->vpx_ok = false;
    }
    free(d);
}

bool movie_dec_is_hardware(const MovieDec *d) { return d && d->plat_hw; }

const char *movie_dec_backend_name(const MovieDec *d) { return d ? d->backend : "none"; }

int movie_dec_send(MovieDec *d, const uint8_t *data, size_t size, int64_t pts, bool keyframe,
                   bool eos, MovieFrameFn fn, void *ctx) {
    if (!d) return -1;
#if defined(__OHOS__)
    if (d->hw) return oh_send(d, data, size, pts, keyframe, eos, fn, ctx);
#endif
    (void)keyframe;
    return vpx_send(d, data, size, pts, eos, fn, ctx);
}