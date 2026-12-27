# -*- coding: utf-8 -*-
"""Read-only regression witnesses for NX2Maleoon 1e53d52. Run from its root.
0 = observed the known base behavior AND the expected in-memory comparison.
The graphics driver, table move, begin failure and final PNG sink are simulated.
Only the comparison translation unit changes vk_begin_render. Nothing is patched on disk.
"""
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
test = Path("tools/tests/test_mln_view_extent.py").resolve()
if not test.is_file():
    sys.exit("Run from the NX2Maleoon root at 1e53d52.")


def pinned(file, expected):
    s = Path(file).read_text(encoding="utf-8")
    if hashlib.sha256(s.encode("utf-8")).hexdigest() != expected.lower():
        sys.exit("Source changed; review anchors before reusing this witness: " + Path(file).name)
    return s


pinned(test, "7a2cc840ccae8bb1192fefe872a6b59a06689bcd5d55087a232c2968592b46b1")
spec = importlib.util.spec_from_file_location("test_extent_1e", test)
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
src = pinned(Path(mod.SRC) / "mln_vk.c", "cfae65c8209c8e88bfd35c25d4ce5da366eba93962315b8ca21f78366036c492")


def block(anchor):
    i = src.index(anchor)
    return src[i:src.index("\n}\n", i) + 3]


def once(s, old, new):
    if s.count(old) != 1:
        sys.exit("Unexpected match count: " + old[:55])
    return s.replace(old, new)


begin = block("static void vk_begin_render(void *u, const MlnRenderTargets *rt, uint32_t scope_id) {")
dump = block("static void mln_pass_img_dump(void) {")
split = block("static VkRenderingInfo g_rb_ri;")
slice_view = block("static uint32_t g_rtslice_views;")
stub = once(mod.STUB, "typedef struct { MlnTexture *tex;", """
typedef struct {VkImageView v; uint32_t lv, ly; VkFormat fmt;} MlnVkSlice;
typedef struct { MlnTexture *tex;""")
stub = once(stub, "static unsigned initcalls, initimgs[8];", "static unsigned initcalls; static VkImage initimgs[8];")
stub = once(stub, "unsigned long long data_hash;", """
    MlnVkSlice *slice; uint32_t nslice, cslice, d3; MlnTexture *src;
    unsigned long long data_hash;""")
stub = once(stub, "static MlnVkTex g_tex[4];", """
/* Model relocation with two LIVE arrays. No freed object is ever accessed. */
static MlnVkTex first[4], second[4], *g_tex=first;
static uint32_t g_ntex=4;
static int move_at, deny, last_load, last_parent, zview, trial_id;
""")
stub = once(stub, "lookups++; return g_tex + (t - tex);", """
    if (++lookups == move_at) {memcpy(second,first,sizeof first); g_tex=second;}
    return g_tex + (t - tex);""")
stub = stub[:stub.index("static VkImageView vk_tex_slice_view")] + stub[stub.index("static void vk_end_rendering"):]
stub = once(stub, "    if (active) errors++;", """
    if (r->pDepthAttachment) last_load = r->pDepthAttachment->loadOp;
    if (r->colorAttachmentCount) last_parent = (r->pColorAttachments[0].imageView == g_tex[0].view);
    if (deny) return 0;
    if (active) errors++;""")
stub = once(stub, "#define passdbg_cur_id() 0", "#define passdbg_cur_id() trial_id")
stub = once(stub, "#define tex_aspect(t) VK_IMAGE_ASPECT_DEPTH_BIT",
            "#define tex_aspect(t) ((t)==&tex[3]?VK_IMAGE_ASPECT_DEPTH_BIT:VK_IMAGE_ASPECT_COLOR_BIT)")
