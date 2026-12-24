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
import os
import re
import sys
import time
import subprocess
import tempfile
import tkinter as tk
from tkinter import ttk, messagebox, scrolledtext, filedialog, simpledialog

BUNDLE_DEFAULT = "nx2h.ujx94pc.botw"
REMOTE_DIR = "/data/storage/el2/base/haps/entry/files/android"
HDC_CANDIDATES = [
    r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\toolchains\hdc.exe",
    r"C:\Users\Ei\AppData\Local\Programs\HapKit\resources\toolchains\hdc.exe",
    "hdc",
]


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
        self.pass_buttons = {}   # pass num -> button
        self.fs_buttons = {}     # fs prefix -> [buttons]
        self.c_buttons = {}      # (pass num, color idx) -> button
        self.busy = False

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
            "红色 = 已停绘；灰色 = 正常。同一 fs 出现在多个 pass 时按钮标 *（停它会连带影响别处）。"
        ), foreground="#555", wraplength=1140, justify="left")
        hint.pack(fill="x", padx=10, pady=(2, 4))

        wrap = ttk.Frame(root)
        wrap.pack(fill="both", expand=True, padx=8, pady=4)
        canvas = tk.Canvas(wrap, highlightthickness=0)
        scroll = ttk.Scrollbar(wrap, orient="vertical", command=canvas.yview)
        self.list_frame = ttk.Frame(canvas)
        self.list_frame.bind("<Configure>", lambda e: canvas.configure(scrollregion=canvas.bbox("all")))
        canvas.create_window((0, 0), window=self.list_frame, anchor="nw")
        canvas.configure(yscrollcommand=scroll.set)
        canvas.pack(side="left", fill="both", expand=True)
        scroll.pack(side="right", fill="y")
        canvas.bind_all("<MouseWheel>", lambda e: canvas.yview_scroll(int(-1 * (e.delta / 120)), "units"))

        self.logbox = scrolledtext.ScrolledText(root, height=9, font=("Consolas", 9))
        self.logbox.pack(fill="x", padx=8, pady=(2, 8))
        root.protocol("WM_DELETE_WINDOW", lambda: root.destroy())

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
        # 顺手拉一次 skipfs / attctl
        self._pull_skipfs_inner()
        self._pull_attctl_inner()

    def pull_skipfs(self):
        self.guard(self._pull_skipfs_inner)()

    def pull_attctl(self):
        self.guard(self._pull_attctl_inner)()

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
        for w in self.list_frame.winfo_children():
            w.destroy()
        self.pass_buttons.clear()
        self.fs_buttons.clear()
        self.c_buttons.clear()
        usage = self._count_fs_usage()
        flt = self.filter_var.get().strip().lower()

        shown = 0
        for p in self.passes:
            ser_txt = " ".join(str(c[1]) for c in p.colors)
            text_all = (f"p{p.num} pp{p.num} {p.size} d{p.draws} " + " ".join(p.fs_list) + " " + ser_txt).lower()
            if flt and flt not in text_all:
                continue
            shown += 1
            row = ttk.Frame(self.list_frame)
            row.pack(fill="x", pady=1, anchor="w")

            ncol = len(p.colors)
            cinfo = " ".join(f"c{c[0]}:{c[2]}x{c[3]}/vk{c[5]}" for c in p.colors[:6])
            if p.depth:
                cinfo += f" d:{p.depth[1]}x{p.depth[2]}/vk{p.depth[3]}"
            fs_txt = " ".join(f"{f}{'*' if usage.get(f, 0) > 1 else ''}" for f in p.fs_list) or "-"
            label = f"p{p.num:03d}  {p.size:<9}  draws={p.draws:<3}  {fs_txt}"
            if cinfo:
                label += f"   [{cinfo}]"
            pbtn = tk.Button(row, text=label, anchor="w", justify="left", font=("Consolas", 9),
                             width=82, command=lambda pp=p: self.toggle_pass(pp))
            pbtn.pack(side="left")
            self.pass_buttons[p.num] = pbtn
            for fs in p.fs_list:
                fb = tk.Button(row, text=fs, font=("Consolas", 8), width=9,
                               command=lambda f=fs: self.toggle_fs(f))
                fb.pack(side="left", padx=1)
                self.fs_buttons.setdefault(fs, []).append(fb)
            if p.fs_list:
                for (ci, ser, w, h, fmt, vk) in p.colors[:6]:
                    cb = tk.Button(row, text=f"c{ci}", font=("Consolas", 8), width=3,
                                   command=lambda pp=p, c=ci: self.toggle_att(pp, c))
                    cb.pack(side="left", padx=1)
                    self.c_buttons[(p.num, ci)] = cb
        if not shown:
            ttk.Label(self.list_frame, text="（没有匹配的 pass）").pack(anchor="w")
        self.recolor()

    def recolor(self):
        for num, btn in self.pass_buttons.items():
            p = next((x for x in self.passes if x.num == num), None)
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
        for fs, btns in self.fs_buttons.items():
            on = fs in self.skip
            for b in btns:
                b.config(bg="#d9534f" if on else "#e8e8e8", fg="white" if on else "#222",
                         activebackground="#c9302c" if on else "#ddd")
        for (num, ci), btn in self.c_buttons.items():
            p = next((x for x in self.passes if x.num == num), None)
            if not p:
                continue
            bit = 1 << ci
            all_on = bool(p.fs_list) and all((self.att.get(f, 0) & bit) for f in p.fs_list)
            any_on = any((self.att.get(f, 0) & bit) for f in p.fs_list)
            if all_on:
                btn.config(bg="#d9534f", fg="white", activebackground="#c9302c")
            elif any_on:
                btn.config(bg="#f0ad4e", fg="black", activebackground="#ec971f")
            else:
                btn.config(bg="#e8e8e8", fg="#222", activebackground="#ddd")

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

    def restore_all(self):
        def work():
            self.log("全部恢复：清空 skipfs + attctl")
            self.write_skipfs([])
            self.write_attctl({})
        self.guard(work)()


def main():
    root = tk.Tk()
    App(root)
    root.mainloop()


if __name__ == "__main__":
    main()
