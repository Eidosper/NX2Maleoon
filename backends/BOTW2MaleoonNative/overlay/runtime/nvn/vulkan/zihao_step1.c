// zihao_step1.c - Zihao Step 1: read-only frame record + reports + device probe. See zihao_step1.h.
// Only compiled into the official backend; everything is off unless LARECOMP_ZIHAO_ANALYZE / LARECOMP_ZIHAO_PROBE.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#include "../../hle.h"
#include "vk.h"
#include "zihao_step1.h"

typedef struct {
    atomic_int state;  // 0: not initialised, 2: initialising, 1: ready, -1: off
    int analyze;       // LARECOMP_ZIHAO_ANALYZE=1: record + report frames
    int probe_only;    // LARECOMP_ZIHAO_PROBE=1: probe only
    int csv;           // LARECOMP_ZIHAO_ANALYZE_CSV=1: CSV rows to the log
    int max_frames;    // LARECOMP_ZIHAO_ANALYZE_FRAMES (default 3): frames with the full report
    int at;            // LARECOMP_ZIHAO_ANALYZE_AT: also report the full dump of this frame number (-1: off)
    int full_left;
    int reported;      // frames ended
    int frame_passes;  // passes begun in the current frame (the next pass index)
    ZihaoGraph *g;
    int cur;  // the pass being recorded in g, -1: none
    uint64_t frame_no;
    int csv_header_done;
    char csvbuf[512];
    int csvlen;
    // split counter (split_long_pass: time-driven submissions that cut a pass)
    uint64_t splits_frame, splits_total;

} ZihaoStep1;

static ZihaoStep1 z1 = {.state = 0, .cur = -1, .max_frames = 3, .at = -1};

int zihao_step1_on(void) {
    return atomic_load_explicit(&z1.state, memory_order_relaxed) == 1 && z1.analyze != 0;
}

int zihao_step1_frame_presented(void) { return z1.reported; }
int zihao_step1_pass_cur(void) { return zihao_step1_on() ? z1.cur : -1; }
int zihao_step1_frame_passes(void) { return z1.frame_passes; }

uint64_t zihao_step1_res_hash(uint64_t image, uint32_t setmask, uint32_t min_layer, uint32_t num_layers, uint32_t base_level,
                              uint32_t levels, uint32_t fmt, uint32_t kind) {
    uint64_t h = 0xcbf29ce484222325ull;
    uint64_t w[5] = {image, ((uint64_t)setmask << 32) | min_layer, ((uint64_t)num_layers << 32) | base_level,
                     ((uint64_t)levels << 32) | fmt, ((uint64_t)kind << 32) | 0x5a1751a0ull};
    for (int k = 0; k < 5; k++)
        for (int i = 0; i < 8; i++) {
            h ^= (w[k] >> (i * 8)) & 0xFFu;
            h *= 0x100000001b3ull;
        }
    return h ? h : 1;
}

uint8_t zihao_step1_fmt_vk(uint32_t f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT: return ZIHAO_FMT_R8;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT: return ZIHAO_FMT_R8G8;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8_UNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return ZIHAO_FMT_RGBA8;
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB: return ZIHAO_FMT_RGBA8_SRGB;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return ZIHAO_FMT_R11G11B10;
    case VK_FORMAT_R16_SFLOAT: return ZIHAO_FMT_R16F;
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT: return ZIHAO_FMT_R16;
    case VK_FORMAT_R16G16_SFLOAT: return ZIHAO_FMT_RG16F;
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT: return ZIHAO_FMT_RG16;
    case VK_FORMAT_R32_SFLOAT: return ZIHAO_FMT_R32F;
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT: return ZIHAO_FMT_R32;
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT: return ZIHAO_FMT_RG32F;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return ZIHAO_FMT_RGBA16F;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: return ZIHAO_FMT_RGBA16;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT: return ZIHAO_FMT_RGBA32F;
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: return ZIHAO_FMT_PACK16;
    case VK_FORMAT_D16_UNORM: return ZIHAO_FMT_D16;
    case VK_FORMAT_D32_SFLOAT: return ZIHAO_FMT_D32F;
    case VK_FORMAT_D24_UNORM_S8_UINT: return ZIHAO_FMT_D24S8;
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return ZIHAO_FMT_D32FS8;
    case VK_FORMAT_X8_D24_UNORM_PACK32: return ZIHAO_FMT_X8D24;  // Maleoon: depth16() picks this (was "?")
    case VK_FORMAT_S8_UINT: return ZIHAO_FMT_S8;
    default: return ZIHAO_FMT_UNKNOWN;
    }
}