stub += r"""
static VkResult create_view(VkImageViewCreateInfo *vci,VkImageView *out) {
    zview = (int)vci->subresourceRange.baseArrayLayer;
    slice_calls++;
    if(slice_fail) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out=(VkImageView)(uintptr_t)0x900;
    return VK_SUCCESS;
}
#define vkCreateImageView(d,info,a,out) create_view(info,out)
#define mln_swz_map(...) ((VkComponentMapping){0})
#define env_flag(x) 0
#define getenv(x) "0,1,2"
static int g_pd_suffix=-1, count_png;
static VkImage emitted[8];
static int zdump;
static void mln_pass_img_dump_one(int id, VkImage img, VkFormat fmt, uint32_t w,
        uint32_t h, uint32_t lv, uint32_t ly, int is3d) {
    if (id<0 || !img || !w || !h || !have_device()) return;
    if(g_pd_suffix<0 || g_pd_suffix>7) abort();
    emitted[g_pd_suffix]=img; count_png++;
    if(is3d) zdump=(int)ly;
}
"""
main = r"""
static int bad;
#define EXPECT(x) do { if(!(x)){ ++bad; printf("UNEXPECTED line %d: %s\n",__LINE__,#x); } } while(0)
static MlnRenderTargets setup(int nc,int depth) {
    MlnRenderTargets rt={0};
    memset(first,0,sizeof first); memset(second,0,sizeof second); g_tex=first;
    memset(tex,0,sizeof tex); memset(g_pd_imgs,0,sizeof g_pd_imgs);
    g_pd_img=VK_NULL_HANDLE; g_pd_natt=0;
    move_at=deny=lookups=begins=ends=active=errors=initcalls=slice_calls=slice_fail=trial_id=0;
    zview=zdump=last_load=last_parent=-1;
    for(int i=0;i<4;i++) {
        first[i].src=&tex[i];
        first[i].img=(VkImage)(uintptr_t)(0x1000+i);
        first[i].view=(VkImageView)(uintptr_t)(1+i);
        first[i].fmt=i==3?VK_FORMAT_D32_SFLOAT:VK_FORMAT_R8G8B8A8_UNORM;
        first[i].levels=first[i].layers=1; first[i].w=first[i].h=128;
        if(i<nc) rt.color[i]=&tex[i];
    }
    rt.color_count=nc; if(depth) rt.depth=&tex[3]; return rt;
}
static void finish(void) {
    EXPECT(active);
    vk_end_rendering(NULL);
    memset(emitted,0,sizeof emitted); count_png=0;
    mln_pass_img_dump();
    trial_id++;
}
static void moving(int dep,int relocating) {
    MlnRenderTargets rt=setup(dep?1:2,dep);
    move_at=relocating?2:0;
    vk_begin_render(NULL,&rt,1); finish();
    int current=g_tex[0].layout_ok, old=first[0].layout_ok;
    EXPECT(initcalls==2 && lookups==2 && g_tex[dep?3:1].layout_ok==1);
    vk_begin_render(NULL,&rt,2); finish();
    printf("%s move=%d live_C0=%d first_C0=%d inits_two_passes=%u\n",
        dep?"C0+D ":"C0+C1",relocating,current,old,initcalls);
    EXPECT(current==(!relocating || INDEXED));
    EXPECT(old==(!relocating || !INDEXED));
    EXPECT(initcalls==(relocating && !INDEXED?3:2));
}
static void evidence(void) {
    MlnRenderTargets rt=setup(3,0);
    vk_begin_render(NULL,&rt,1); finish(); EXPECT(count_png==3);
    rt.color[1]=NULL;
    vk_begin_render(NULL,&rt,2); finish();
    printf("sparse emitted=%d stale_C1=%d\n",count_png,emitted[1]==first[1].img);
    EXPECT(count_png==3 && emitted[1]==first[1].img);
    rt.color_count=0; rt.depth=&tex[3];
    vk_begin_render(NULL,&rt,3); finish();
    printf("depth_only emitted=%d stale_C0=%d\n",count_png,emitted[0]==first[0].img);
    EXPECT(count_png==1 && emitted[0]==first[0].img);
    rt=setup(0,1); deny=1; vk_begin_render(NULL,&rt,1);
    EXPECT(errors==1 && !active && last_load==VK_ATTACHMENT_LOAD_OP_CLEAR);
    int hc=g_tex[3].has_content;
    deny=0; vk_begin_render(NULL,&rt,2); finish();
    printf("denied_begin has_content=%d retry_LOAD=%d\n",hc,last_load==VK_ATTACHMENT_LOAD_OP_LOAD);
    EXPECT(hc==1 && last_load==VK_ATTACHMENT_LOAD_OP_LOAD && initcalls==1);
    rt=setup(1,0); g_tex[0].levels=4;
    rt.color_has_view[0]=1; rt.color_view[0].setmask=3;
    rt.color_view[0].level_min=2; slice_fail=1;
    vk_begin_render(NULL,&rt,1);
    printf("view_error calls=%d begins=%d parent=%d area=%u\n",slice_calls,begins,last_parent,initw);
    EXPECT(slice_calls==1 && begins==1 && last_parent==1 && initw==32);
    finish();
    for (int z=1;z<=3;z+=2) {
        rt=setup(1,0); first[0].levels=4; first[0].is3d=1; first[0].d3=8;
        first[0].w=first[0].h=8;
        rt.color_has_view[0]=1; rt.color_view[0].setmask=3;
        rt.color_view[0].level_min=2; rt.color_view[0].layer_min=z;
        vk_begin_render(NULL,&rt,1); finish();
        printf("3D depth=8 mip=2 request=%d view=%d dump=%d\n",z,zview,zdump);
        EXPECT(zview==1 && zdump==z && count_png==1);
        free(first[0].slice);
    }
}
int main(void) {
    moving(0,0); moving(1,0); moving(0,1); moving(1,1);
    if (!INDEXED) evidence();
    return bad?1:0;
}
"""

