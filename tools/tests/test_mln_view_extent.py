# -*- coding: utf-8 -*-
"""B（review2 d8df0be）单测：MLN render target 的 mip/层切片视图尺寸与 renderArea（与 Vulkan 无关的宿主 mock）。

从 `mln_vk.c` 原文抽取 `vk_begin_render` 与 `vk_pass_break_for_upload`（不改一字，按固定文本截取），
配一份 mock 的 Vulkan/钩子桩，用本机 MSVC（或 cc）编译运行。覆盖：
  C0 mip0→1024 / mip2→256 / mip2+深度128→128 / C0 mip0+C1 512→512 / 1025x513 mip2→256x128 /
  1x8 mip3→1x1 / 只有深度 / 末尾空颜色槽 / 越界 mip 回落 0 级 / 切片视图创建失败（不 begin）/
  上传中断重开（LOAD）用同一范围，且 passdump 的 g_pd_w/h/lv/ly 与视图一致。

运行（项目根目录）：
  python -B -m unittest discover -s tools/tests -p "test_mln_view_extent.py" -v
找不到编译器或 Vulkan 头文件时 skip（不算失败）；可用环境变量 NX2M_VK_INCLUDE / VCVARS64 指定。
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "backends", "BOTW2MaleoonNative", "overlay", "runtime", "nvn", "mln")

BRIDGE = r"""#pragma once
#include <stdio.h>
typedef struct Cpu Cpu;
typedef void (*HostFn)(void);
#define LOG(...) fprintf(stderr, __VA_ARGS__)
"""

STUB = r"""
#include "nvn/mln/mln_lower.h"
#include <vulkan/vulkan_core.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_hook_begin, g_hook_draw, g_hook_clear, g_wb_scope_c0, g_wb_scope_d0, g_wb_scope_vs, g_wb_scope_fs;
static unsigned g_wb_scope_vp[4], g_wb_scope_sc[4], g_ra_w, g_ra_h, g_ra_cmask, g_ra_ncolor, g_ra_depth_asp;
static unsigned long long g_ra_addr0;
static unsigned g_dup_of[8], g_dup_sv[8], g_noview_logged, g_dup_passes, g_sv_passes, g_sv_log, g_rtv_probe;
static VkFormat g_ra_dsf, g_ra_cf[8], g_pd_fmt;
static VkImage g_pd_img;
static int g_pd_id, g_pd_w, g_pd_h;
static VkImage g_pd_imgs[8];
static VkFormat g_pd_fmts[8];
static unsigned g_pd_ws[8], g_pd_hs[8];
static int g_pd_natt;
static unsigned g_pd_lv, g_pd_ly, g_pd_lvs[8], g_pd_lys[8];
static unsigned char g_pd_i3_c0, g_pd_i3[8];

typedef struct { MlnTexture *tex; unsigned w, h, fmt, vk; } PassdbgAtt;
typedef struct {
    VkImage img; VkImageView view; VkFormat fmt;
    unsigned w, h, levels, layers, is3d, gpu_owned, has_content, wgen, layout_ok;
    unsigned long long data_hash;
    unsigned upl_state, upl_levels, upl_layers;  /* b222 (review2-2 #1) */
} MlnVkTex;
static unsigned long long g_upl_partial_miss;
static unsigned g_upl_partial_log;

/* b223 (review3 #1): model a realloc relocation with two live arrays (no freed memory is touched): when the
   move_at-th vk_tex_get runs, the table is copied to g_tex_b and the active pointer switches to it. */
static MlnVkTex g_tex_a[4], g_tex_b[4];
static MlnVkTex *g_tex = g_tex_a;
static unsigned g_ntex = 4;
static int move_at;
static MlnTexture tex[4];

static unsigned mip, layer, initw, inith, reopenw, reopenh;
static int active, begins, ends, errors, loadok, lookups, slice_fail, slice_calls;

