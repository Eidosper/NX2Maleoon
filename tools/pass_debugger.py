#!/usr/bin/env py -3.13
# -*- coding: utf-8 -*-
"""
BOTW Pass 调试器 (PC 端) —— 按 pass 查看与停绘。

和 layer_debugger.py 的区别
---------------------------
* layer_debugger 按「层」= 一个 fs key 停绘；这个工具按「pass」停绘：
  一个 pass 里的所有 draw（所有 fs）一起停 / 一起恢复。
* 还能展开看每个 pass 的 draw 列表（fs key、blend、colour mask、顶点数）
  和附件（c0..c5 / depth 的 ser、尺寸、vk 格式）。
* 数据源是 pass dump 的 index.txt：
    - 设备上：/data/storage/el2/base/haps/entry/files/android/passdump/f<帧>/index.txt
    - 本地：work/cap-now/pd11312/f11312/index.txt 这类
  停绘仍然走现有 skipfs（按 fs key 前 8 位，热重载即时生效），不改 native。

注意
----
* pass 编号只是 index.txt 里的编号；每帧/每次会话都可能漂移。真正写进 skipfs 的是 fs key，
  所以按 pass 停绘 = 把这个 pass 里出现过的所有 fs key 前缀一起写进 skipfs。
* 同一个 fs 可能出现在多个 pass；停掉它会连带停掉其它 pass 里的同 fs draw（按钮上会标 *）。
* 停绘只影响绘制，不改变 pass 的 clear/load；要验证 clear 行为得看 native 日志或 dump。

用法
----
    py -3.13 D:\\NX2Maleoon\\tools\\pass_debugger.py
"""
import csv
import os
import re
import sys
import time
import subprocess
import tempfile
import tkinter as tk
import tkinter.font as tkfont
from tkinter import ttk, messagebox, scrolledtext, filedialog, simpledialog

BUNDLE_DEFAULT = "nx2h.ujx94pc.botw"
REMOTE_DIR = "/data/storage/el2/base/haps/entry/files/android"
HDC_CANDIDATES = [
    r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\toolchains\hdc.exe",
    r"C:\Users\Ei\AppData\Local\Programs\HapKit\resources\toolchains\hdc.exe",
    "hdc",
]

SHADER_CSV = os.path.join(os.path.dirname(os.path.abspath(__file__)), "shader_notes.csv")


def load_shader_notes(path=SHADER_CSV):
    """读取 shader_notes.csv（列：fs_key,说明,来源）。

    同一 fs_key 允许出现多行（多次测试/多处来源），全部按文件顺序保留，悬停时同时显示。
    文件缺失或读失败时返回空表（不崩，只是没有悬停提示）。
    """
    notes = {}
    try:
        with open(path, "r", encoding="utf-8-sig", newline="") as f:
            for row in csv.DictReader(f):
                key = (row.get("fs_key") or "").strip().lower()
                desc = (row.get("说明") or "").strip()
                src = (row.get("来源") or "").strip()
                if not re.fullmatch(r"[0-9a-f]{8}", key) or not desc:
                    continue
                notes.setdefault(key, []).append((desc, src))
    except FileNotFoundError:
        pass
    except Exception as e:
        print(f"[pass_debugger] 读取 {path} 失败: {e!r}", file=sys.stderr)
    return notes


# fs key（8 位十六进制）→ [(说明, 来源), ...]；数据源 tools\shader_notes.csv，改说明只改 CSV 不改代码
SHADER_NOTES = load_shader_notes()


def find_hdc():
    for c in HDC_CANDIDATES:
        if c == "hdc":
            return c
        if os.path.isfile(c):
            return c
    return HDC_CANDIDATES[-1]


# --------------------------------------------------------------------------- hdc
class Hdc:
    def __init__(self, exe, bundle, log):
        self.exe = exe
        self.bundle = bundle
        self.log = log
        self.work = tempfile.mkdtemp(prefix="botw_passes_")

    def _run(self, args, timeout=25):
        try:
            p = subprocess.run([self.exe] + args, cwd=self.work,
                               capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=timeout)
            out = ((p.stdout or "") + (p.stderr or "")).strip()
            self.log(f"$ hdc {' '.join(args[:4])}{' ...' if len(args) > 4 else ''}\n{out[:600] or '(no output)'}")
            return p.returncode, out
        except subprocess.TimeoutExpired:
            self.log("hdc 超时")
            return -1, "timeout"
        except FileNotFoundError:
            self.log(f"找不到 hdc: {self.exe}")
            return -1, "hdc not found"

    def targets(self):
        rc, out = self._run(["list", "targets"])
        return [l.strip() for l in out.splitlines() if l.strip() and "Empty" not in l]

    def shell(self, cmd, timeout=20):
        return self._run(["shell", cmd], timeout=timeout)

    def recv_text(self, remote_name):
        remote = f"{REMOTE_DIR}/{remote_name}"
        fp = os.path.join(self.work, remote_name)
        os.makedirs(os.path.dirname(fp), exist_ok=True)  # (hdc does not create local folders: passdump/f<N>/index.txt)
        rc, out = self._run(["file", "recv", "-b", self.bundle, remote, fp])
        if rc == 0 and os.path.isfile(fp):
            with open(fp, "rb") as f:
                return True, f.read()
        return False, out.encode("utf-8", "replace")

    def send_bytes(self, data, remote_name):
        local = "_up_" + remote_name
        fp = os.path.join(self.work, local)
        with open(fp, "wb") as f:
            f.write(data)
        remote = f"{REMOTE_DIR}/{remote_name}"
        rc, out = self._run(["file", "send", "-b", self.bundle, local, remote])
        return rc == 0, out


