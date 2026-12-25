#!/usr/bin/env py -3.13
# -*- coding: utf-8 -*-
"""passdbg CLI —— 与 tools/pass_debugger.py（Tk GUI）等价的命令行通道。

数据通路和 GUI 完全一样：`hdc file send/recv -b <bundle>` 读写设备沙箱
`/data/storage/el2/base/haps/entry/files/android/`（hdc shell 写不了沙箱，只能走 file send）。

子命令
------
  req_next              写 passdump_req=next：下一帧 dump（= GUI「抓一帧 dump (下一帧)」）
  req <frame>           写 passdump_req=<N>：在指定帧 dump
  skipfs <csv>|""       写 skipfs：命中的 fs key 前缀的 draw 直接停绘（"" 清除）
  onlyfs <csv>|""       写 onlyfs：白名单——只画命中的 fs key 前缀，其余全部停绘（"" 清除）
  attctl <csv>|""       写 attctl：prefix:mask（bit0=c0…）该 fs 管线 colorWriteMask 清零（"" 清除）
  status                读 botw-native.log 里的 passdump 行
  pull <outdir>         拉 botw-native.log 里最新一次 passdump 的 f<N>/index.txt → <outdir>/f<N>_index.txt
                        并打印逐 pass 摘要（等价 GUI「从设备拉最新 index」）
  read <name>           读设备 android/<name>（前 400 字节）
  summary <index.txt>   逐 pass 摘要：附件（c0.. / depth）+ fs 集合
  diff <a.txt> <b.txt>  逐 pass 对比两份 index.txt（pass 数、draw 序列、附件；ser 归一化）
  pipes <log> [after]   扫日志中 present# 行的 pipes=/shaders= 计数（看 attctl 新管线变体有没有生效）

用法：py -3.13 D:\\NX2Maleoon\\tools\\passdbg_cli.py <cmd> ...
bundle 取 nx2m.local.json 的 app.bundleName（NX2M_BUNDLE 可覆盖），hdc 端口取 hdcPort。
"""
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REMOTE_DIR = "/data/storage/el2/base/haps/entry/files/android"
HDC_CANDIDATES = [
    r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\toolchains\hdc.exe",
    r"C:\Users\Ei\AppData\Local\Programs\HapKit\resources\toolchains\hdc.exe",
    "hdc",
]
RE_PASS = re.compile(r"^pass (\d+): (\d+) draws")
RE_DRAW = re.compile(r"draw: vs (\w+) fs (\w+) blend (\S+) colour mask (\S+) count (\d+)")


def load_cfg():
    cfg = {}
    fp = os.path.join(ROOT, "nx2m.local.json")
    if os.path.isfile(fp):
        try:
            cfg = json.load(open(fp, encoding="utf-8"))
        except Exception:
            cfg = {}
    bundle = os.environ.get("NX2M_BUNDLE") or (cfg.get("app") or {}).get("bundleName") or "nx2h.ujx94pc.botw"
    port = os.environ.get("HDC_SERVER_PORT") or str(cfg.get("hdcPort") or "")
    if port:
        os.environ["HDC_SERVER_PORT"] = port
    return bundle


def find_hdc():
    for c in HDC_CANDIDATES:
        if c == "hdc" or os.path.isfile(c):
            return c
    return HDC_CANDIDATES[-1]


class Hdc:
    def __init__(self, bundle):
        self.exe = find_hdc()
        self.bundle = bundle
        self.work = tempfile.mkdtemp(prefix="passdbg_cli_")

    def _run(self, args, timeout=25):
        p = subprocess.run([self.exe] + args, cwd=self.work, capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=timeout)
        return p.returncode, ((p.stdout or "") + (p.stderr or "")).strip()

    def send_bytes(self, data, remote_name):
        local = "_up_" + remote_name
        fp = os.path.join(self.work, local)
        with open(fp, "wb") as f:
            f.write(data)
        rc, out = self._run(["file", "send", "-b", self.bundle, local, f"{REMOTE_DIR}/{remote_name}"])
        return rc == 0, out

    def recv(self, remote_name):
        fp = os.path.join(self.work, remote_name)
        os.makedirs(os.path.dirname(fp), exist_ok=True)
        rc, out = self._run(["file", "recv", "-b", self.bundle, f"{REMOTE_DIR}/{remote_name}", fp])
        if rc == 0 and os.path.isfile(fp):
            with open(fp, "rb") as f:
                return True, f.read()
        return False, out.encode("utf-8", "replace")


# --------------------------------------------------------------------------- index 解析
def load_index(path):
    passes, cur = [], None
    for ln in open(path, encoding="utf-8", errors="replace"):
        ln = ln.strip()
        m = RE_PASS.match(ln)
        if m:
            cur = {"id": int(m.group(1)), "n": int(m.group(2)), "atts": [], "fs": []}
            passes.append(cur)
            continue
        if cur is None:
            continue
        if ln.startswith("c") or ln.startswith("depth"):
            cur["atts"].append(re.sub(r"\s+", " ", ln))
        else:
            dm = RE_DRAW.search(ln)
            if dm:
                cur["fs"].append(dm.group(2))
    return passes


def summary(path):
    ps = load_index(path)
    for p in ps:
        cols = [a for a in p["atts"] if a.startswith("c")]
        dep = " depth" if any(a.startswith("depth") for a in p["atts"]) else ""
        print("p%-3d %2dd %s%s fs=%s" % (p["id"], p["n"], " ".join(cols), dep,
                                         ",".join(sorted(set(f[:8] for f in p["fs"])))))
    print("total: %d passes, %d draws" % (len(ps), sum(p["n"] for p in ps)))