static MlnVkTex *vk_tex_get(MlnTexture *t) {
    lookups++;
    if (move_at && lookups == move_at) { memcpy(g_tex_b, g_tex_a, sizeof g_tex_a); g_tex = g_tex_b; }
    return g_tex + (t - tex);
}
static unsigned initcalls, initimgs[8];
static int wbq_calls, wbrst_calls, fail_next_begin;
static void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp) {
    (void)cb; (void)asp;
    if (initcalls < 8) initimgs[initcalls] = img;
    initcalls++;
}
static VkImageView vk_tex_slice_view_ex(MlnVkTex *t, unsigned lv, unsigned ly, VkFormat f, int fallback) {
    (void)f;
    slice_calls++;
    if (t == &g_tex[0]) { mip = lv; layer = ly; }
    if (slice_fail) return fallback ? t->view : VK_NULL_HANDLE;  /* b223 (review3): RT path is strict */
    return t->view;
}
static VkImageView vk_tex_slice_view(MlnVkTex *t, unsigned lv, unsigned ly, VkFormat f) {
    return vk_tex_slice_view_ex(t, lv, ly, f, 1);
}
static void vk_end_rendering(VkCommandBuffer cb) { (void)cb; if (!active) errors++; active = 0; ends++; }
static int vk_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *r, const VkFormat *fs, VkFormat ds,
                              VkSampleCountFlagBits samples) {
    (void)cb; (void)fs; (void)ds; (void)samples;
    if (fail_next_begin) { fail_next_begin = 0; return 0; }
    if (active) errors++;
    active = 1;
    if (begins++ == 0) { initw = r->renderArea.extent.width; inith = r->renderArea.extent.height; }
    else {
        reopenw = r->renderArea.extent.width; reopenh = r->renderArea.extent.height;
        loadok = 1;
        for (unsigned i = 0; i < r->colorAttachmentCount; i++)
            if (r->pColorAttachments[i].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) loadok = 0;
        if (r->pDepthAttachment && r->pDepthAttachment->loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) loadok = 0;
    }
    return 1;
}
#undef LOG
#define LOG(...) ((void)0)
/* b222 (review2-2 #1): same values as mln_vk.c's upload state defines */
#define MLN_UPL_NEVER 0
#define MLN_UPL_FULL 1
#define MLN_UPL_PARTIAL 2
#define MLN_UPL_TEMPORARY 3
#define MLN_UPL_UNSUPPORTED 4
#define MISS(x) (errors++)
#define vk_on() 1
#define have_device() 1
#define vk_rendering_active() active
#define vk_cmd() VK_NULL_HANDLE
#define vk_full_barrier(...) ((void)0)
static void mln_wb_queue_scope(VkCommandBuffer cb) { (void)cb; wbq_calls++; }
static void mln_wb_scope_reset(void) { wbrst_calls++; }
#define VDBG(...) ((void)0)
#define vk_tex_flush_pending() ((void)0)
#define prt_probe(...) ((void)0)
#define mln_twatch_hit(...) 0
#define vk_format(...) VK_FORMAT_UNDEFINED
#define mln_wb_scope_add_idx(...) ((void)0)
#define passdbg_armed() 1
#define mln_load_check(...) ((void)0)
#define tex_aspect(t) VK_IMAGE_ASPECT_DEPTH_BIT
#define ring_push(...) ((void)0)
#define passdbg_pass_begin(...) ((void)0)
#define passdbg_cur_id() 0
"""

MAIN = r"""
static int failures;
static void check(int ok, const char *name, const char *what, unsigned got, unsigned want) {
    if (!ok) { printf("FAIL %s: %s got %u want %u\n", name, what, got, want); failures++; }
}

/* c0w/c0h/c0lv: colour 0 base size + levels; lv/ly: the view's level_min / layer_min (setmask 3)
   depw: depth base size (0 = none, square); second: colour 1 base size (0 = none);
   null_tail: colour_count=2 with colour[1]=NULL; oob: level_min out of range (expects fallback to level 0)
   fail_view: slice view creation fails; depth_only: no colour at all */
