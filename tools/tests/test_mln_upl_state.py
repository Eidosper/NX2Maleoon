# -*- coding: utf-8 -*-
"""review2 第二批 #1（b222）单测：MLN 纹理上传 5 态状态机 / 限次重试 / 部分可用 / 重开失败收尾。

从 `mln_vk.c` 原文抽取 `mln_fnv`、`mln_guest_hash_layers`、`mln_linear_track_bytes`、`mln_track_len`、
`mln_upl_result`、`vk_tex_upload_now_ex`（含 `vk_tex_upload_now`/`vk_tex_upload`）、`vk_tex_flush_pending`、
`mln_tex_needs_upload`（不改一字，按固定文本截取），配 mock 的 tegra/Vulkan 桩，用本机 MSVC（或 cc）编译运行。

覆盖：
  1 完整上传（tiled, 3 级 2 层）→ FULL，抄 3 次，layout init 1，再调用不重抄
  2 未支持格式（nvn_format_info NULL）→ UNSUPPORTED，不重试
  3 3 字节格式 0x19 → UNSUPPORTED
  4 缺存储 → NEVER（可再试）
  5 线性（flag 0x10）1 级 → FULL；6 线性 levels=2 → PARTIAL（只拷了 1 级）
  7 层不足（storage 只够 1 层）→ PARTIAL，upl_layers=1
  8 临时分配失败注入（第 2 级，transient #2 失败）→ TEMPORARY、has_content=0、可重试；重试成功 FULL
  9 临时分配失败注入（线性首次分配）→ TEMPORARY、0 拷贝；重试成功
 10 重试上限（恒失败）：第 3 次尝试后 needs_upload=0，再调用不再分配
 11 GPU 已写入（gpu_owned/has_content）后不得重试覆盖
 12 flush_pending：NEVER 的挂起纹理被上传，UNSUPPORTED 的挂起被清掉且不尝试

运行（项目根目录）：
  python -B -m unittest discover -s tools/tests -p "test_mln_upl_state.py" -v
找不到编译器或 Vulkan 头文件时 skip（不算失败）；可用环境变量 NX2M_VK_INCLUDE / VCVARS64 指定。
"""
import os
import shutil
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "backends", "BOTW2MaleoonNative", "overlay", "runtime", "nvn", "mln")
TEGRA = os.path.join(ROOT, "backends", "BOTW2MaleoonNative", "upstream", "runtime", "nvn", "tegra.h")