uint8_t zihao_step1_fmt_vk_log(uint32_t f) {
    uint8_t zf = zihao_step1_fmt_vk(f);
    if (zf != ZIHAO_FMT_UNKNOWN) return zf;
    static uint32_t seen[16];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == f) return zf;
    if (nseen < (int)(sizeof seen / sizeof seen[0])) seen[nseen++] = f;
    LOG("[zihao] unknown pass attachment VkFormat %u (%#x): recorded as ?\n", f, f);
    return zf;
}

// ---------------------------------------------------------------- probe

void zihao_step1_probe(void) {
    const VkPhysicalDeviceProperties *p = &g_vk.props;
    LOG("[zihao-probe] device \"%s\"\n", p->deviceName);
    LOG("[zihao-probe] apiVersion %u.%u.%u driverVersion %#x (variant %u) vendorID %#x deviceID %#x type %d | used api %u\n",
        VK_VERSION_MAJOR(p->apiVersion), VK_VERSION_MINOR(p->apiVersion), VK_VERSION_PATCH(p->apiVersion), p->driverVersion,
        p->driverVersion >> 29, p->vendorID, p->deviceID, (int)p->deviceType, g_vk.api);
    LOG("[zihao-probe] limits: maxColorAttachments %u maxViewports %u maxFramebufferWidth %u maxFramebufferHeight %u "
        "maxFramebufferLayers %u maxPerStageDescriptorInputAttachments %u maxPerStageResources %u maxBoundDescriptorSets %u\n",
        p->limits.maxColorAttachments, p->limits.maxViewports, p->limits.maxFramebufferWidth, p->limits.maxFramebufferHeight,
        p->limits.maxFramebufferLayers, p->limits.maxPerStageDescriptorInputAttachments, p->limits.maxPerStageResources,
        p->limits.maxBoundDescriptorSets);
    LOG("[zihao-probe] note: Vulkan has no per-render-pass maxSubpasses / maxInputAttachments limit; the bindless "
        "input attachment count per stage is the limit above\n");
    if (!g_vk.phys) {
        LOG("[zihao-probe] no physical device\n");
        return;
    }
    uint32_t ne = 0;
    if (vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL) != VK_SUCCESS || !ne) {
        LOG("[zihao-probe] device extensions: none reported\n");
        return;
    }
    VkExtensionProperties *ep = (VkExtensionProperties *)malloc((size_t)ne * sizeof *ep);
    if (!ep) return;
    uint32_t got = ne;
    if (vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &got, ep) != VK_SUCCESS) got = 0;
    LOG("[zihao-probe] device extensions (%u):\n", got);
    {
        char line[900];
        int o = 0;
        line[0] = 0;
        for (uint32_t i = 0; i < got; i++) {
            int n = snprintf(line + o, sizeof line - (size_t)o, "%s%s", i ? " " : "", ep[i].extensionName);
            if (n <= 0) break;
            if (o + n >= (int)sizeof line - 1) {
                LOG("[zihao-probe]   %s\n", line);
                o = 0;
                line[0] = 0;
                n = snprintf(line, sizeof line, "%s", ep[i].extensionName);
                if (n <= 0) break;
            }
            o += n;
        }
        if (o) LOG("[zihao-probe]   %s\n", line);
    }
    static const char *const cand[] = {
        "VK_KHR_dynamic_rendering",
        "VK_KHR_dynamic_rendering_local_read",
        "VK_EXT_subpass_merge_feedback",
        "VK_KHR_load_store_op_none",
        "VK_EXT_load_store_op_none",
        "VK_HUAWEI_subpass_shading",
        "VK_EXT_rasterization_order_attachment_access",
        "VK_ARM_rasterization_order_attachment_access",
        "VK_EXT_attachment_feedback_loop_layout",
        "VK_EXT_attachment_feedback_loop_dynamic_state",
        "VK_EXT_multisampled_render_to_single_sampled",
        "VK_KHR_tile_shading",
        "VK_QCOM_tile_shading",
        "VK_ARM_tile_shading",
        "VK_EXT_tile_shading",
        "VK_QCOM_render_pass_store_ops",
        "VK_QCOM_render_pass_transform",
        "VK_EXT_graphics_pipeline_library",
        "VK_KHR_pipeline_library",
        "VK_EXT_shader_tile_image",
        "VK_QCOM_tile_properties",
        "VK_ARM_render_pass_striped",
    };
    for (size_t c = 0; c < sizeof cand / sizeof cand[0]; c++) {
        int found = 0;
        for (uint32_t i = 0; i < got && !found; i++) found = strcmp(ep[i].extensionName, cand[c]) == 0;
        LOG("[zihao-probe] candidate %-48s %s\n", cand[c], found ? "YES" : "no");
    }
    free(ep);
}