static void trial(const char *name, unsigned c0w, unsigned c0h, unsigned c0lv, int lv, int ly, unsigned depw,
                  unsigned second, int null_tail, int fail_view, int depth_only, unsigned wantw, unsigned wanth,
                  int expect_no_begin) {
    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    g_tex = g_tex_a; move_at = 0;
    memset(g_tex_a, 0, sizeof g_tex_a);
    memset(g_tex_b, 0, sizeof g_tex_b);
    memset(tex, 0, sizeof tex);
    for (int i = 0; i < 4; i++) {
        g_tex[i].view = (VkImageView)(uintptr_t)(i + 1);
        g_tex[i].img = (VkImage)(uintptr_t)(0x1000 + i);
        g_tex[i].fmt = VK_FORMAT_R8G8B8A8_UNORM;
        g_tex[i].w = 1024; g_tex[i].h = 1024; g_tex[i].levels = 1; g_tex[i].layers = 1;
        g_tex[i].has_content = 1;
    }
    g_tex[1].w = g_tex[1].h = second ? second : 1024;
    g_tex[2].w = g_tex[2].h = depw ? depw : 1024;
    g_tex[2].fmt = VK_FORMAT_D32_SFLOAT;
    g_tex[3].w = 64; g_tex[3].h = 64;  /* the texture that forces a pass break (upload) */
    g_tex[0].w = c0w; g_tex[0].h = c0h; g_tex[0].levels = c0lv;
    MlnLowerState *st = (MlnLowerState *)calloc(1, sizeof *st);
    active = begins = ends = errors = loadok = lookups = slice_fail = slice_calls = 0;
    initcalls = 0; memset(initimgs, 0, sizeof initimgs);
    mip = layer = initw = inith = reopenw = reopenh = 0;
    g_pd_w = g_pd_h = 0; g_pd_lv = g_pd_ly = 99;
    memset(g_pd_ws, 0, sizeof g_pd_ws); memset(g_pd_hs, 0, sizeof g_pd_hs); memset(g_pd_lvs, 0, sizeof g_pd_lvs);
    slice_fail = fail_view;

    if (!depth_only) {
        rt.color_count = null_tail ? 2 : (second ? 2 : 1);
        rt.color[0] = &tex[0];
    }
    if (second) rt.color[1] = &tex[1];
    if (null_tail) rt.color[1] = NULL;
    if (!depth_only) {
        rt.color_has_view[0] = 1;
        rt.color_view[0].setmask = 3;
        rt.color_view[0].level_min = lv;
        rt.color_view[0].layer_min = ly;
    }
    if (depw) rt.depth = &tex[2];

    vk_begin_render(NULL, &rt, 1);
    int pre = failures;
    if (expect_no_begin) {
        check(begins == 0 && errors > 0, name, "no begin on failed view", (unsigned)begins, 0);
    } else {
        unsigned elv = ((unsigned)lv < c0lv && !depth_only) ? (unsigned)lv : 0;
        if (depth_only) elv = 0;
        check(errors == 0, name, "errors", (unsigned)errors, 0);
        check(begins == 1, name, "begins", (unsigned)begins, 1);
        check(initw == wantw && inith == wanth, name, "renderArea", initw, wantw);
        if (initw == wantw && inith != wanth) { printf("FAIL %s: h got %u want %u\n", name, inith, wanth); failures++; }
        check(g_ra_w == wantw && g_ra_h == wanth, name, "g_ra_w", g_ra_w, wantw);
        if (!depth_only) {
            /* passdump keeps C0's own level extent (it is the copy source); the render area is the common minimum */
            unsigned c0wv = c0w >> elv, c0hv = c0h >> elv;
            if (!c0wv) c0wv = 1;
            if (!c0hv) c0hv = 1;
            check(g_pd_w == (int)c0wv && g_pd_h == (int)c0hv, name, "passdump c0 dims", (unsigned)g_pd_w, c0wv);
            check(g_pd_lv == elv, name, "passdump mip", g_pd_lv, elv);
            if (second) check(g_pd_ws[1] == second && g_pd_hs[1] == second && g_pd_lvs[1] == 0, name,
                              "passdump slot1 dims", g_pd_ws[1], second);
            if (!fail_view) check(slice_calls >= 1, name, "slice view used", slice_calls, 1);
        }
        {   /* b221 (review2-3): first use of a new attachment image transitions UNDEFINED -> GENERAL once */
            unsigned want_init = (depth_only ? 0u : 1u) + (second ? 1u : 0u) + (depw ? 1u : 0u);
            check(initcalls == (int)want_init, name, "first-use layout inits", (unsigned)initcalls, want_init);
            if (depth_only) check(initimgs[0] == (VkImage)(uintptr_t)0x1002, name, "layout init depth img", 0, 0);
            else {
                check(initimgs[0] == (VkImage)(uintptr_t)0x1000, name, "layout init c0 img", 0, 0);
                if (depw) check(initimgs[want_init - 1] == (VkImage)(uintptr_t)0x1002, name, "layout init depth last", 0, 0);
            }
        }
        /* 上传中断重开（b215）：同一 renderArea，全部 LOAD */
        st->tex[1][0].valid = 1;
        st->tex[1][0].texture = &tex[3];
        int lk0 = lookups;
        vk_pass_break_for_upload(st);
        check(lookups == lk0 + 1, name, "reopen lookup", (unsigned)(lookups - lk0), 1);
        check(begins == 2 && ends == 1 && active, name, "reopen begins", (unsigned)begins, 2);
        check(reopenw == wantw && reopenh == wanth, name, "reopen renderArea", reopenw, wantw);
        check(loadok == 1, name, "reopen LOAD", loadok, 1);
        check(initcalls == (int)((depth_only ? 0u : 1u) + (second ? 1u : 0u) + (depw ? 1u : 0u)), name,
              "no re-init on reopen", (unsigned)initcalls, 0);
        vk_end_rendering(NULL);
    }
    (void)pre;
    free(st);
}