STUB = r"""
#include <vulkan/vulkan_core.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "tegra.h"

#define LOG(...) ((void)0)
#define VDBG(...) ((void)0)
#define MLN_UPL_NEVER 0
#define MLN_UPL_FULL 1
#define MLN_UPL_PARTIAL 2
#define MLN_UPL_TEMPORARY 3
#define MLN_UPL_UNSUPPORTED 4
#define MLN_UPL_MAX_RETRY 2

typedef struct MlnTexture {
    uint32_t format, flags, target, stride;
    uint64_t storage_addr, storage_size;
    int32_t width, height, depth, layers, levels;
    uint32_t block_height_log2, block_depth_log2;
} MlnTexture;

typedef struct MlnVkTex {
    MlnTexture *src;
    VkImage img;
    uint32_t w, h, layers, levels, d3;
    uint8_t is3d;
    VkFormat fmt, src_fmt;
    uint32_t bc_bpp;
    uint8_t depth, stencil;
    uint8_t has_content;
    uint8_t layout_ok;
    uint8_t upload_tried, upload_pending;
    uint8_t upl_state, upl_retry;
    uint16_t upl_levels, upl_layers;
    uint8_t linear_up;
    uint32_t up_row, up_pitch, up_hb, up_layers, up_stride;
    uint64_t upload_bytes, track_bytes;
    uint64_t data_hash;
    uint32_t wgen;
    uint8_t gpu_owned;
} MlnVkTex;

typedef struct { VkBuffer buf; uint64_t off; void *ptr; } VkSpan;

static MlnVkTex g_tex[8];
static MlnTexture tex[8];
static uint32_t g_ntex;
static uint32_t g_tex_uploads, g_tex_skip_fmt, g_tex_skip_size, g_tex_upload_fail, g_texskip_log, g_bcdecodes;
static int g_rendering;
#define vk_rendering_active() g_rendering
#define vk_cmd() VK_NULL_HANDLE
#define vk_full_barrier(...) ((void)0)

static const FormatInfo g_fmt = { 4, 1, 1, FMT_COLOR, "mock" };
const FormatInfo *nvn_format_info(uint32_t f) {
    if (f == 0x25 || f == 0x19) return &g_fmt;
    return NULL;
}
void tegra_layout_init(TexLayout *t) { (void)t; }
uint32_t tegra_default_block_height_log2(uint32_t h) { (void)h; return 0; }
static uint32_t lv_dim(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
LevelLayout tegra_level(const TexLayout *t, uint32_t lv) {
    LevelLayout l;
    memset(&l, 0, sizeof l);
    uint32_t bw = t->fmt->bw ? t->fmt->bw : 1, bh = t->fmt->bh ? t->fmt->bh : 1;
    uint32_t d0 = t->depth ? t->depth : 1;
    l.w = lv_dim(t->width, lv); l.h = lv_dim(t->height, lv); l.d = lv_dim(d0, lv);
    l.wb = (l.w + bw - 1) / bw; l.hb = (l.h + bh - 1) / bh;
    uint64_t off = 0;
    for (uint32_t i = 0; i < lv; i++) {
        lv_dim(t->width, i); lv_dim(t->height, i); lv_dim(d0, i);
        uint32_t w = lv_dim(t->width, i), h = lv_dim(t->height, i), d = lv_dim(d0, i);
        off += (uint64_t)((w + bw - 1) / bw) * ((h + bh - 1) / bh) * d * t->fmt->bpb;
    }
    l.offset = off;
    return l;
}
uint64_t tegra_layer_size(const TexLayout *t) {
    uint64_t s = 0;
    uint32_t bw = t->fmt->bw ? t->fmt->bw : 1, bh = t->fmt->bh ? t->fmt->bh : 1;
    for (uint32_t i = 0; i < t->levels; i++) {
        LevelLayout l = tegra_level(t, i);
        s += (uint64_t)l.wb * l.hb * (l.d ? l.d : 1) * t->fmt->bpb;
    }
    (void)bw; (void)bh;
    return s;
}
void tegra_deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                     uint32_t a, uint32_t b) {
    (void)a; (void)b;
    memcpy(dst, src, (size_t)wb * hb * (d ? d : 1) * bpb);
}
void tegra_swizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                   uint32_t a, uint32_t b) { (void)src; (void)dst; (void)wb; (void)hb; (void)d; (void)bpb; (void)a; (void)b; }

static uint8_t g_tbuf[1 << 20];
static int trans_calls, trans_fail_at;  /* 1-based; -1 = always fail */
VkSpan vk_transient(uint64_t size, uint64_t align) {
    (void)size; (void)align;
    trans_calls++;
    if (trans_fail_at == -1 || (trans_fail_at > 0 && trans_calls == trans_fail_at)) {
        VkSpan z; memset(&z, 0, sizeof z); return z;
    }
    VkSpan s;
    s.buf = (VkBuffer)(uintptr_t)0x55; s.off = 0; s.ptr = g_tbuf;
    return s;
}

static int init_calls;
static VkImage init_imgs[8];
static void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp) {
    (void)cb; (void)asp;
    if (init_calls < 8) init_imgs[init_calls] = img;
    init_calls++;
}

typedef struct { int mip, layers; unsigned w, h; } CopyRec;
static int copy_calls;
static CopyRec copies[64];
static void vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n,
                                   const VkBufferImageCopy *reg) {
    (void)cb; (void)b; (void)i; (void)l; (void)n;
    if (copy_calls < 64) {
        copies[copy_calls].mip = (int)reg->imageSubresource.mipLevel;
        copies[copy_calls].layers = (int)reg->imageSubresource.layerCount;
        copies[copy_calls].w = reg->imageExtent.width;
        copies[copy_calls].h = reg->imageExtent.height;
    }
    copy_calls++;
}

static int vk_pages_changed(uint64_t a, uint64_t sz, uint32_t since, uint32_t *now) {
    (void)a; (void)sz; (void)since;
    *now = 1;
    return 0;
}
static int mln_twatch_hit(uint64_t a, int *w) { (void)a; (void)w; return 0; }
static void mln_tex_dump_bin(const uint8_t *dst, uint32_t w, uint32_t h, uint32_t fmt, uint64_t lb, uint32_t ly) {
    (void)dst; (void)w; (void)h; (void)fmt; (void)lb; (void)ly;
}
static void mln_bc_decode(VkFormat bc, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bs, uint8_t *out,
                          uint32_t bpp) { (void)bc; (void)blocks; (void)wb; (void)hb; (void)bs; (void)out; (void)bpp; }
"""