# --------------------------------------------------------------------------- index 解析
class Pass:
    __slots__ = ("num", "size", "draws", "colors", "depth", "draw_list", "inputs", "fs_list")

    def __init__(self, num):
        self.num = num
        self.size = ""
        self.draws = 0
        self.colors = []      # [(idx, ser, w, h, fmt, vk)]
        self.depth = None     # (ser, w, h, vk)
        self.draw_list = []   # [(vs, fs, blend, cmask, count)]
        self.inputs = []      # [(idx, ser, w, h, fmt, vk)]
        self.fs_list = []     # unique fs prefixes in draw order


RE_PASS = re.compile(r"^(?:f\d+\s+)?pass\s+(\d+):\s+(\d+)\s+draws")
RE_PASS_OLD = re.compile(r"^p(\d+)\s+(\d+)x(\d+)\s+colour\s+(\d+).*?draws\s+(\d+)")
RE_COL = re.compile(r"^\s+c(\d+):\s+ser\s+(\d+)\s+(\d+)x(\d+)\s+nvnfmt\s+(\S+)\s+vk\s+(\d+)")
RE_DEP = re.compile(r"^\s+depth:\s+ser\s+(\d+)\s+(\d+)x(\d+)\s+vk\s+(\d+)")
RE_DRAW = re.compile(r"^\s+draw:\s+vs\s+(\w+)\s+fs\s+(\w+)")
RE_DRAW_OLD = re.compile(r"^\s+draw\s+prim\s+(\d+)\s+count\s+(\d+).*?\bfs\s+([0-9a-f]{16})")
RE_IN = re.compile(r"^\s+in(\d+):\s+ser\s+(\d+)\s+(\d+)x(\d+)\s+nvnfmt\s+(\S+)\s+vk\s+(\d+)")


def _field(line, name, default=""):
    m = re.search(r"\b" + re.escape(name) + r"\s+(\S+)", line)
    return m.group(1) if m else default


def parse_index(text):
    """解析新格式 (f11312) 与旧格式 (pd) 的 index.txt，返回 [Pass]。"""
    passes = []
    cur = None
    for ln in text.splitlines():
        m = RE_PASS.match(ln)
        if m:
            cur = Pass(int(m.group(1)))
            cur.draws = int(m.group(2))
            passes.append(cur)
            continue
        m = RE_PASS_OLD.match(ln)
        if m:
            cur = Pass(int(m.group(1)))
            cur.size = f"{m.group(2)}x{m.group(3)}"
            cur.draws = int(m.group(5))
            passes.append(cur)
            continue
        if cur is None:
            continue
        m = RE_COL.match(ln)
        if m:
            cur.colors.append((int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4)), m.group(5), int(m.group(6))))
            continue
        m = RE_DEP.match(ln)
        if m:
            cur.depth = (int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4)))
            continue
        m = RE_IN.match(ln)
        if m:
            cur.inputs.append((int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4)), m.group(5), int(m.group(6))))
            continue
        m = RE_DRAW.match(ln)
        if m:
            vs, fs = m.group(1), m.group(2)
            blend = _field(ln, "blend")
            cmask = ""
            mc = re.search(r"colour mask\s+(\S+)", ln)
            if mc:
                cmask = mc.group(1)
            cnt = ""
            mcnt = re.search(r"count\s+(\d+)", ln)
            if mcnt:
                cnt = mcnt.group(1)
            cur.draw_list.append((vs, fs, blend, cmask, cnt))
            if fs and fs != "-" and fs[:8] not in cur.fs_list:
                cur.fs_list.append(fs[:8])
            if not cur.size:
                # 新格式没有 pass 尺寸行，用附件推
                if cur.colors:
                    cur.size = f"{cur.colors[0][2]}x{cur.colors[0][3]}"
                elif cur.depth:
                    cur.size = f"{cur.depth[1]}x{cur.depth[2]}"
            continue
        m = RE_DRAW_OLD.match(ln)
        if m:
            fs = m.group(3)
            if fs[:8] not in cur.fs_list:
                cur.fs_list.append(fs[:8])
            cur.draw_list.append(("", fs, _field(ln, "blend"), "", m.group(2)))
    return passes


def parse_skipfs(raw: bytes):
    s = raw.decode("utf-8", errors="replace")
    for ch in "\n\r \t":
        s = s.replace(ch, ",")
    return [p.strip() for p in s.split(",") if p.strip()]


