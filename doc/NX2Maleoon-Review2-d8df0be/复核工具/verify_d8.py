"""Offline review checks for NX2Maleoon d8df0be. Run on a trusted checkout.
Usage (from the project root, MSVC x64 developer shell or system cc):
    python -B path/to/verify_d8.py
    python -B path/to/verify_d8.py --vk-include <Vulkan include directory>
Option: --python-only to skip C tests. No device, network, assets or repo writes.
Returns 1 while any acceptance criterion fails. This is expected on d8df0be.
"""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
ROOT = Path.cwd()
SRC = ROOT / "backends/BOTW2MaleoonNative/overlay/runtime/nvn/mln"
failed = []

def result(ok, name, note=""):
    print("PASS" if ok else "FAIL", name, note, flush=True)
    if not ok:
        failed.append(name)

def indexes(work):
    sys.path.insert(0, str(ROOT / "tools"))
    import passdbg_cli as cli
    def frame(ids, fs="123456780000000a", modern=True):
        geom = " vp 0.0,0.0,800.0x450.0 sc 0,0,800x450 tgt 800x450" if modern else ""
        return "".join(f"pass {n}: 1 draws\n  c0: ser 1 800x450 nvnfmt 0x25 vk 37\n"
                       f"  draw: vs 1111111111111111 fs {fs} blend 0x0 colour mask 0xf count 3{geom}\n"
                       for n in ids)
    def run(a, b):
        files = [work / "a.txt", work / "b.txt"]
        for file, body in zip(files, (a, b)):
            file.write_text(body, encoding="utf-8")
        lines, code = cli.agg_report([str(files[0])], [str(files[1])])
        return code, "\n".join(x for x in lines if x.startswith("FS "))
    baseline = frame([0])
    code, rows = run(baseline, baseline)
    result(code == 0 and "delta=+0" in rows, "D2-identical")
    for tag, a, b in [("gap", frame([0, 2]), frame([0, 1, 2])),
                      ("duplicate", frame([0, 0]), baseline),
                      ("short-fs", frame([0], "12345678"), baseline)]:
        code, rows = run(a, b)
        result(code == 2 and not rows, "D2-"+tag, "exit=%s %s" % (code, rows))
    code, rows = run(frame([0], modern=False), baseline)
    result(code == 0 and "delta=+0" in rows and "几何信息不同" not in rows
           and any(x in rows for x in ("未知","缺项","缺失","不可比","不完整")),
           "D2-missing-geometry", rows)
    code, rows = run(baseline.replace("count 3","count 7"), baseline)
    result(code == 0 and "几何信息不同" in rows, "D2-real-geometry-difference", rows)