/* b222 (review2-2 #1): a failed pass-break re-begin closes the half pass out: write-back scope queued + reset */
static void fail_reopen_trial(void) {
    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    g_tex = g_tex_a; move_at = 0;
    memset(g_tex_a, 0, sizeof g_tex_a);
    memset(g_tex_b, 0, sizeof g_tex_b);
    memset(tex, 0, sizeof tex);
    for (int i = 0; i < 4; i++) {
        g_tex[i].view = (VkImageView)(uintptr_t)(i + 1);
        g_tex[i].img = (VkImage)(uintptr_t)(0x1000 + i);
        g_tex[i].fmt = VK_FORMAT_R8G8B8A8_UNORM;
        g_tex[i].w = g_tex[i].h = 1024; g_tex[i].levels = 1; g_tex[i].layers = 1;
        g_tex[i].has_content = 1;
    }
    MlnLowerState *st = (MlnLowerState *)calloc(1, sizeof *st);
    active = begins = ends = errors = loadok = lookups = slice_fail = slice_calls = 0;
    initcalls = 0; wbq_calls = wbrst_calls = 0; fail_next_begin = 0;
    rt.color_count = 1; rt.color[0] = &tex[0];
    vk_begin_render(NULL, &rt, 1);
    check(begins == 1 && active == 1, "reopen fail", "begin ok", (unsigned)begins, 1);
    int r0 = wbrst_calls, q0 = wbq_calls;
    fail_next_begin = 1;
    st->tex[1][0].valid = 1; st->tex[1][0].texture = &tex[3];
    vk_pass_break_for_upload(st);
    check(q0 == 0 && wbq_calls == 1, "reopen fail", "wb scope queued on failed re-begin", (unsigned)wbq_calls, 1);
    check(wbrst_calls == r0 + 1, "reopen fail", "wb scope reset on failed re-begin", (unsigned)wbrst_calls, r0 + 1);
    check(active == 0 && ends == 1 && begins == 1, "reopen fail", "rendering closed", (unsigned)ends, 1);
    vk_end_rendering(NULL);  /* no-op when inactive */
    free(st);
}

/* b223 (review3 #1): the depth (or C1) lookup relocates g_tex inside vk_tex_get - the first-use layout init must
   mark the live table (index+1 resolved after all lookups), never the stale copy. */