def parse_attctl(raw: bytes):
    """attctl: 'fsprefix:hexmask,fs2:mask' -> {fs: mask} (bit0=c0, bit1=c1, ...)."""
    d = {}
    s = raw.decode("utf-8", errors="replace")
    for part in re.split(r"[,\n\r\t ]+", s):
        if ":" not in part:
            continue
        k, m = part.split(":", 1)
        try:
            d[k.strip()] = int(m.strip(), 16)
        except ValueError:
            pass
    return d


def fmt_attctl(d):
    return ",".join(f"{k}:{m:x}" for k, m in d.items() if m)


# --------------------------------------------------------------------------- GUI
class App:
    def __init__(self, root):
        self.root = root
        root.title("BOTW Pass 调试器 — 按 pass 查看 / 停绘 (skipfs)")
        root.geometry("1180x800")
        self.hdc = None
        self.passes = []
        self.skip = []
        self.att = {}            # fs prefix -> attachment mask (bit0=c0 ...)
        self.ctl = []            # b267: drawctl tokens, e.g. "p37:d4fa32da" / "p37:*" (per-pass skip)
        self.pass_buttons = {}   # pass num -> button
        self.fs_items = {}       # fs prefix -> [(canvas, rect_id, text_id, pass num)]（右栏 canvas 上的 shader 方块）
        self.c_items = {}        # (pass num, color idx) -> (canvas, rect_id, text_id)
        self._canvases = []      # [(Pass, canvas)]（窗口缩放时重绘）
        self._pass_by_num = {}
        self.busy = False
        self._win_w = 1180       # 最近一次主窗口宽度（像素）
        self._resize_job = None
        self._last_canvas_w = -1
        # 右栏 canvas 绘制参数（几百个 pass、上千个方块：用 canvas item 而不是 tk.Button，创建/重排快 5~7 倍）
        self._f8 = tkfont.Font(family="Consolas", size=8)
        self._rowh = 22
        self._cellw = max(72, self._f8.measure("00000000*") + 16)
        self._bg = root.cget("background")
        self._tip = None         # shader 悬停提示气泡（无说明的 key 不弹）
        self._tip_label = None
        self._tip_text = ""

        top = ttk.Frame(root, padding=(8, 6))
        top.pack(fill="x")
        ttk.Label(top, text="hdc:").pack(side="left")
        self.hdc_var = tk.StringVar(value=find_hdc())
        ttk.Entry(top, textvariable=self.hdc_var, width=56).pack(side="left", padx=(2, 8))
        ttk.Label(top, text="bundle:").pack(side="left")
        self.bundle_var = tk.StringVar(value=BUNDLE_DEFAULT)
        ttk.Entry(top, textvariable=self.bundle_var, width=20).pack(side="left", padx=(2, 8))
        ttk.Button(top, text="连接/检测", command=self.connect).pack(side="left")

        bar = ttk.Frame(root, padding=(8, 4))
        bar.pack(fill="x")
        ttk.Button(bar, text="从设备拉最新 index", command=self.pull_latest).pack(side="left", padx=2)
        ttk.Button(bar, text="抓一帧 dump (下一帧)", command=self.request_dump).pack(side="left", padx=2)
        ttk.Button(bar, text="打开本地 index.txt", command=self.open_local).pack(side="left", padx=2)
        ttk.Button(bar, text="读取当前 skipfs", command=self.pull_skipfs).pack(side="left", padx=2)
        ttk.Button(bar, text="读取 attctl", command=self.pull_attctl).pack(side="left", padx=2)
        ttk.Button(bar, text="读取 drawctl", command=self.pull_drawctl).pack(side="left", padx=2)
        ttk.Button(bar, text="全部恢复", command=self.restore_all).pack(side="left", padx=2)
        ttk.Label(bar, text="过滤 pass/fs:").pack(side="left", padx=(10, 2))
        self.filter_var = tk.StringVar()
        ent = ttk.Entry(bar, textvariable=self.filter_var, width=18)
        ent.pack(side="left")
        ent.bind("<Return>", lambda e: self.render_list())
        ent.bind("<KeyRelease>", lambda e: self.render_list())
        ttk.Button(bar, text="应用", command=self.render_list).pack(side="left", padx=2)
        self.stat = ttk.Label(bar, text="未连接", foreground="#888")
        self.stat.pack(side="left", padx=10)

        hint = ttk.Label(root, text=(
            "数据源 = passdump 的 index.txt（新格式 f11312 或旧格式 pd 均可）。\n"
            "「停绘 pass」= 把这个 pass 里所有 fs key 前缀写进 skipfs；「恢复」= 从 skipfs 移除。\n"
            "红色 = 已停绘；灰色 = 正常。同一 fs 出现在多个 pass 时按钮标 *（停它会连带影响别处）。\n"
            "左键 shader 方块 = 全局停绘该 fs（skipfs）；Ctrl+左键 = 只停本 pass 里的这个 fs（drawctl p<pass>:<fs>）。\n"
            "右键 pass 按钮 = 复制整个 pass 信息（含 shader 与附件）；右键 shader 按钮 = 复制 p<pass>:<shader>。\n"
            "紫色 = drawctl 已停（仅该 pass）；p<pass>:<shader> 也可直接贴给 passdbg_cli.py drawctl。"
        ), foreground="#555", wraplength=1140, justify="left")
        hint.pack(fill="x", padx=10, pady=(2, 4))

        wrap = ttk.Frame(root)
        wrap.pack(fill="both", expand=True, padx=8, pady=4)
        canvas = tk.Canvas(wrap, highlightthickness=0)
        self.canvas = canvas
        scroll = ttk.Scrollbar(wrap, orient="vertical", command=canvas.yview)
        self.list_frame = ttk.Frame(canvas)
        self.list_frame.bind("<Configure>", lambda e: canvas.configure(scrollregion=canvas.bbox("all")))
        self._list_win = canvas.create_window((0, 0), window=self.list_frame, anchor="nw")
        # 列表宽度跟随画布宽度（仅宽度真的变了才设置，避免多余 Configure 风暴）
        canvas.bind("<Configure>", self._on_canvas_configure)
        canvas.configure(yscrollcommand=scroll.set)
        canvas.pack(side="left", fill="both", expand=True)
        scroll.pack(side="right", fill="y")
        canvas.bind_all("<MouseWheel>", lambda e: canvas.yview_scroll(int(-1 * (e.delta / 120)), "units"))

        self.logbox = scrolledtext.ScrolledText(root, height=9, font=("Consolas", 9))
        self.logbox.pack(fill="x", padx=8, pady=(2, 8))
        root.protocol("WM_DELETE_WINDOW", lambda: root.destroy())
        root.bind("<Configure>", self._on_root_configure)

    def _on_canvas_configure(self, e):
        if abs(e.width - self._last_canvas_w) <= 2:
            return
        self._last_canvas_w = e.width
        self.canvas.itemconfigure(self._list_win, width=max(1, e.width - 4))

    def _on_root_configure(self, e):
        if e.widget is not self.root or e.width == self._win_w:
            return
        self._win_w = e.width
        if self._resize_job is not None:
            try:
                self.root.after_cancel(self._resize_job)
            except Exception:
                pass
        self._resize_job = self.root.after(250, self._reflow_all)

    def _avail_w(self):
        """右栏（shader/附件 canvas）可用像素宽度：窗口宽 - 滚动条/边距 - 固定宽度左 pass 栏。"""
        return max(200, self._win_w - 350)

    def _reflow_all(self):
        self._resize_job = None
        if not self._canvases:
            return
        avail = self._avail_w()
        usage = self._count_fs_usage()
        self.fs_items = {}
        self.c_items = {}
        for p, cvs in self._canvases:
            cvs.configure(width=avail)
            self._draw_pass_right(p, cvs, avail, usage)
        self.recolor()

    def log(self, msg):
        ts = time.strftime("%H:%M:%S")
        self.logbox.insert("end", f"[{ts}] {msg}\n")
        self.logbox.see("end")

    def set_stat(self, text, color="#333"):
        self.stat.config(text=text, foreground=color)

    def ensure_hdc(self):
        exe = self.hdc_var.get().strip() or find_hdc()
        bundle = self.bundle_var.get().strip() or BUNDLE_DEFAULT
        if self.hdc is None or self.hdc.exe != exe or self.hdc.bundle != bundle:
            self.hdc = Hdc(exe, bundle, self.log)
        return self.hdc

    def guard(self, fn):
        if self.busy:
            return
        def wrapped():
            self.busy = True
            try:
                fn()
            except Exception as e:
                self.log(f"异常: {e!r}")
                self.set_stat(f"异常: {e}", "#c00")
            finally:
                self.busy = False
        return wrapped

    # ---- 动作
    def connect(self):
        def work():
            h = self.ensure_hdc()
            ts = h.targets()
            if ts and not ts[0].startswith("[Fail") and not ts[0].startswith("error"):
                self.set_stat(f"已连接: {ts[0]}", "#070")
                self.log(f"设备: {ts[0]}")
            else:
                self.set_stat("未检测到设备", "#c00")
                self.log(f"hdc list targets: {ts}")
        self.guard(work)()

    def request_dump(self):
        """写入 passdump_req=next：运行时（MLN/NVN 两条后端都支持）在下一个呈现帧记 passdump 并落 index.txt。"""
        def work():
            h = self.ensure_hdc()
            ok, out = h.send_bytes(b"next", "passdump_req")
            if ok:
                self.log("已写 passdump_req=next：等 1-2 帧后再点「从设备拉最新 index」")
                self.set_stat("已请求 dump 下一帧", "#a60")
            else:
                self.set_stat("passdump_req 写入失败", "#c00")
                self.log(f"send passdump_req 失败: {out}")
        self.guard(work)()

    def pull_latest(self):
        def work():
            h = self.ensure_hdc()
            # hdc shell 不能读应用沙盒目录（Permission denied），所以不列目录：
            # 从 botw-native.log 里找最近一次 "passdump: frame N" / "passdump(png): ... taking frame N"。
            self.set_stat("从日志找最新 dump 帧...", "#a60")
            fr = None
            ok, raw = h.recv_text("botw-native.log")
            if ok and raw:
                text = raw.decode("utf-8", errors="replace")
                for m in re.finditer(r"passdump: frame (\d+)", text):
                    fr = int(m.group(1))
                if fr is None:
                    for m in re.finditer(r"passdump\(png\): the dump file is present, taking frame (\d+)", text):
                        fr = int(m.group(1))
            if fr is None:
                ans = simpledialog.askstring("帧号", "日志里没找到 dump 帧号，请输入 f<帧> 的帧号（例如 2162）：")
                if not ans or not ans.strip().isdigit():
                    self.set_stat("没有帧号", "#c00")
                    return
                fr = int(ans.strip())
            remote = f"passdump/f{fr}/index.txt"
            ok, raw = h.recv_text(remote)
            if not ok or not raw:
                self.set_stat(f"拉取 f{fr}/index.txt 失败", "#c00")
                self.log(f"拉取 {remote} 失败（帧号对吗？或先触发一次 dump）")
                return
            self._load_text(raw.decode("utf-8", errors="replace"), f"f{fr}/index.txt")
        self.guard(work)()

    def open_local(self):
        path = filedialog.askopenfilename(title="选择 passdump index.txt",
                                          filetypes=[("index.txt", "index.txt"), ("text", "*.txt"), ("all", "*.*")])
        if not path:
            return
        try:
            text = open(path, "r", encoding="utf-8", errors="replace").read()
            self._load_text(text, path)
        except Exception as e:
            messagebox.showerror("读取失败", str(e))

    def _load_text(self, text, src):
        self.passes = parse_index(text)
        self.src = src
        self.log(f"解析 {src}: {len(self.passes)} 个 pass")
        self.set_stat(f"已加载 {len(self.passes)} pass ({src})", "#070")
        self.render_list()
        # 顺手拉一次 skipfs / attctl / drawctl
        self._pull_skipfs_inner()
        self._pull_attctl_inner()
        self._pull_drawctl_inner()

    def pull_skipfs(self):
        self.guard(self._pull_skipfs_inner)()

    def pull_attctl(self):
        self.guard(self._pull_attctl_inner)()

    def pull_drawctl(self):
        self.guard(self._pull_drawctl_inner)()

    def _pull_drawctl_inner(self):
        h = self.ensure_hdc()
        ok, raw = h.recv_text("drawctl")
        self.ctl = parse_skipfs(raw) if ok else []
        self.log(f"drawctl 当前: {self.ctl if self.ctl else '(空)'}")
        self.recolor()

    def write_drawctl(self, tokens):
        h = self.ensure_hdc()
        data = ",".join(tokens).encode("ascii")
        ok, out = h.send_bytes(data, "drawctl")
        if ok:
            self.ctl = list(tokens)
            self.recolor()
            self.set_stat(f"drawctl 已更新: {len(self.ctl)} 项", "#070")
        else:
            self.set_stat("drawctl 写入失败", "#c00")
            self.log(f"send drawctl 失败: {out}")
        return ok

    @staticmethod
    def _ctl_match(ctl, num, fs):
        """drawctl token 'p<id>:<fs前缀>' / 'p<id>:*' / 'p<id>' 是否命中 (pass num, fs)."""
        for t in ctl:
            m = re.match(r"^[pP](\d+)(?::(.*))?$", t)
            if not m or int(m.group(1)) != num:
                continue
            suf = (m.group(2) or "*").strip().lower()
            if suf in ("", "*") or fs.lower().startswith(suf):
                return True
        return False

    def _pull_attctl_inner(self):
        h = self.ensure_hdc()
        ok, raw = h.recv_text("attctl")
        self.att = parse_attctl(raw) if ok else {}
        self.log(f"attctl 当前: {fmt_attctl(self.att) or '(空)'}")
        self.recolor()

    def write_attctl(self, d):
        h = self.ensure_hdc()
        data = fmt_attctl(d).encode("ascii")
        ok, out = h.send_bytes(data, "attctl")
        if ok:
            self.att = {k: v for k, v in d.items() if v}
            self.recolor()
            self.set_stat(f"attctl 已更新: {fmt_attctl(self.att) or '(空)'}", "#070")
        else:
            self.set_stat("attctl 写入失败", "#c00")
            self.log(f"send attctl 失败: {out}")
        return ok

    def _pull_skipfs_inner(self):
        h = self.ensure_hdc()
        ok, raw = h.recv_text("skipfs")
        self.skip = parse_skipfs(raw) if ok else []
        self.log(f"skipfs 当前: {self.skip if self.skip else '(空)'}")
        self.recolor()

    def write_skipfs(self, prefixes):
        h = self.ensure_hdc()
        data = ",".join(prefixes).encode("ascii")
        ok, out = h.send_bytes(data, "skipfs")
        if ok:
            self.skip = prefixes
            self.recolor()
            self.set_stat(f"skipfs 已更新: {len(prefixes)} 项", "#070")
        else:
            self.set_stat("skipfs 写入失败", "#c00")
            self.log(f"send skipfs 失败: {out}")
        return ok

    def _count_fs_usage(self):
        usage = {}
        for p in self.passes:
            for fs in p.fs_list:
                usage[fs] = usage.get(fs, 0) + 1
        return usage

    def render_list(self):
        self._hide_tip()
        for w in self.list_frame.winfo_children():
            w.destroy()
        self.pass_buttons.clear()
        self.fs_items.clear()
        self.c_items.clear()
        self._canvases = []
        self._pass_by_num = {p.num: p for p in self.passes}
        usage = self._count_fs_usage()
        flt = self.filter_var.get().strip().lower()
        avail = self._avail_w()
        rowh = self._rowh

        shown = 0
        for p in self.passes:
            ser_txt = " ".join(str(c[1]) for c in p.colors)
            text_all = (f"p{p.num} pp{p.num} {p.size} d{p.draws} " + " ".join(p.fs_list) + " " + ser_txt).lower()
            if flt and flt not in text_all:
                continue
            shown += 1
            block = ttk.Frame(self.list_frame)
            block.pack(fill="x", pady=3, anchor="w")

            # 左栏：pass 信息按钮，固定宽度；行高由右栏内容（shader/附件行数）决定
            label = f"p{p.num:03d}  {p.size:<9}  draws={p.draws:<3}  shaders={len(p.fs_list):<3}"
            pbtn = tk.Button(block, text=label, anchor="w", justify="left", font=("Consolas", 9),
                             width=42, command=lambda pp=p: self.toggle_pass(pp))
            pbtn.pack(side="left", anchor="n")
            pbtn.bind("<Button-3>", lambda e, pp=p: self.copy_pass_info(pp))
            self.pass_buttons[p.num] = pbtn

            # 右栏：一个 Canvas 画所有 shader 方块（自动换行）+ 单独一行附件；
            # 几百个 pass、上千个方块用 canvas item 而不是 tk.Button，创建/重排不卡。
            cvs = tk.Canvas(block, highlightthickness=0, bg=self._bg, width=avail, height=rowh)
            cvs.pack(side="left", fill="x", expand=True, padx=(6, 0), anchor="n")
            cvs.bind("<Button-1>", self._on_canvas_click)
            cvs.bind("<Button-3>", self._on_canvas_rclick)
            cvs.bind("<Motion>", self._on_canvas_motion)
            cvs.bind("<Leave>", lambda e: self._hide_tip())
            self._canvases.append((p, cvs))
            self._draw_pass_right(p, cvs, avail, usage)
        if not shown:
            ttk.Label(self.list_frame, text="（没有匹配的 pass）").pack(anchor="w")
        self.recolor()

    def _draw_pass_right(self, p, cvs, avail_w, usage):
        """在右栏 canvas 上画一个 pass：shader 方块按可用宽度自动换行；附件单独起一行。"""
        cvs.delete("all")
        f8 = self._f8
        rowh = self._rowh
        cell = self._cellw
        cols = max(1, int(avail_w) // cell)
        rows = 0
        if p.fs_list:
            for k, fs in enumerate(p.fs_list):
                r, cc = divmod(k, cols)
                x = cc * cell
                y = r * rowh
                star = "*" if usage.get(fs, 0) > 1 else ""
                rct = cvs.create_rectangle(x + 1, y + 1, x + cell - 4, y + rowh - 2,
                                           fill="#e8e8e8", outline="#aaa", tags=("fs", fs, str(p.num)))
                txt = cvs.create_text(x + (cell - 5) // 2, y + rowh // 2, text=fs + star,
                                      font=f8, fill="#222", tags=("fs", fs, str(p.num)))
                self.fs_items.setdefault(fs, []).append((cvs, rct, txt, p.num))
            rows = (len(p.fs_list) + cols - 1) // cols
        y_att = rows * rowh + (2 if rows else 0)
        ax, ay = 0, y_att
        att_any = False
        if p.colors:
            for (ci, ser, w, h, fmt, vk) in p.colors[:6]:
                att_any = True
                t = f"c{ci} {w}x{h}/vk{vk}"
                tw = f8.measure(t) + 12
                if ax and ax + tw > avail_w:
                    ax = 0
                    ay += rowh
                rct = cvs.create_rectangle(ax + 1, ay + 1, ax + tw - 2, ay + rowh - 2,
                                           fill="#e8e8e8", outline="#aaa", tags=("att", str(p.num), str(ci)))
                txt = cvs.create_text(ax + tw // 2, ay + rowh // 2, text=t, font=f8, fill="#222",
                                      tags=("att", str(p.num), str(ci)))
                self.c_items[(p.num, ci)] = (cvs, rct, txt)
                ax += tw + 4
        if p.depth:
            att_any = True
            t = f"d {p.depth[1]}x{p.depth[2]}/vk{p.depth[3]}"
            tw = f8.measure(t) + 6
            if ax and ax + tw > avail_w:
                ax = 0
                ay += rowh
            cvs.create_text(ax + 4, ay + rowh // 2, text=t, font=f8, fill="#555", anchor="w", tags=("depth",))
        bottom = (ay + rowh) if att_any else y_att
        cvs.configure(height=max(rowh, bottom + 2))

    def _canvas_tags_at(self, e):
        ids = e.widget.find_withtag("current")
        return e.widget.gettags(ids[0]) if ids else ()

    def _on_canvas_click(self, e):
        tags = self._canvas_tags_at(e)
        if not tags:
            return
        if tags[0] == "fs":
            pnum = int(tags[2]) if len(tags) > 2 and str(tags[2]).isdigit() else None
            if (e.state & 0x0004) and pnum is not None:  # Ctrl+左键: 只停本 pass 里的该 fs（drawctl）
                self.toggle_drawctl(pnum, tags[1])
            else:
                self.toggle_fs(tags[1])
        elif tags[0] == "att":
            p = self._pass_by_num.get(int(tags[1]))
            if p:
                self.toggle_att(p, int(tags[2]))

    def _on_canvas_rclick(self, e):
        tags = self._canvas_tags_at(e)
        if tags and tags[0] == "fs":
            # b267: 连同 pass 号一起复制（p<pass>:<fs>），可直接作 drawctl 项
            pnum = int(tags[2]) if len(tags) > 2 and str(tags[2]).isdigit() else None
            return self.copy_fs_key(tags[1], pnum)
        return "break"

    # ---- 悬停提示：只对有 SHADER_NOTES 说明的 shader 显示，没有说明的不显示
    def _hide_tip(self):
        if self._tip is not None:
            try:
                self._tip.withdraw()
            except Exception:
                pass
        self._tip_text = ""

    def _show_tip(self, text, x, y):
        if self._tip is None:
            tip = tk.Toplevel(self.root)
            tip.withdraw()
            tip.overrideredirect(True)
            try:
                tip.attributes("-topmost", True)
            except Exception:
                pass
            lbl = tk.Label(tip, text=text, bg="#ffffe0", fg="#222", font=("Microsoft YaHei UI", 9),
                           justify="left", padx=6, pady=2, relief="solid", bd=1)
            lbl.pack()
            self._tip = tip
            self._tip_label = lbl
        if text != self._tip_text:
            self._tip_label.config(text=text)
            self._tip_text = text
        self._tip.update_idletasks()
        w = self._tip.winfo_reqwidth()
        h = self._tip.winfo_reqheight()
        sw = self.root.winfo_screenwidth()
        sh = self.root.winfo_screenheight()
        px, py = x + 14, y + 20
        if px + w > sw:
            px = max(0, sw - w - 4)
        if py + h > sh:
            py = max(0, y - h - 8)
        self._tip.geometry(f"+{px}+{py}")
        self._tip.deiconify()
        self._tip.lift()

    def _on_canvas_motion(self, e):
        tags = self._canvas_tags_at(e)
        if tags and tags[0] == "fs":
            tip = self.format_shader_tip(tags[1])
            if tip:
                self._show_tip(tip, e.x_root, e.y_root)
                return
        self._hide_tip()

    @staticmethod
    def format_shader_tip(key):
        rows = SHADER_NOTES.get(key)
        if not rows:
            return ""
        lines = [key]
        for desc, src in rows:
            lines.append("  · " + desc + (f"  〔{src}〕" if src else ""))
        return "\n".join(lines)

    # ---- 右键复制（剪贴板）
    def _to_clipboard(self, text, note):
        try:
            self.root.clipboard_clear()
            self.root.clipboard_append(text)
            self.root.update()
        except Exception as e:
            self.log(f"剪贴板写入失败: {e!r}")
            return "break"
        self.log(note)
        self.set_stat(note, "#070")
        return "break"

    @staticmethod
    def format_pass_info(p):
        """整个 pass 的文本信息：基本信息 + 全部 shader 代号 + 附件（颜色/深度/输入）。"""
        lines = [f"p{p.num:03d} {p.size} draws={p.draws}"]
        lines.append("fs: " + (" ".join(p.fs_list) if p.fs_list else "-"))
        for (ci, ser, w, h, fmt, vk) in p.colors:
            lines.append(f"c{ci}: ser {ser} {w}x{h} nvnfmt {fmt} vk {vk}")
        if p.depth:
            ser, w, h, vk = p.depth
            lines.append(f"depth: ser {ser} {w}x{h} vk {vk}")
        for it in p.inputs:
            ii, ser, w, h, fmt, vk = it
            lines.append(f"in{ii}: ser {ser} {w}x{h} nvnfmt {fmt} vk {vk}")
        return "\n".join(lines)

    def copy_pass_info(self, p):
        text = self.format_pass_info(p)
        return self._to_clipboard(text, f"已复制 p{p.num:03d} 信息（{len(p.fs_list)} 个 shader，{len(p.colors)} 个颜色附件）")

    def copy_fs_key(self, fs, pnum=None):
        # b267: p<pass>:<fs> = drawctl 项（只停该 pass 内该 fs）；无 pass 号时退回纯 fs（旧全局 skipfs 前缀）
        if pnum is not None:
            token = f"p{pnum}:{fs}"
            return self._to_clipboard(token, f"已复制 {token}（drawctl 项：只停 p{pnum} 里的 {fs}）")
        return self._to_clipboard(fs, f"已复制 shader {fs}")

    def recolor(self):
        for num, btn in self.pass_buttons.items():
            p = self._pass_by_num.get(num)
            if not p:
                continue
            all_skip = bool(p.fs_list) and all(f in self.skip for f in p.fs_list)
            any_skip = any(f in self.skip for f in p.fs_list)
            if all_skip:
                btn.config(bg="#d9534f", fg="white", activebackground="#c9302c")
            elif any_skip:
                btn.config(bg="#f0ad4e", fg="black", activebackground="#ec971f")
            else:
                btn.config(bg="#e8e8e8", fg="#222", activebackground="#ddd")
        for fs, items in self.fs_items.items():
            on = fs in self.skip
            for cvs, rct, txt, pnum in items:
                if on:
                    bg, fg = "#d9534f", "white"
                elif self._ctl_match(self.ctl, pnum, fs):
                    bg, fg = "#6f42c1", "white"  # b267: drawctl 只停该 pass 的这个 fs
                else:
                    bg, fg = "#e8e8e8", "#222"
                cvs.itemconfigure(rct, fill=bg)
                cvs.itemconfigure(txt, fill=fg)
        for (num, ci), (cvs, rct, txt) in self.c_items.items():
            p = self._pass_by_num.get(num)
            if not p:
                continue
            bit = 1 << ci
            all_on = bool(p.fs_list) and all((self.att.get(f, 0) & bit) for f in p.fs_list)
            any_on = any((self.att.get(f, 0) & bit) for f in p.fs_list)
            if all_on:
                bg, fg = "#d9534f", "white"
            elif any_on:
                bg, fg = "#f0ad4e", "black"
            else:
                bg, fg = "#e8e8e8", "#222"
            cvs.itemconfigure(rct, fill=bg)
            cvs.itemconfigure(txt, fill=fg)

    def toggle_pass(self, p):
        def work():
            if not p.fs_list:
                return
            if all(f in self.skip for f in p.fs_list):
                new = [x for x in self.skip if x not in p.fs_list]
                self.log(f"恢复 pass p{p.num} ({p.size}, {len(p.fs_list)} fs)")
            else:
                new = list(self.skip) + [f for f in p.fs_list if f not in self.skip]
                self.log(f"停绘 pass p{p.num} ({p.size}, {p.draws} draws, fs={p.fs_list})")
            self.write_skipfs(new)
        self.guard(work)()

    def toggle_att(self, p, ci):
        """停写 / 恢复该 pass 的某个颜色附件（对该 pass 的所有 fs 设置 attctl 的 bit ci）。"""
        def work():
            if not p.fs_list:
                return
            bit = 1 << ci
            cur = [self.att.get(f, 0) for f in p.fs_list]
            if all(v & bit for v in cur):
                for f in p.fs_list:
                    self.att[f] = self.att.get(f, 0) & ~bit
                self.log(f"恢复写 p{p.num} c{ci} (fs={p.fs_list})")
            else:
                for f in p.fs_list:
                    self.att[f] = self.att.get(f, 0) | bit
                self.log(f"停写 p{p.num} c{ci} (fs={p.fs_list})")
            self.write_attctl(dict(self.att))
        self.guard(work)()

    def toggle_fs(self, fs):
        def work():
            if fs in self.skip:
                new = [x for x in self.skip if x != fs]
                self.log(f"恢复 fs={fs}")
            else:
                new = self.skip + [fs]
                self.log(f"停绘 fs={fs}")
            self.write_skipfs(new)
        self.guard(work)()

    def toggle_drawctl(self, pnum, fs):
        """b267: 只停 / 恢复某个 pass 里的一个 fs（drawctl p<pass>:<fs>），其他 pass 的同一 fs 不受影响。"""
        def work():
            tok = f"p{pnum}:{fs}"
            cur = list(self.ctl)
            if tok in cur:
                cur = [x for x in cur if x != tok]
                self.log(f"恢复 drawctl {tok}")
            else:
                cur.append(tok)
                self.log(f"停绘 drawctl {tok}（只停 p{pnum} 里的 {fs}）")
            self.write_drawctl(cur)
        self.guard(work)()

    def restore_all(self):
        def work():
            self.log("全部恢复：清空 skipfs + attctl + drawctl")
            self.write_skipfs([])
            self.write_attctl({})
            self.write_drawctl([])
        self.guard(work)()


def main():
    root = tk.Tk()
    App(root)
    root.mainloop()


if __name__ == "__main__":
    main()