// ---------------------------------------------------------------- lifecycle

void zihao_step1_init(void) {
    int exp = 0;
    if (!atomic_compare_exchange_strong(&z1.state, &exp, 2)) return;  // once
    const char *a = getenv("LARECOMP_ZIHAO_ANALYZE");
    z1.analyze = a && a[0] && strcmp(a, "0") != 0;
    const char *p = getenv("LARECOMP_ZIHAO_PROBE");
    z1.probe_only = p && p[0] && strcmp(p, "0") != 0;
    const char *f = getenv("LARECOMP_ZIHAO_ANALYZE_FRAMES");
    z1.max_frames = f && atoi(f) > 0 ? atoi(f) : 3;
    const char *cv = getenv("LARECOMP_ZIHAO_ANALYZE_CSV");
    z1.csv = cv && cv[0] && strcmp(cv, "0") != 0;
    const char *at = getenv("LARECOMP_ZIHAO_ANALYZE_AT");
    z1.at = at && atoi(at) > 0 ? atoi(at) : -1;
    if (!z1.analyze && !z1.probe_only) {
        atomic_store(&z1.state, -1);
        return;
    }
    LOG("[zihao] step1: analyze=%d probe=%d frames=%d at=%d csv=%d\n", z1.analyze, z1.probe_only, z1.max_frames, z1.at, z1.csv);
    if (z1.analyze || z1.probe_only) zihao_step1_probe();
    if (z1.analyze) {
        z1.g = zihao_graph_new();
        if (!z1.g) {
            LOG("[zihao] graph allocation failed: analysis off\n");
            z1.analyze = 0;
        } else {
            z1.frame_no = 0;
            z1.cur = -1;
            z1.full_left = z1.max_frames;
            zihao_frame_begin(z1.g, 0);
        }
    }
    atomic_store_explicit(&z1.state, 1, memory_order_release);
}

void zihao_step1_stat_split(void) {
    if (atomic_load_explicit(&z1.state, memory_order_relaxed) != 1) return;
    z1.splits_frame++;
}

// ---------------------------------------------------------------- record

static void zihao_log_sink(void *ctx, const char *text, size_t len) {
    (void)ctx;
    if (len) {
        fwrite(text, 1, len, stderr);
        fflush(stderr);
    }
}

static void zihao_csv_sink(void *ctx, const char *text, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; i++) {
        char c = text[i];
        if (c == '\r') continue;
        if (z1.csvlen < (int)sizeof z1.csvbuf - 1) z1.csvbuf[z1.csvlen++] = c;
        if (c == '\n') {
            z1.csvbuf[z1.csvlen] = 0;
            LOG("[zihao-csv] %s", z1.csvbuf);
            z1.csvlen = 0;
        }
    }
}

void zihao_step1_frame_begin(uint64_t frame_no) {
    if (!zihao_step1_on() || !z1.g) return;
    z1.frame_no = frame_no;
    z1.cur = -1;
    z1.frame_passes = 0;
    z1.splits_frame = 0;
    zihao_frame_begin(z1.g, frame_no);
}