static void reloc_trial(int with_depth) {
    const char *nm = with_depth ? "reloc C0+D" : "reloc C0+C1";
    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    g_tex = g_tex_a; move_at = 0;
    memset(g_tex_a, 0, sizeof g_tex_a);
    memset(g_tex_b, 0, sizeof g_tex_b);
    memset(tex, 0, sizeof tex);
    for (int i = 0; i < 4; i++) {
        g_tex[i].view = (VkImageView)(uintptr_t)(i + 1);
        g_tex[i].img = (VkImage)(uintptr_t)(0x1000 + i);
        g_tex[i].fmt = i == 2 ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        g_tex[i].w = g_tex[i].h = 128; g_tex[i].levels = 1; g_tex[i].layers = 1;
        g_tex[i].has_content = 1;
    }
    active = begins = ends = errors = lookups = slice_calls = slice_fail = 0;
    initcalls = 0; memset(initimgs, 0, sizeof initimgs);
    rt.color_count = with_depth ? 1 : 2;
    rt.color[0] = &tex[0];
    if (with_depth) rt.depth = &tex[2]; else rt.color[1] = &tex[1];
    move_at = 2;  /* the second lookup (C1 or depth) relocates the table */
    vk_begin_render(NULL, &rt, 1);
    check(errors == 0 && begins == 1, nm, "begin ok", (unsigned)begins, 1);
    check(lookups == 2 && g_tex == g_tex_b, nm, "relocated at 2nd lookup", (unsigned)(g_tex == g_tex_b), 1);
    check(initcalls == 2, nm, "inits on live table", (unsigned)initcalls, 2);
    check(g_tex_b[0].layout_ok == 1, nm, "live C0 layout_ok", g_tex_b[0].layout_ok, 1);
    check(g_tex_b[with_depth ? 2 : 1].layout_ok == 1, nm, "live second layout_ok", g_tex_b[with_depth ? 2 : 1].layout_ok, 1);
    check(g_tex_a[0].layout_ok == 0 && g_tex_a[with_depth ? 2 : 1].layout_ok == 0, nm, "stale table untouched",
          g_tex_a[0].layout_ok, 0);
    check(initimgs[0] == (VkImage)(uintptr_t)0x1000 && initimgs[1] == (VkImage)(uintptr_t)(with_depth ? 0x1002 : 0x1001),
          nm, "init imgs", 0, 0);
    vk_end_rendering(NULL);
    /* second pass on the same images: nothing new to initialise */
    move_at = 0;
    vk_begin_render(NULL, &rt, 2);
    check(errors == 0 && begins == 2, nm, "second begin", (unsigned)begins, 2);
    check(initcalls == 2, nm, "no re-init on second pass", (unsigned)initcalls, 2);
    vk_end_rendering(NULL);
}
static void pd_record_trial(void) {
    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    g_tex = g_tex_a; move_at = 0;
    memset(g_tex_a, 0, sizeof g_tex_a); memset(g_tex_b, 0, sizeof g_tex_b); memset(tex, 0, sizeof tex);
    for (int i = 0; i < 4; i++) {
        g_tex[i].view = (VkImageView)(uintptr_t)(i + 1);
        g_tex[i].img = (VkImage)(uintptr_t)(0x2000 + i);
        g_tex[i].fmt = VK_FORMAT_R8G8B8A8_UNORM;
        g_tex[i].w = g_tex[i].h = 64; g_tex[i].levels = 1; g_tex[i].layers = 1;
        g_tex[i].has_content = 1;
    }
    active = begins = ends = errors = lookups = slice_calls = slice_fail = 0;
    initcalls = 0;
    /* pass 1: three colours */
    rt.color_count = 3; rt.color[0] = &tex[0]; rt.color[1] = &tex[1]; rt.color[2] = &tex[3];
    vk_begin_render(NULL, &rt, 1);
    check(g_pd_natt == 3 && g_pd_imgs[1] == (VkImage)(uintptr_t)0x2001, "pd record", "3-colour pass", g_pd_natt, 3);
    vk_end_rendering(NULL);
    /* pass 2: C0, empty C1, C2 -> slot 1 must be cleared, not the previous pass's image */
    rt.color[0] = &tex[0]; rt.color[1] = NULL; rt.color[2] = &tex[3];
    vk_begin_render(NULL, &rt, 2);
    check(g_pd_natt == 3 && g_pd_imgs[1] == VK_NULL_HANDLE, "pd record", "null slot cleared",
          (unsigned)(g_pd_imgs[1] == VK_NULL_HANDLE), 1);
    check(g_pd_imgs[2] == (VkImage)(uintptr_t)(0x2003) && g_pd_ws[2] == 64, "pd record", "slot 2 kept", g_pd_ws[2], 64);
    vk_end_rendering(NULL);
    /* pass 3: depth only -> no stale C0 from the previous pass */
    rt.color_count = 0; rt.color[0] = NULL; rt.color[1] = NULL; rt.color[2] = NULL; rt.depth = &tex[2];
    vk_begin_render(NULL, &rt, 3);
    check(g_pd_natt == 0 && g_pd_img == VK_NULL_HANDLE && g_pd_w == 0, "pd record", "depth-only clears C0", g_pd_w, 0);
    vk_end_rendering(NULL);
}
/* b223 (review3 #3): a failed vk_begin_rendering leaves has_content / gpu_owned untouched; a successful one sets them */
static void fail_begin_flags_trial(void) {
    MlnRenderTargets rt;
    memset(&rt, 0, sizeof rt);
    g_tex = g_tex_a; move_at = 0;
    memset(g_tex_a, 0, sizeof g_tex_a); memset(g_tex_b, 0, sizeof g_tex_b); memset(tex, 0, sizeof tex);
    for (int i = 0; i < 4; i++) {
        g_tex[i].view = (VkImageView)(uintptr_t)(i + 1);
        g_tex[i].img = (VkImage)(uintptr_t)(0x3000 + i);
        g_tex[i].fmt = VK_FORMAT_R8G8B8A8_UNORM;
        g_tex[i].w = g_tex[i].h = 64; g_tex[i].levels = 1; g_tex[i].layers = 1;
    }
    active = begins = ends = errors = lookups = slice_calls = slice_fail = 0; initcalls = 0;
    rt.color_count = 1; rt.color[0] = &tex[0]; rt.depth = &tex[2];
    fail_next_begin = 1;
    vk_begin_render(NULL, &rt, 1);
    check(begins == 0 && active == 0, "fail-begin flags", "no begin on failure", (unsigned)begins, 0);
    check(g_tex[0].has_content == 0 && g_tex[0].gpu_owned == 0, "fail-begin flags", "colour not marked written",
          g_tex[0].has_content, 0);
    check(g_tex[2].has_content == 0 && g_tex[2].gpu_owned == 0, "fail-begin flags", "depth not marked written",
          g_tex[2].has_content, 0);
    errors = 0;  /* (the failed begin counted one MISS) */
    vk_begin_render(NULL, &rt, 2);
    check(begins == 1 && errors == 0, "fail-begin flags", "retry begins", (unsigned)begins, 1);
    check(g_tex[0].has_content == 1 && g_tex[0].gpu_owned == 1, "fail-begin flags", "colour marked after success",
          g_tex[0].has_content, 1);
    check(g_tex[2].has_content == 1 && g_tex[2].gpu_owned == 1, "fail-begin flags", "depth marked after success",
          g_tex[2].has_content, 1);
    vk_end_rendering(NULL);
}
static void span_trials(void) {
    check(mln_linear_track_bytes(1024, 2048, 4) == 7168, "span 1024/2048x4", "span", (unsigned)mln_linear_track_bytes(1024, 2048, 4), 7168);
    check(mln_linear_track_bytes(1024, 1024, 4) == 4096, "span 1024/1024x4", "span", (unsigned)mln_linear_track_bytes(1024, 1024, 4), 4096);
    check(mln_linear_track_bytes(1024, 2048, 1) == 1024, "span single row", "span", (unsigned)mln_linear_track_bytes(1024, 2048, 1), 1024);
    check(mln_linear_track_bytes(1024, 512, 4) == 4096, "span pitch<row", "span", (unsigned)mln_linear_track_bytes(1024, 512, 4), 4096);
    check(mln_linear_track_bytes(256, 640, 3) == 1536, "span 256/640x3", "span", (unsigned)mln_linear_track_bytes(256, 640, 3), 1536);
    check(mln_linear_track_bytes(16, 32, 4) == 112, "span 16/32x4 (review3)", "span",
          (unsigned)mln_linear_track_bytes(16, 32, 4), 112);
}