def diff(a_path, b_path):
    a, b = load_index(a_path), load_index(b_path)
    print("A: %d passes %d draws" % (len(a), sum(p["n"] for p in a)))
    print("B: %d passes %d draws" % (len(b), sum(p["n"] for p in b)))
    norm = lambda t: re.sub(r"ser \d+", "ser N", t)
    for x, y in zip(a, b):
        fa = [f[:8] + "/" + str(x["fs"].count(f)) for f in dict.fromkeys(x["fs"])]
        fb = [f[:8] + "/" + str(y["fs"].count(f)) for f in dict.fromkeys(y["fs"])]
        if x["n"] != y["n"] or x["fs"] != y["fs"] or [norm(t) for t in x["atts"]] != [norm(t) for t in y["atts"]]:
            print("p%d A(%d): %s | %s" % (x["id"], x["n"], " ".join(x["atts"]), ", ".join(f[:8] for f in x["fs"])))
            print("p%d B(%d): %s | %s" % (y["id"], y["n"], " ".join(y["atts"]), ", ".join(f[:8] for f in y["fs"])))
    if len(a) != len(b):
        print("(pass count differs: A=%d B=%d)" % (len(a), len(b)))


def pipes(path, after=0):
    rows = []
    for i, l in enumerate(open(path, encoding="utf-8", errors="replace"), 1):
        if "present#" not in l or "pipes=" not in l:
            continue
        m = re.search(r"present#(\d+)", l)
        p = re.search(r"pipes=(\d+)", l)
        s = re.search(r"shaders=([\d/]+)", l)
        if m and p:
            rows.append((i, m.group(1), p.group(1), s.group(1) if s else "?"))
    print("present lines:", len(rows))
    if rows:
        print("first:", rows[:2])
        print("last:", rows[-2:])
        print("after line %d:" % after, [r for r in rows if r[0] > after][:10])


# --------------------------------------------------------------------------- main
def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "summary":
        summary(args[0])
        return 0
    if cmd == "diff":
        diff(args[0], args[1])
        return 0
    if cmd == "pipes":
        pipes(args[0], int(args[1]) if len(args) > 1 else 0)
        return 0

    h = Hdc(load_cfg())
    if cmd == "req_next":
        print("req_next", h.send_bytes(b"next", "passdump_req")[0])
    elif cmd == "req":
        print("req", args[0], h.send_bytes(args[0].encode("ascii"), "passdump_req")[0])
    elif cmd == "skipfs":
        data = ",".join(x for x in (args[0] if args else "").split(",") if x).encode("ascii")
        print("skipfs", repr(data), h.send_bytes(data, "skipfs")[0])
    elif cmd == "onlyfs":  # b133: keep-list - draw only these fs key prefixes, skip everything else ("" clears)
        data = ",".join(x for x in (args[0] if args else "").split(",") if x).encode("ascii")
        print("onlyfs", repr(data), h.send_bytes(data, "onlyfs")[0])
    elif cmd == "attctl":
        data = ",".join(x for x in (args[0] if args else "").split(",") if x).encode("ascii")
        print("attctl", repr(data), h.send_bytes(data, "attctl")[0])
    elif cmd == "status":
        ok, raw = h.recv("botw-native.log")
        if not ok:
            print("recv failed:", raw[:200])
            return 1
        lines = [l for l in raw.decode("utf-8", "replace").splitlines() if l.startswith("passdump:")]
        print("\n".join(lines[-10:]) or "(no passdump lines)")
    elif cmd == "pull":
        outdir = args[0]
        os.makedirs(outdir, exist_ok=True)
        ok, raw = h.recv("botw-native.log")
        fr, text = None, raw.decode("utf-8", "replace") if ok else ""
        for m in re.finditer(r"passdump: frame (\d+)", text):
            fr = int(m.group(1))
        print("latest frame", fr)
        if fr is None:
            return 2
        ok, raw = h.recv(f"passdump/f{fr}/index.txt")
        print("index", ok, len(raw) if ok else 0)
        if not ok:
            return 1
        fn = os.path.join(outdir, f"f{fr}_index.txt")
        with open(fn, "wb") as f:
            f.write(raw)
        print("saved", fn)
        summary(fn)
    elif cmd == "pullpng":
        # b94: pull the armed frame's per-pass colour-target PNGs (MLN writes p<id>.png beside index.txt)
        outdir = args[0]
        want = None
        if len(args) > 1 and args[1].strip():
            want = set(int(x) for x in args[1].split(",") if x.strip())
        os.makedirs(outdir, exist_ok=True)
        ok, raw = h.recv("botw-native.log")
        fr, text = None, raw.decode("utf-8", "replace") if ok else ""
        for m in re.finditer(r"passdump: frame (\d+)", text):
            fr = int(m.group(1))
        if fr is None:
            print("no passdump frame in log")
            return 2
        ok, raw = h.recv(f"passdump/f{fr}/index.txt")
        if not ok:
            print("no index for f%d" % fr)
            return 1
        ids = [int(RE_PASS.match(ln.strip()).group(1))
               for ln in raw.decode("utf-8", "replace").splitlines() if RE_PASS.match(ln.strip())]
        okn = 0
        for i in ids:
            if want is not None and i not in want:
                continue
            ok, data = h.recv(f"passdump/f{fr}/p{i:03d}.png")
            if ok:
                fn = os.path.join(outdir, f"p{i:03d}.png")
                with open(fn, "wb") as f:
                    f.write(data)
                okn += 1
            else:
                print("p%03d: missing" % i)
        print("frame %d: pulled %d png(s) -> %s" % (fr, okn, outdir))
    elif cmd == "read":
        ok, raw = h.recv(args[0])
        print("read", args[0], ok, raw[:400] if ok else raw)
    else:
        print("unknown cmd:", cmd)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())