# Include the real upload function with a tiny fake tiler and recording sink.
stub = once(stub, "MlnVkSlice *slice;", """
    uint32_t upload_pending, upload_tried, depth, bc_bpp, src_fmt;
    uint32_t linear_up, up_row, up_pitch, up_hb, up_layers, up_stride;
    uint64_t upload_bytes, track_bytes;
    MlnVkSlice *slice;""")
stub += r"""
typedef struct { unsigned bw, bh, bpb; } FormatInfo;
typedef struct {
    unsigned width,height,depth,layers,levels,block_height_log2,block_depth_log2;
    const FormatInfo *fmt;
} TexLayout;
typedef struct {unsigned w,h,wb,hb,d,offset,block_height_log2,block_depth_log2;} LevelLayout;
typedef struct {VkBuffer buf; void *ptr; uint32_t off;} VkSpan;
static int g_tex_skip_fmt,g_tex_skip_size,g_texskip_log,g_tex_upload_fail,g_tex_uploads,g_bcdecodes,g_tex_bc;
static const FormatInfo fi_test={1,1,4};
static uint8_t pixels[256], staging[256];
static int copies, transient_calls, fail_at, bad_level, span_seen;
#define nvn_format_info(t) (&fi_test)
#define tegra_layout_init(...) ((void)0)
#define tegra_layer_size(...) 128u
#define mln_fnv(...) 11u
#define mln_guest_hash_layers(...) 19u
#define mln_tex_dump_bin(...) ((void)0)
#define mln_bc_decode(...) ((void)0)
#define tegra_deswizzle(...) ((void)0)
#define vkCmdCopyBufferToImage(...) (++copies)
static int vk_pages_changed(uint64_t addr,uint64_t n,uint32_t prev,uint32_t *now){
    span_seen=(int)n; *now=77; return 1;
}
static LevelLayout tegra_level(TexLayout *tl, unsigned lv){
    unsigned w=4>>lv; LevelLayout r={w,w,w,w,1,lv*64,0,0};
    if ((int)lv==bad_level) r.wb=0;
    return r;
}
static VkSpan vk_transient(uint64_t n, unsigned alignment){
    VkSpan r={0};
    if(n>sizeof staging) abort();
    if(++transient_calls!=fail_at){ r.buf=(VkBuffer)(uintptr_t)1; r.ptr=staging; }
    return r;
}
"""
upload = (block("static inline uint64_t mln_linear_track_bytes") +
          next(x for x in src.splitlines() if x.startswith("static inline uint64_t mln_track_len(")) + "\n" +
          block("static void vk_tex_upload_now_ex(MlnVkTex *e, int reload) {") +
          block("static void vk_tex_upload_now(MlnVkTex *e) {"))