void zihao_step1_frame_end(void) {
    if (!zihao_step1_on() || !z1.g) return;
    if (z1.cur >= 0) {
        zihao_pass_end(z1.g, z1.cur);
        z1.cur = -1;
    }
    zihao_frame_end(z1.g);
    z1.splits_total += z1.splits_frame;
    int np = zihao_pass_count(z1.g), ng = zihao_group_count(z1.g), nsure = 0, nmaybe = 0, biggest = 0, gl = 0;
    for (int i = 0; i < ng; i++) {
        const ZihaoGroup *gr = zihao_group(z1.g, i);
        if (!gr) continue;
        if (gr->verdict == ZIHAO_MERGE_SURE) nsure++;
        else if (gr->verdict == ZIHAO_MERGE_MAYBE) nmaybe++;
        if (gr->count > biggest) biggest = gr->count;
        // G-buffer -> lighting shape: the group starts with >= 4 colour targets + depth, and a later subpass reads
        // the group's colour images as input attachments (FETCH)
        const ZihaoPassDesc *d0 = zihao_pass_desc(z1.g, gr->first);
        if (gr->count >= 2 && d0 && d0->ncolor >= 4 && d0->depth.res) {
            int nf = 0;
            for (int s = 1; s < gr->count; s++) {
                int nr = zihao_pass_read_count(z1.g, gr->first + s);
                for (int q = 0; q < nr; q++) {
                    ZihaoReadInfo ri;
                    if (zihao_pass_read_at(z1.g, gr->first + s, q, &ri) && ri.kind == ZIHAO_READ_FETCH) nf++;
                }
            }
            if (nf > 0) gl++;
        }
    }
    int periodic = z1.frame_no < 4 || (z1.frame_no % 300) == 0;
    if (z1.analyze || periodic)
        LOG("[zihao] frame %llu: passes %d, candidate groups %d (SURE %d, MAYBE %d), max group %d, gbuffer->lighting "
            "shape %s (%d), unclosed %d, splits %llu\n",
            (unsigned long long)z1.frame_no, np, ng, nsure, nmaybe, biggest, gl ? "FOUND" : "none", gl, zihao_unclosed_count(z1.g),
            (unsigned long long)z1.splits_frame);
    if (z1.full_left > 0 || (z1.at >= 0 && z1.frame_no == (uint64_t)z1.at)) {
        if (z1.full_left > 0) z1.full_left--;
        zihao_report_text(z1.g, zihao_log_sink, NULL);
        for (int i = 0; i < ng; i++) {
            ZihaoPlan pl;
            char why[192];
            if (!zihao_plan_build(z1.g, i, &pl, why, sizeof why)) {
                LOG("[zihao] plan group %d: not built (%s)\n", i, why[0] ? why : "?");
                continue;
            }
            zihao_plan_report(&pl, zihao_log_sink, NULL);
            const ZihaoGroup *gr = zihao_group(z1.g, i);
            if (!pl.executable && gr) {
                char gw[128], gp[96];
                zihao_why_text(gr->why, gw, sizeof gw);
                zihao_plan_gap_text(pl.missing, gp, sizeof gp);
                LOG("[zihao]   not executable: verdict %s%s%s%s, plan missing: %s\n", gr->verdict == ZIHAO_MERGE_SURE ? "SURE" : "MAYBE",
                    gw[0] ? " (" : "", gw[0] ? gw : "", gw[0] ? ")" : "", gp[0] ? gp : "none");
            }
        }
        if (z1.csv) {
            if (!z1.csv_header_done) {
                const char h[] = ZIHAO_CSV_HEADER;
                zihao_csv_sink(NULL, h, sizeof h - 1);
                z1.csv_header_done = 1;
            }
            zihao_report_csv(z1.g, zihao_csv_sink, NULL);
        }
    }
    z1.reported++;
}

void zihao_step1_pass_begin(const ZihaoPassDesc *d) {
    if (!zihao_step1_on() || !z1.g || !d) return;
    if (z1.cur >= 0) {  // (the previous pass was never ended: zihao_pass_begin closes it as unclosed)
        zihao_pass_end(z1.g, z1.cur);
        z1.cur = -1;
    }
    int idx = zihao_pass_begin(z1.g, d);
    if (idx >= 0) z1.frame_passes++;
    z1.cur = idx >= 0 ? idx : -1;
}

void zihao_step1_pass_end(void) {
    if (!zihao_step1_on() || !z1.g) return;
    if (z1.cur >= 0) zihao_pass_end(z1.g, z1.cur);
    z1.cur = -1;
}

void zihao_step1_pass_draw(uint32_t written, uint64_t prog) {
    if (!zihao_step1_on() || !z1.g || z1.cur < 0) return;
    zihao_pass_draw(z1.g, z1.cur, written ? written : 0u, prog);
}

void zihao_step1_pass_write(uint32_t mask) {
    if (!zihao_step1_on() || !z1.g || z1.cur < 0 || !mask) return;
    zihao_pass_write(z1.g, z1.cur, mask);
}

void zihao_step1_pass_read(uint64_t res, uint8_t kind, uint8_t slot) {
    if (!zihao_step1_on() || !z1.g || z1.cur < 0 || !res) return;
    int nr = zihao_pass_read_count(z1.g, z1.cur);
    for (int q = 0; q < nr; q++) {
        ZihaoReadInfo ri;
        if (zihao_pass_read_at(z1.g, z1.cur, q, &ri) && ri.res == res && ri.kind == kind && ri.slot == slot) return;
    }
    zihao_pass_read(z1.g, z1.cur, res, (ZihaoReadKind)kind, slot);
}

void zihao_step1_frame_copy(uint64_t src, uint64_t dst) {
    if (!zihao_step1_on() || !z1.g) return;
    zihao_frame_copy(z1.g, src, dst);
}

void zihao_step1_frame_access(uint64_t res, int write) {
    if (!zihao_step1_on() || !z1.g || !res) return;
    zihao_frame_access(z1.g, res, write != 0);
}