MAIN = r"""
static int failures;
static void check(int ok, const char *name, const char *what, unsigned got, unsigned want) {
    if (!ok) { printf("FAIL %s: %s got %u want %u\n", name, what, got, want); failures++; }
}

static uint8_t g_store[8][1 << 16];

static void reset_all(void) {
    memset(g_tex, 0, sizeof g_tex);
    memset(tex, 0, sizeof tex);
    trans_calls = 0; trans_fail_at = 0; copy_calls = 0; init_calls = 0;
    g_ntex = 0; g_rendering = 0; g_tex_uploads = g_tex_skip_fmt = g_tex_skip_size = g_tex_upload_fail = g_texskip_log = 0;
    g_bcdecodes = 0;
    memset(copies, 0, sizeof copies);
    memset(init_imgs, 0, sizeof init_imgs);
}

/* t->storage_size: 0 = derive from a full layout (tegra_layer_size * layers) */
static void mk(int i, uint32_t w, uint32_t h, uint32_t layers, uint32_t levels, uint32_t flags, uint64_t storage) {
    MlnTexture *t = &tex[i];
    memset(t, 0, sizeof *t);
    t->format = 0x25; t->flags = flags; t->width = (int32_t)w; t->height = (int32_t)h; t->depth = 1;
    t->layers = (int32_t)layers; t->levels = (int32_t)levels;
    t->storage_addr = (uint64_t)(uintptr_t)g_store[i];
    t->storage_size = storage;
    MlnVkTex *e = &g_tex[i];
    memset(e, 0, sizeof *e);
    e->src = t; e->w = w; e->h = h; e->layers = layers; e->levels = levels; e->d3 = 1;
    e->img = (VkImage)(uintptr_t)(0x9000 + i);
}

static uint64_t full_size(uint32_t w, uint32_t h, uint32_t layers, uint32_t levels) {
    TexLayout tl; memset(&tl, 0, sizeof tl);
    tl.width = w; tl.height = h; tl.layers = layers; tl.levels = levels; tl.fmt = &g_fmt;
    return tegra_layer_size(&tl) * layers;
}

static void t_full_tiled(void) {
    reset_all();
    mk(0, 8, 8, 2, 3, 0, full_size(8, 8, 2, 3));
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_FULL, "full tiled", "state FULL", e->upl_state, MLN_UPL_FULL);
    check(e->upl_levels == 3 && e->upl_layers == 2, "full tiled", "levels", e->upl_levels, 3);
    check(e->has_content == 1 && e->upload_tried == 1 && e->upload_pending == 0, "full tiled", "flags", e->has_content, 1);
    check(init_calls == 1 && init_imgs[0] == e->img, "full tiled", "layout init once", (unsigned)init_calls, 1);
    check(copy_calls == 3, "full tiled", "copies", (unsigned)copy_calls, 3);
    check(copies[0].mip == 0 && copies[0].layers == 2 && copies[0].w == 8, "full tiled", "copy0", (unsigned)copies[0].mip, 0);
    check(copies[1].mip == 1 && copies[1].w == 4 && copies[2].mip == 2 && copies[2].w == 2, "full tiled", "mip sizes",
          (unsigned)copies[2].w, 2);
    check(g_tex_uploads == 1, "full tiled", "uploads", (unsigned)g_tex_uploads, 1);
    check(mln_tex_needs_upload(e) == 0, "full tiled", "no more upload", 0, 0);
    vk_tex_upload(e);
    check(copy_calls == 3 && trans_calls == 3, "full tiled", "re-call does nothing", (unsigned)copy_calls, 3);
}

static void t_unsupported(void) {
    reset_all();
    mk(0, 8, 8, 1, 2, 0, full_size(8, 8, 1, 2));
    tex[0].format = 0x77;  /* nvn_format_info -> NULL */
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_UNSUPPORTED, "unsup fmt", "state", e->upl_state, MLN_UPL_UNSUPPORTED);
    check(copy_calls == 0 && e->has_content == 0, "unsup fmt", "no copy", (unsigned)copy_calls, 0);
    check(mln_tex_needs_upload(e) == 0, "unsup fmt", "no retry", 0, 0);
    vk_tex_upload(e);
    check(trans_calls == 0 && copy_calls == 0, "unsup fmt", "re-call no attempt", (unsigned)trans_calls, 0);
    /* 3-byte expanded format */
    reset_all();
    mk(0, 8, 8, 1, 1, 0, full_size(8, 8, 1, 1));
    tex[0].format = 0x19;
    vk_tex_upload(&g_tex[0]);
    check(g_tex[0].upl_state == MLN_UPL_UNSUPPORTED && g_tex_skip_fmt == 1, "unsup 0x19", "state",
          g_tex[0].upl_state, MLN_UPL_UNSUPPORTED);
}

static void t_never(void) {
    reset_all();
    mk(0, 8, 8, 1, 1, 0, 0);  /* no storage */
    vk_tex_upload(&g_tex[0]);
    check(g_tex[0].upl_state == MLN_UPL_NEVER, "no storage", "state NEVER", g_tex[0].upl_state, MLN_UPL_NEVER);
    check(copy_calls == 0 && g_tex[0].has_content == 0, "no storage", "no copy", (unsigned)copy_calls, 0);
    check(mln_tex_needs_upload(&g_tex[0]) == 1, "no storage", "may try later", 1, 1);
}

static void t_linear(void) {
    reset_all();
    mk(0, 8, 4, 1, 1, 0x10, 1 << 16);
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_FULL && e->upl_levels == 1 && e->upl_layers == 1, "linear full", "state",
          e->upl_state, MLN_UPL_FULL);
    check(copy_calls == 1 && e->has_content == 1 && init_calls == 1, "linear full", "one copy", (unsigned)copy_calls, 1);
    /* levels = 2 on the level-0-only linear path = partial */
    reset_all();
    mk(0, 8, 4, 1, 2, 0x10, 1 << 16);
    vk_tex_upload(&g_tex[0]);
    e = &g_tex[0];
    check(e->upl_state == MLN_UPL_PARTIAL && e->upl_levels == 1 && e->upl_layers == 1, "linear partial", "state",
          e->upl_state, MLN_UPL_PARTIAL);
    check(e->has_content == 1 && mln_tex_needs_upload(e) == 0, "linear partial", "usable, no retry", e->has_content, 1);
    /* vk_tex_upload_now (refresh path) keeps working on a FULL linear texture */
    reset_all();
    mk(0, 8, 4, 1, 1, 0x10, 1 << 16);
    vk_tex_upload(&g_tex[0]);
    int c0 = copy_calls;
    vk_tex_upload_now(&g_tex[0]);
    check(copy_calls == c0 + 1 && g_tex[0].upl_state == MLN_UPL_FULL, "linear refresh", "re-copy", (unsigned)copy_calls, c0 + 1);
}

/* b223 (review3): row-pitched linear upload checks the readable guest storage BEFORE copying.
   row 16 B, pitch 32 B, 4 rows -> span 112 B; storage 64 B -> rows 0..1 copied, rows 2..3 zeroed, track 64 B. */
static void t_linear_short_storage(void) {
    reset_all();
    memset(g_store[0], 0xAB, 1 << 16);
    memset(g_tbuf, 0xEE, sizeof g_tbuf);
    mk(0, 4, 4, 1, 1, 0x10, 64);  /* 4x4 RGBA8: row 16 B, 4 rows */
    tex[0].stride = 32;
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_FULL, "lin short", "state", e->upl_state, MLN_UPL_FULL);
    check(e->track_bytes == 64, "lin short", "track = readable span", (unsigned)e->track_bytes, 64);
    check(e->up_pitch == 32 && e->up_row == 16 && e->up_hb == 4, "lin short", "pitch kept", (unsigned)e->up_pitch, 32);
    check(e->upload_bytes == 64, "lin short", "packed upload bytes", (unsigned)e->upload_bytes, 64);
    check(memcmp(g_tbuf, g_store[0], 16) == 0, "lin short", "row0 copied", 0, 0);
    check(memcmp(g_tbuf + 16, g_store[0] + 32, 16) == 0, "lin short", "row1 copied", 0, 0);
    int z = 1;
    for (int i = 32; i < 64; i++) if (g_tbuf[i] != 0) z = 0;
    check(z, "lin short", "rows 2..3 zeroed", (unsigned)z, 1);
}

/* full readable storage: span 112 B tracked, all 4 rows packed from pitch 32 (only the 64 data bytes written) */
static void t_linear_span_full(void) {
    reset_all();
    memset(g_store[0], 0x5A, 1 << 16);
    memset(g_tbuf, 0xEE, sizeof g_tbuf);
    mk(0, 4, 4, 1, 1, 0x10, 1 << 16);
    tex[0].stride = 32;
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->track_bytes == 112, "lin span", "track = 112", (unsigned)e->track_bytes, 112);
    check(memcmp(g_tbuf + 48, g_store[0] + 96, 16) == 0, "lin span", "last row from +96", 0, 0);
    check(g_tbuf[64] == 0xEE, "lin span", "dst beyond packed rows untouched", g_tbuf[64], 0xEE);
}

static void t_partial_layers(void) {
    reset_all();
    uint64_t one = full_size(8, 8, 3, 2) / 3;
    mk(0, 8, 8, 3, 2, 0, one);  /* only one of three layers fits */
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_PARTIAL && e->upl_layers == 1 && e->upl_levels == 2, "partial layers", "state",
          e->upl_state, MLN_UPL_PARTIAL);
    check(e->has_content == 1 && mln_tex_needs_upload(e) == 0, "partial layers", "usable", e->has_content, 1);
    check(copy_calls == 2 && copies[0].layers == 1 && copies[1].layers == 1, "partial layers", "2 copies x1 layer",
          (unsigned)copies[1].layers, 1);
    check(g_tex_skip_size == 0 && g_texskip_log == 1, "partial layers", "texskip-partial logged", (unsigned)g_texskip_log, 1);
}

/* 故障注入 1：第 2 级（transient #2）分配失败 -> TEMPORARY，无 has_content，重试成功 FULL */
static void t_inject_level2(void) {
    reset_all();
    mk(0, 8, 8, 1, 3, 0, full_size(8, 8, 1, 3));
    trans_fail_at = 2;
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_TEMPORARY, "inject lv2", "state TEMPORARY", e->upl_state, MLN_UPL_TEMPORARY);
    check(e->has_content == 0, "inject lv2", "no has_content", e->has_content, 0);
    check(e->upload_tried == 1 && e->upload_pending == 0 && e->upl_retry == 0, "inject lv2", "tried flags",
          (unsigned)e->upl_retry, 0);
    check(copy_calls == 1 && init_calls == 1, "inject lv2", "lv0 copied before fail", (unsigned)copy_calls, 1);
    check(g_tex_upload_fail == 1 && g_tex_uploads == 0, "inject lv2", "fail counter", (unsigned)g_tex_upload_fail, 1);
    check(mln_tex_needs_upload(e) == 1, "inject lv2", "retry allowed", 1, 1);
    /* retry succeeds */
    trans_fail_at = 0;
    vk_tex_upload(e);
    check(e->upl_state == MLN_UPL_FULL && e->upl_levels == 3 && e->upl_retry == 1, "inject lv2", "retry FULL",
          e->upl_state, MLN_UPL_FULL);
    check(e->has_content == 1 && copy_calls == 4 && init_calls == 2, "inject lv2", "recopied all", (unsigned)copy_calls, 4);
    check(g_tex_uploads == 1, "inject lv2", "uploads counted once", (unsigned)g_tex_uploads, 1);
    check(mln_tex_needs_upload(e) == 0, "inject lv2", "done", 0, 0);
}

/* 故障注入 2：线性路径首次临时分配失败 -> TEMPORARY，0 拷贝；重试成功 */
static void t_inject_linear_first(void) {
    reset_all();
    mk(0, 8, 4, 1, 1, 0x10, 1 << 16);
    trans_fail_at = 1;
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_TEMPORARY && copy_calls == 0 && init_calls == 0 && e->has_content == 0,
          "inject lin", "TEMPORARY no copy", e->upl_state, MLN_UPL_TEMPORARY);
    check(mln_tex_needs_upload(e) == 1, "inject lin", "retry allowed", 1, 1);
    trans_fail_at = 0;
    vk_tex_upload(e);
    check(e->upl_state == MLN_UPL_FULL && copy_calls == 1 && init_calls == 1 && e->has_content == 1,
          "inject lin", "retry ok", e->upl_state, MLN_UPL_FULL);
    check(e->upl_retry == 1, "inject lin", "one retry spent", e->upl_retry, 1);
}

/* 重试上限：恒失败 -> 1 次初始 + MLN_UPL_MAX_RETRY 次重试后停手 */
static void t_retry_limit(void) {
    reset_all();
    mk(0, 8, 8, 1, 2, 0, full_size(8, 8, 1, 2));
    trans_fail_at = -1;
    vk_tex_upload(&g_tex[0]);
    check(g_tex[0].upl_state == MLN_UPL_TEMPORARY && g_tex[0].upl_retry == 0, "retry limit", "first fail",
          g_tex[0].upl_state, MLN_UPL_TEMPORARY);
    vk_tex_upload(&g_tex[0]);
    check(g_tex[0].upl_retry == 1 && mln_tex_needs_upload(&g_tex[0]) == 1, "retry limit", "retry 1", g_tex[0].upl_retry, 1);
    vk_tex_upload(&g_tex[0]);
    check(g_tex[0].upl_retry == MLN_UPL_MAX_RETRY, "retry limit", "retry 2", g_tex[0].upl_retry, MLN_UPL_MAX_RETRY);
    check(mln_tex_needs_upload(&g_tex[0]) == 0, "retry limit", "exhausted", 0, 0);
    int tc = trans_calls;
    vk_tex_upload(&g_tex[0]);
    vk_tex_upload(&g_tex[0]);
    check(trans_calls == tc, "retry limit", "no attempt after cap", (unsigned)trans_calls, (unsigned)tc);
    check(g_tex_upload_fail == MLN_UPL_MAX_RETRY + 1, "retry limit", "attempts", (unsigned)g_tex_upload_fail,
          MLN_UPL_MAX_RETRY + 1);
}

/* 已有 GPU 写入（gpu_owned / has_content）的镜像不可被重试覆盖 */
static void t_no_retry_over_gpu(void) {
    reset_all();
    mk(0, 8, 8, 1, 3, 0, full_size(8, 8, 1, 3));
    trans_fail_at = 2;
    vk_tex_upload(&g_tex[0]);
    MlnVkTex *e = &g_tex[0];
    check(e->upl_state == MLN_UPL_TEMPORARY, "no gpu over", "TEMPORARY", e->upl_state, MLN_UPL_TEMPORARY);
    int tc = trans_calls, c0 = copy_calls;
    e->gpu_owned = 1; e->has_content = 1;  /* the GPU rendered into the image */
    check(mln_tex_needs_upload(e) == 0, "no gpu over", "blocked by gpu content", 0, 0);
    trans_fail_at = 0;
    vk_tex_upload(e);
    check(trans_calls == tc && copy_calls == c0 && e->upl_retry == 0 && e->upl_state == MLN_UPL_TEMPORARY,
          "no gpu over", "retry refused", (unsigned)trans_calls, (unsigned)tc);
    check(e->has_content == 1 && e->gpu_owned == 1, "no gpu over", "image untouched", e->gpu_owned, 1);
}

static void t_flush_pending(void) {
    reset_all();
    g_ntex = 2;
    mk(0, 8, 4, 1, 1, 0x10, 1 << 16);
    g_tex[0].upload_pending = 1;
    mk(1, 8, 4, 1, 1, 0x10, 1 << 16);
    tex[1].format = 0x77;
    g_tex[1].upl_state = MLN_UPL_UNSUPPORTED;
    g_tex[1].upload_tried = 1;
    g_tex[1].upload_pending = 1;
    vk_tex_flush_pending();
    check(g_tex[0].upl_state == MLN_UPL_FULL && g_tex[0].upload_pending == 0, "flush", "never -> uploaded",
          g_tex[0].upl_state, MLN_UPL_FULL);
    check(g_tex[1].upload_pending == 0 && g_tex[1].upl_state == MLN_UPL_UNSUPPORTED, "flush", "unsup pending cleared",
          g_tex[1].upload_pending, 0);
    check(copy_calls == 1, "flush", "only tex0 copied", (unsigned)copy_calls, 1);
    g_rendering = 1;
    g_tex[0].upload_pending = 1;
    vk_tex_flush_pending();
    check(g_tex[0].upload_pending == 1 && copy_calls == 1, "flush", "deferred while rendering",
          g_tex[0].upload_pending, 1);
}

int main(void) {
    t_full_tiled();
    t_unsupported();
    t_never();
    t_linear();
    t_linear_span_full();
    t_linear_short_storage();
    t_partial_layers();
    t_inject_level2();
    t_inject_linear_first();
    t_retry_limit();
    t_no_retry_over_gpu();
    t_flush_pending();
    if (failures) { printf("upl-state: %d failure(s)\n", failures); return 1; }
    printf("upl-state: all trials PASS\n");
    return 0;
}
"""