upload_main = r"""
static void upload_trial(int badlv, int fail, int linear) {
    setup(0,0);
    MlnTexture *t=tex; MlnVkTex *e=first;
    t->storage_addr=(uint64_t)(uintptr_t)pixels; t->storage_size=sizeof pixels; t->format=0x25;
    t->flags=linear?0x10:0; t->stride=32; t->depth=1;
    e->w=e->h=4; e->levels=linear?1:2;
    fail_at=fail; bad_level=badlv;
    copies=transient_calls=g_tex_upload_fail=g_tex_uploads=span_seen=0;
    vk_tex_upload(e);
    int prior=transient_calls;
    vk_tex_upload(e);
    EXPECT(transient_calls==prior && e->upload_tried==1);
    printf("upload linear=%d invalid_mip=%d fail_staging=%d copies=%d success=%d content=%u gen=%u span=%d retry_calls=%d\n",
        linear,badlv,fail,copies,g_tex_uploads,e->has_content,e->wgen,span_seen,transient_calls-prior);
    if(linear) {
        EXPECT(copies==1 && span_seen==112 && e->upload_bytes==64 && e->has_content==1);
    } else if(badlv>=0) {
        EXPECT(copies==badlv && g_tex_uploads==1 && e->has_content==1 && g_tex_upload_fail==0);
    } else if(fail) {
        EXPECT(copies==fail-1 && g_tex_uploads==0 && e->has_content==0 && g_tex_upload_fail==1);
        EXPECT(e->wgen==(fail==2?77:0) && e->data_hash==(fail==2?19:0));
    } else {
        EXPECT(copies==2 && g_tex_uploads==1 && e->has_content==1);
    }
}
"""
main = once(main, "int main(void)", upload_main + "\nint main(void)")
main = once(main, "if (!INDEXED) evidence();", """
    if(!INDEXED){
        evidence();
        upload_trial(-1,0,1); upload_trial(-1,0,0);
        upload_trial(0,0,0); upload_trial(1,0,0);
        upload_trial(-1,1,0); upload_trial(-1,2,0);
    }""")

variant = once(begin, "MlnVkTex *att_tex[MLN_MAX_COLOR_ATTACH], *dtex = NULL;",
               "uint32_t att_tex[MLN_MAX_COLOR_ATTACH]; MlnVkTex *dtex = NULL;")
variant = once(variant, "att_tex[i] = t;", "att_tex[i] = (uint32_t)(t - g_tex) + 1;")
variant = once(variant, "MlnVkTex *t = att_tex[i];",
               "MlnVkTex *t = att_tex[i] && att_tex[i] <= g_ntex ? &g_tex[att_tex[i]-1] : NULL;")


def run():
    inc = mod.find_vk_include()
    if not inc:
        sys.exit("Set NX2M_VK_INCLUDE to a folder containing vulkan/vulkan_core.h.")
    with tempfile.TemporaryDirectory(prefix="nx-review3-") as tmp:
        wd = Path(tmp)
        headers = wd / "nvn" / "mln"
        headers.mkdir(parents=True)
        for file in ("mln.h", "mln_obj.h", "mln_lower.h"):
            shutil.copyfile(Path(mod.SRC) / file, headers / file)
        for d in ("vulkan", "vk_video"):
            (wd / d).mkdir()
            for header in (Path(inc) / d).glob("*.h"):
                shutil.copyfile(header, wd / d / header.name)
        (wd / "hle.h").write_text(mod.BRIDGE, encoding="utf-8")
        for i, body in enumerate((begin, variant)):
            text = "\n".join([f"#define INDEXED {i}", stub, upload, slice_view, split, body, dump, main])
            (wd / f"case{i}.c").write_text(text, encoding="utf-8")
        if os.name == "nt":
            vc = mod.find_vcvars()
            if not vc and not shutil.which("cl"):
                sys.exit("Set VCVARS64 to vcvars64.bat or use an x64 Developer PowerShell.")
            batch = "@echo off\n"
            if vc:
                batch += 'call "%VC_FOR_REVIEW%" >nul || exit /b 1\n'
            batch += 'cd /d "%~dp0"\n'
            for i in (0, 1):
                batch += f"cl /nologo /utf-8 /std:c11 /Od /I. /Fe:case{i}.exe case{i}.c || exit /b 1\n"
            (wd / "build.cmd").write_text(batch, encoding="ascii")
            subprocess.run(["cmd.exe", "/d", "/c", "build.cmd"], cwd=tmp, check=True,
                           env=dict(os.environ, VC_FOR_REVIEW=vc or ""), timeout=180)
        else:
            for i in (0, 1):
                subprocess.run(["cc", "-std=c11", "-O0", "-I.", "-o", f"case{i}", f"case{i}.c"],
                               cwd=tmp, check=True, timeout=120)
        for i, tag in enumerate(("1e53d52 (base)", "index+1 (temporary comparison only)")):
            print("\n" + tag, flush=True)
            name = f"case{i}" + (".exe" if os.name == "nt" else "")
            subprocess.run([str(wd / name)], cwd=tmp, check=True, timeout=20)
    print("OBSERVED base witnesses and index comparison. These are host models only.")


if __name__ == "__main__":
    run()