int main(void) {
    span_trials();
    /*           name                c0w  c0h c0lv lv  ly depw second null fail dep_only wantw wanth nobegin */
    trial("c0 mip0",                  1024, 1024, 4, 0, 0, 0,   0,   0, 0, 0,  1024, 1024, 0);
    trial("c0 mip2",                  1024, 1024, 4, 2, 0, 0,   0,   0, 0, 0,   256,  256, 0);
    trial("c0 mip2 layer3",           1024, 1024, 4, 2, 3, 0,   0,   0, 0, 0,   256,  256, 0);
    trial("c0 mip2 + depth128",       1024, 1024, 4, 2, 0, 128, 0,   0, 0, 0,   128,  128, 0);
    trial("c0 mip0 + c1 512",         1024, 1024, 4, 0, 0, 0,   512, 0, 0, 0,   512,  512, 0);
    trial("1025x513 mip2",            1025,  513, 4, 2, 0, 0,   0,   0, 0, 0,   256,  128, 0);
    trial("1x8 mip3",                    1,    8, 4, 3, 0, 0,   0,   0, 0, 0,     1,    1, 0);
    trial("depth only 512",           1024, 1024, 1, 0, 0, 512, 0,   0, 0, 1,   512,  512, 0);
    trial("null tail slot",           1024, 1024, 4, 0, 0, 0,   0,   1, 0, 0,  1024, 1024, 0);
    trial("oob mip -> level 0",       1024, 1024, 4, 9, 0, 0,   0,   0, 0, 0,  1024, 1024, 0);
    trial("slice view fail",          1024, 1024, 4, 2, 0, 0,   0,   0, 1, 0,     0,    0, 1);
    fail_reopen_trial();
    reloc_trial(0);
    reloc_trial(1);
    pd_record_trial();
    fail_begin_flags_trial();
    if (failures) { printf("view-extent: %d failure(s)\n", failures); return 1; }
    printf("view-extent: all trials PASS\n");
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


class ViewExtentTest(unittest.TestCase):
    def test_view_extent_mock(self):
        vk_inc = find_vk_include()
        if not vk_inc:
            self.skipTest("no Vulkan headers (set NX2M_VK_INCLUDE)")
        if os.name == "nt" and not find_vcvars():
            self.skipTest("no MSVC vcvars64 (set VCVARS64)")
        src = os.path.join(SRC, "mln_vk.c")
        with open(src, encoding="utf-8") as f:
            text = f.read()
        def body(start, end):
            i = text.index(start)
            return text[i:text.index(end, i)] + "\n"
        try:
            pb = body("static VkRenderingInfo g_rb_ri;", "\n}\n") + "}\n"
            br = body("static void vk_begin_render(void *u, const MlnRenderTargets *rt, uint32_t scope_id) {", "\n}\n") + "}\n"
            hlp = body("static inline uint64_t mln_linear_track_bytes", "\n}\n") + "}\n"
        except ValueError:
            self.skipTest("mln_vk.c text anchors changed - update test_mln_view_extent.py")
        with tempfile.TemporaryDirectory(prefix="nx2m-extent-") as t:
            os.makedirs(os.path.join(t, "nvn", "mln"))
            for n in ("mln.h", "mln_obj.h", "mln_lower.h"):
                shutil.copyfile(os.path.join(SRC, n), os.path.join(t, "nvn", "mln", n))
            for d in ("vulkan", "vk_video"):
                sd = os.path.join(vk_inc, d)
                if os.path.isdir(sd):
                    os.makedirs(os.path.join(t, d), exist_ok=True)
                    for fn in os.listdir(sd):
                        if fn.endswith(".h"):
                            shutil.copyfile(os.path.join(sd, fn), os.path.join(t, d, fn))
            with open(os.path.join(t, "hle.h"), "w", encoding="utf-8") as f:
                f.write(BRIDGE)
            with open(os.path.join(t, "extent.c"), "w", encoding="utf-8") as f:
                f.write(STUB + "\n" + hlp + "\n" + pb + "\n" + br + "\n" + MAIN)
            if os.name == "nt":
                bat = os.path.join(t, "run.cmd")
                with open(bat, "w", encoding="utf-8") as f:
                    f.write('@call "%s" >nul\r\n@cd /d "%s"\r\n@cl /nologo /utf-8 /std:c11 /Od /I. /Fe:extent.exe extent.c\r\n@if errorlevel 1 exit /b 1\r\n@extent.exe\r\n'
                            % (find_vcvars(), t))
                r = subprocess.run(["cmd", "/c", bat], capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", timeout=180)
            else:
                r = subprocess.run("cc -std=c11 -O0 -I. -o extent extent.c && ./extent", shell=True, cwd=t,
                                   capture_output=True, text=True, timeout=180)
            out = (r.stdout or "") + (r.stderr or "")
            self.assertEqual(r.returncode, 0, "extent mock failed:\n" + out[-3000:])
            self.assertIn("view-extent: all trials PASS", out, out[-2000:])


if __name__ == "__main__":
    unittest.main(verbosity=2)