def find_vk_include():
    cands = [os.environ.get("NX2M_VK_INCLUDE"),
             r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native\sysroot\usr\include",
             "/usr/include"]
    for c in cands:
        if c and os.path.isfile(os.path.join(c, "vulkan", "vulkan_core.h")):
            return c
    return None


def find_vcvars():
    c = os.environ.get("VCVARS64")
    if c and os.path.isfile(c):
        return c
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if os.path.isfile(vswhere):
        try:
            out = subprocess.run([vswhere, "-latest", "-products", "*", "-property", "installationPath"],
                                 capture_output=True, text=True, timeout=30).stdout.strip()
        except Exception:
            out = ""
        for line in out.splitlines():
            b = os.path.join(line.strip(), "VC", "Auxiliary", "Build", "vcvars64.bat")
            if os.path.isfile(b):
                return b
    return None


class UplStateTest(unittest.TestCase):
    def test_upl_state_mock(self):
        vk_inc = find_vk_include()
        if not vk_inc:
            self.skipTest("no Vulkan headers (set NX2M_VK_INCLUDE)")
        if os.name == "nt" and not find_vcvars():
            self.skipTest("no MSVC vcvars64 (set VCVARS64)")
        src = os.path.join(SRC, "mln_vk.c")
        with open(src, encoding="utf-8") as f:
            text = f.read()

        def body(start, end="\n}\n"):
            i = text.index(start)
            return text[i:text.index(end, i)] + "\n}\n"

        try:
            parts = []
            parts.append(body("static uint64_t mln_fnv(uint64_t h, const void *p, size_t n) {"))
            parts.append(body("static uint64_t mln_guest_hash_layers(const MlnTexture *t, uint32_t lsize, uint32_t use_layers) {"))
            parts.append(body("static inline uint64_t mln_linear_track_bytes(uint64_t row, uint64_t pitch, uint32_t hb) {"))
            li = text.index("static inline uint64_t mln_track_len(const MlnVkTex *e)")
            parts.append(text[li:text.index("\n", li) + 1])
            parts.append(body("static int mln_upl_result(MlnVkTex *e, int reload, int state, uint32_t lv, uint32_t ly) {"))
            parts.append(body("static int mln_tex_needs_upload(const MlnVkTex *e) {"))
            ui = text.index("static int vk_tex_upload_now_ex(MlnVkTex *e, int reload) {")
            uj = text.index("// b96: dynamic (CPU-written) texture refresh.", ui)
            parts.append(text[ui:uj])
            parts.append(body("static void vk_tex_flush_pending(void) {"))
        except ValueError as e:
            self.skipTest("mln_vk.c text anchors changed - update test_mln_upl_state.py: %s" % e)

        with tempfile.TemporaryDirectory(prefix="nx2m-upl-") as t:
            for d in ("vulkan", "vk_video"):
                sd = os.path.join(vk_inc, d)
                if os.path.isdir(sd):
                    os.makedirs(os.path.join(t, d), exist_ok=True)
                    for fn in os.listdir(sd):
                        if fn.endswith(".h"):
                            shutil.copyfile(os.path.join(sd, fn), os.path.join(t, d, fn))
            shutil.copyfile(TEGRA, os.path.join(t, "tegra.h"))
            with open(os.path.join(t, "upl.c"), "w", encoding="utf-8") as f:
                f.write(STUB + "\n" + "\n".join(parts) + "\n" + MAIN)
            if os.name == "nt":
                bat = os.path.join(t, "run.cmd")
                with open(bat, "w", encoding="utf-8") as f:
                    f.write('@call "%s" >nul\r\n@cd /d "%s"\r\n@cl /nologo /utf-8 /std:c11 /Od /I. /Fe:upl.exe upl.c\r\n@if errorlevel 1 exit /b 1\r\n@upl.exe\r\n'
                            % (find_vcvars(), t))
                r = subprocess.run(["cmd", "/c", bat], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=180)
            else:
                r = subprocess.run("cc -std=c11 -O0 -I. -o upl upl.c && ./upl", shell=True, cwd=t,
                                   capture_output=True, text=True, timeout=180)
            out = (r.stdout or "") + (r.stderr or "")
            self.assertEqual(r.returncode, 0, "upl mock failed:\n" + out[-4000:])
            self.assertIn("upl-state: all trials PASS", out, out[-3000:])


if __name__ == "__main__":
    unittest.main(verbosity=2)