BRIDGE = """#pragma once
#include <stdio.h>
typedef struct Cpu Cpu;
typedef void (*HostFn)(void);
#define LOG(...) fprintf(stderr, __VA_ARGS__)
"""
HARNESS = r"""
#include "nvn/mln/mln_lower.h"
#include <stdlib.h>
#include <string.h>
static MlnTexture A, B, Z;
static MlnProgram program;
static char trace[40];
static int pos, err;
static unsigned active;
static void mark(char c) { if(pos<39) {trace[pos++]=c; trace[pos]=0;} else err=1; }
static void begin(void *u,const MlnRenderTargets *rt,uint32_t id){
 if(active || !id) err=1;
 active=id; mark(rt->color[0]==&A?'A':rt->color[0]==&B?'B':'?');
}
static void end(void *u,uint32_t id) { if(active!=id) err=1; active=0; mark('E'); }
static void draw(void *u,const MlnLowerDraw *d,const MlnLowerState *st) {
 if(!active || d->rt_index!=active) err=1;
 mark('D');
}
static void color(void *u,uint32_t i,const float c[4],uint32_t mask,int32_t x,int32_t y,int32_t w,int32_t h) {
 if(!active || i || mask!=15 || x!=4 || y!=5 || w!=20 || h!=12) err=1;
 mark('C');
}
static void depth(void *u,uint32_t en,float z,uint32_t sv,uint32_t sm,int32_t x,int32_t y,int32_t w,int32_t h) {
 if(!active || !en || z!=1 || x!=4 || y!=5 || w!=20 || h!=12) err=1;
 mark('Z');
}
static void cleartex(void *u,MlnTexture *t,const MlnTextureView *v,bool hv,const int32_t region[6],const float c[4],uint32_t mask) {
 if(active || t!=&B) err=1;
 mark('T');
}
static void dispatch(void *u,uint64_t pg,uint32_t x,uint32_t y,uint32_t z,const MlnLowerState *st) {
 if(active || x!=2 || y!=3 || z!=1) err=1;
 mark('X');
}
static int scope(int variant,const char *expected) {
 MlnLowerer *l=calloc(1,sizeof *l);
 MlnCmdBuffer *b=mlnCmdBufferCreate();
 MlnLowerHooks h={0};
 MlnRenderTargets rt={0};
 float c[4]={0,0,0,1}; int32_t area[6]={0,0,0,32,32,1};
 if(!l || !b) return 1;
 h.begin_render=begin; h.end_render=end; h.draw=draw;
 h.clear_color=color; h.clear_depth_stencil=depth; h.clear_texture=cleartex; h.dispatch=dispatch;
 pos=err=active=0; trace[0]=0;
 A.format=B.format=0x1a; Z.format=0x2c; A.samples=B.samples=Z.samples=1;
 rt.color_count=1; rt.color[0]=&A; rt.depth=&Z;
 mlnLowererInit(l,&h);
 mlnCmdBufferBegin(b); mlnCmdBindProgram(b,&program); mlnCmdSetRenderTargets(b,&rt);
 mlnCmdSetScissor(b,4,5,20,12); mlnCmdDraw(b,4,0,3,0,1);
 switch(variant) {
 case 0: mlnCmdClearColor(b,0,c,15); break;
 case 1: mlnCmdClearDepthStencil(b,1,1,0,255); break;
 case 2: rt.color[0]=&B; mlnCmdSetRenderTargets(b,&rt); break;
 case 3: mlnCmdClearTexture(b,&B,NULL,false,area,c,15); break;
 case 4: mlnCmdDispatch(b,2,3,1); break;
 }
 mlnCmdDraw(b,4,0,3,0,1); mlnCmdBufferEnd(b);
 if(mlnLowerSubmit(l,b)!=2 || strcmp(trace,expected) || active) err=1;
 printf("hooks %d: %s expected %s %s\n",variant,trace,expected,err?"FAIL":"PASS");
 mlnCmdBufferDestroy(b); mlnLowererDestroy(l); free(l); return err;
}
int main(void) {
 int a=mlnCmdSelftest(); int b=mlnObjSelftest(); int c=mlnLowerSelftest();
 int d=0;
 d+=scope(0,"ADCDE"); d+=scope(1,"ADZDE"); d+=scope(2,"ADEBDE");
 d+=scope(3,"ADETADE"); d+=scope(4,"ADEXADE");
 printf("cmd=%d obj=%d lower=%d hooks_failed=%d\n",a,b,c,d);
 return a||b||c||d;
}
"""
def native(work):
    sub = work / "nvn/mln"
    sub.mkdir(parents=True)
    for name in ("mln.h","mln_obj.h","mln_lower.h","mln_obj.c","mln_cmd.c","mln_lower.c"):
        shutil.copyfile(SRC / name, sub / name)
    (work / "hle.h").write_text(BRIDGE, encoding="utf-8")
    (work / "check.c").write_text(HARNESS, encoding="utf-8")
    sources = ["check.c","nvn/mln/mln_cmd.c","nvn/mln/mln_obj.c","nvn/mln/mln_lower.c"]
    def build(tag):
        exe = work / (tag + (".exe" if os.name=="nt" else ""))
        if os.name=="nt":
            cmd=["cl.exe","/nologo","/utf-8","/std:c11","/Od","/Fe:"+exe.name]+sources+["/link","/STACK:16777216"]
        else:
            cmd=["cc","-std=c11","-O0","-o",exe.name]+sources
        # All output, including the temporary source variant, stays under work.
        subprocess.run(cmd, cwd=work, check=True)
        ret = subprocess.run([str(exe)],cwd=work,timeout=30)
        result(ret.returncode==0,tag,"exit=%d" % ret.returncode)
    build("original")
    lower=sub/"mln_lower.c"
    lines=lower.read_text(encoding="utf-8").splitlines()
    # Only change four checks inside the COPY of the self-test. No production edits.
    edits={640:("CHK(L->stats.scopes == 2);","L->stats.scopes == 1"),
           644:("CHK(m.begin == 2 && m.end == 2);","m.begin == 1 && m.end == 1"),
           645:("CHK(m.begin_ids[0] == 1 && m.end_ids[0] == 1 && m.begin_ids[1] == 2 && m.end_ids[1] == 2);",
                "m.begin_ids[0] == 1 && m.end_ids[0] == 1"),
           652:("CHK(m.draw_scope[0] == 1 && m.draw_scope[2] == 1 && m.draw_scope[3] == 2 && m.draw_scope[4] == 2);",
                " && ".join("m.draw_scope[%d] == 1" % i for i in range(5)))}
    if any(len(lines)<n or lines[n-1].strip()!=old for n,(old,new) in edits.items()):
        print("SKIP: test text differs from d8df0be. No variant generated.")
        return
    for n,(_,new) in edits.items():
        lines[n-1]="    CHK("+new+");"
    lower.write_text("\n".join(lines)+"\n",encoding="utf-8")
    build("test_only_variant")


# Optional isolated checks for the exact C function bodies in the reviewed version.
VK_STUB = r"""
#include "nvn/mln/mln_lower.h"
#include <vulkan/vulkan_core.h>
#include <string.h>
static unsigned g_hook_begin,g_hook_draw,g_hook_clear,g_wb_scope_c0,g_wb_scope_d0,g_wb_scope_vs,g_wb_scope_fs;
static unsigned g_wb_scope_vp[4],g_wb_scope_sc[4],g_ra_w,g_ra_h,g_ra_cmask,g_ra_ncolor,g_ra_depth_asp,g_ra_addr0;
static unsigned g_dup_of[8],g_dup_sv[8],g_noview_logged,g_dup_passes,g_sv_passes,g_sv_log,g_rtv_probe;
static VkFormat g_ra_dsf,g_ra_cf[8],g_pd_fmt;
static VkImage g_pd_img;
static int g_pd_id,g_pd_w,g_pd_h,active,begins,ends,errors,loadok,lookup;
typedef struct { MlnTexture *tex; unsigned w,h,fmt,vk; } PassdbgAtt;
typedef struct { VkImage img; VkImageView view; VkFormat fmt; unsigned w,h,levels,layers,is3d,gpu_owned,has_content; } MlnVkTex;
static MlnVkTex g_tex[4]; static MlnTexture tex[4];
static unsigned mip,layer,initw,reopenw,inith,reopenh;
static MlnVkTex *vk_tex_get(MlnTexture *t) { if(t==&tex[3]&&!active)lookup++; return g_tex+(t-tex); }
static VkImageView vk_tex_slice_view(MlnVkTex *t,unsigned lv,unsigned ly,VkFormat f){
 if(t==g_tex){mip=lv;layer=ly;} return t->view;
}
static void vk_end_rendering(VkCommandBuffer cb){ if(!active)errors++;active=0;ends++; }
static int vk_begin_rendering(VkCommandBuffer cb,const VkRenderingInfo *r,const VkFormat *fs,VkFormat ds,VkSampleCountFlagBits count) {
 if(active)errors++;active=1;
 if(begins++==0){initw=r->renderArea.extent.width;inith=r->renderArea.extent.height;}
 else {reopenw=r->renderArea.extent.width;reopenh=r->renderArea.extent.height;
   loadok=1;
   for(unsigned i=0;i<r->colorAttachmentCount;i++)if(r->pColorAttachments[i].loadOp!=VK_ATTACHMENT_LOAD_OP_LOAD)loadok=0;
   if(r->pDepthAttachment && r->pDepthAttachment->loadOp!=VK_ATTACHMENT_LOAD_OP_LOAD)loadok=0;
 }
 return 1;
}
#undef LOG
#define LOG(...)
#define MISS(x) (errors++)
#define vk_on() 1
#define have_device() 1
#define vk_rendering_active() active
#define vk_cmd() VK_NULL_HANDLE
#define vk_full_barrier(...)
#define mln_wb_queue_scope(...)
#define mln_wb_scope_reset()
#define VDBG(...)
#define vk_tex_flush_pending()
#define prt_probe(...)
#define mln_twatch_hit(...) 0
#define vk_format(...) VK_FORMAT_UNDEFINED
#define mln_wb_scope_add_idx(...)
#define passdbg_armed() 1
#define mln_load_check(...)
#define tex_aspect(t) VK_IMAGE_ASPECT_DEPTH_BIT
#define ring_push(...)
#define passdbg_pass_begin(...)
#define passdbg_cur_id() 0
"""
VK_MAIN = r"""
static int trial(unsigned lv,unsigned dep,unsigned second,unsigned want) {
 MlnRenderTargets rt={0}; MlnLowerState st={0};
 active=begins=ends=errors=loadok=lookup=0; mip=layer=initw=inith=reopenw=reopenh=0;
 memset(g_tex,0,sizeof g_tex);
 for(int i=0;i<4;i++) {
  g_tex[i].view=(VkImageView)(uintptr_t)(i+1);
  g_tex[i].w=g_tex[i].h=i==1?second:i==2?dep:1024;
  g_tex[i].fmt=i==2?VK_FORMAT_D32_SFLOAT:VK_FORMAT_R8G8B8A8_UNORM;
  g_tex[i].levels=i?1:4;g_tex[i].layers=i?1:8;
 }
 rt.color_count=second?2:1; rt.color[0]=&tex[0]; rt.color_has_view[0]=1;
 rt.color_view[0].setmask=3;rt.color_view[0].level_min=lv;rt.color_view[0].layer_min=3;
 if(second)rt.color[1]=&tex[1]; if(dep)rt.depth=&tex[2];
 st.tex[1][0].valid=1;st.tex[1][0].texture=&tex[3];
 vk_begin_render(NULL,&rt,1);
 vk_pass_break_for_upload(&st);
 int fail=errors||begins!=2||ends!=1||!active||lookup!=1||!loadok||mip!=lv||layer!=3||
          initw!=want||inith!=want||reopenw!=want||reopenh!=want;
 printf("C0 L%u layer%u depth=%u C1=%u begin=%ux%u resume=%ux%u LOAD=%d ceiling=%u %s\n",
        mip,layer,dep,second,initw,inith,reopenw,reopenh,loadok,want,fail?"FAIL":"PASS");
 vk_end_rendering(NULL); return fail;
}
static int swz(unsigned fmt) {
 static int table[131072]; memset(table,255,sizeof table);
 int diff=0,unique=0;
 for(unsigned i=0;i<1296;i++){
   unsigned n=i,s[4],sig;
   for(int j=0;j<4;j++){s[j]=n%6;n/=6;}
   VkComponentMapping x=mln_swz_map_fmt(s,fmt,&sig);
   if(sig>=131072)return 1;
   int map=x.r+16*x.g+256*x.b+4096*x.a;
   if(table[sig]==-1)unique++;
   else if(table[sig]!=map)diff++;
   table[sig]=map;
 }
 printf("swz fmt=0x%x keys=%d conflicting mappings=%d\n",fmt,unique,diff);
 return diff!=0;
}
int main(void) {
 int fail=swz(0x25); fail+=swz(0x19);
 fail+=trial(0,0,0,1024); fail+=trial(2,0,0,256);
 fail+=trial(2,128,0,128); fail+=trial(0,0,512,512);
 return fail?1:0;
}
"""
def vk_checks(work, headers):
    include=Path(headers).resolve()
    if not (include/"vulkan/vulkan_core.h").is_file():
        raise SystemExit("Need a Vulkan include root containing vulkan/vulkan_core.h and vk_video/")
    # Isolate the Vulkan API headers from a cross-SDK's libc headers.
    for folder in ("vk_video","vulkan"):
        if (include/folder).is_dir():
            for header in (include/folder).glob("*.h"):
                (work/folder).mkdir(exist_ok=True)
                shutil.copyfile(header,work/folder/header.name)
    include=work
    s=(SRC/"mln_vk.c").read_text(encoding="utf-8")
    def body(start, end):
        i=s.index(start)
        return s[i:s.index(end,i)]+"\n"
    parts=[VK_STUB,body("static int mln_fmt_alpha_one(", "static VkComponentMapping mln_swz_map("),
           body("static VkRenderingInfo g_rb_ri;", "\n}\n") + "}\n",
           body("static void vk_begin_render(void *u, const MlnRenderTargets *rt, uint32_t scope_id) {", "\n}\n") + "}\n",
           VK_MAIN]
    (work/"extent.c").write_text("\n".join(parts),encoding="utf-8")
    exe=work/("extent.exe" if os.name=="nt" else "extent")
    if os.name=="nt":
        cmd=["cl.exe","/nologo","/utf-8","/std:c11","/Od","/I"+str(include),"/Fe:"+exe.name,"extent.c"]
    else:
        cmd=["cc","-std=c11","-O0","-I"+str(include),"-o",exe.name,"extent.c"]
    subprocess.run(cmd,cwd=work,check=True)
    ret=subprocess.run([str(exe)],cwd=work,timeout=30)
    result(ret.returncode==0,"vk-mock","exit=%d" % ret.returncode)

if __name__=="__main__":
    if not SRC.is_dir() or not (ROOT/"tools/passdbg_cli.py").is_file():
        raise SystemExit("Run from NX2Maleoon root")
    use_vk = len(sys.argv)==3 and sys.argv[1]=="--vk-include"
    if not use_vk and sys.argv[1:] not in ([],["--python-only"]):
        raise SystemExit("Usage: python -B verify_d8.py [--python-only | --vk-include INCLUDE_DIR]")
    with tempfile.TemporaryDirectory(prefix="nx2m-check-") as t:
        indexes(Path(t))
        if "--python-only" not in sys.argv:
            native(Path(t))
            if use_vk:
                vk_checks(Path(t),sys.argv[2])
    print("Unmet criteria:",", ".join(failed) if failed else "none")
    raise SystemExit(int(bool(failed)))
