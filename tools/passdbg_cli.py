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
  drawctl <csv>|""      写 drawctl：per-pass 停绘（b267）。token：p<pass>:<fs前缀>（只停该 pass 内该 fs）、
                        p<pass>:* 或 p<pass>（整 pass 停，同 GUI toggle_pass）。pass 号是帧内序号（不稳定），
                        index.txt 每个 pass 行尾的 sig <hex> 是内容签名（附件+draw 的 fs 集），跨帧对照用。"" 清除
  status                读 botw-native.log 里的 passdump 行
  pull <outdir>         拉 botw-native.log 里最新一次 passdump 的 f<N>/index.txt → <outdir>/f<N>_index.txt
                        并打印逐 pass 摘要（等价 GUI「从设备拉最新 index」）
  read <name>           读设备 android/<name>（前 400 字节）
  summary <index.txt>   逐 pass 摘要：附件（c0.. / depth）+ fs 集合
  diff <a.txt> <b.txt>  逐 pass 对比两份 index.txt（pass 数、draw 序列、附件；ser 归一化）
  agg <a.txt> <b.txt>   按完整 FS key 聚合全帧比较（离线、不连设备；同侧可逗号分隔多帧）：
                        先查输入可比性（声明/解析数、截断、格式），再给每个 FS 的 A/B 计数、
                        B-A、仅 A/仅 B、出现 pass 与 VS、VS/几何变化、多帧波动（需复核）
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
RE_VP = re.compile(r"\bvp (\S+)")
RE_SC = re.compile(r"\bsc (\S+)")
RE_TGT = re.compile(r"\btgt (\S+)")
PD_MAX_PASS = 256
PD_MAX_DRAW = 16384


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
def parse_index_text(text):
    """解析 index.txt 文本 → (passes, anomalies)。

    passes: [{"id", "n"(声明), "atts", "fs"(fs 列表，兼容旧用法), "draws", "bad"}]
    draws:  [{"vs", "fs", "blend", "mask", "count", "vp", "sc", "tgt"}]；旧格式缺 vp/sc/tgt 时为 None（未知，不伪造）。
    anomalies: 无法归类的行（不属于任何 pass / 在 pass 内但既不是附件也不是合法 draw）。
    """
    passes, anomalies, cur = [], [], None
    for raw in text.splitlines():
        ln = raw.strip()
        if not ln:
            continue
        m = RE_PASS.match(ln)
        if m:
            cur = {"id": int(m.group(1)), "n": int(m.group(2)), "atts": [], "fs": [], "draws": [], "bad": []}
            passes.append(cur)
            continue
        if cur is None:
            anomalies.append(ln)
            continue
        if ln.startswith("c") or ln.startswith("depth"):
            cur["atts"].append(re.sub(r"\s+", " ", ln))
            continue
        dm = RE_DRAW.search(ln)
        if dm:
            vp, sc, tgt = RE_VP.search(ln), RE_SC.search(ln), RE_TGT.search(ln)
            d = {"vs": dm.group(1), "fs": dm.group(2), "blend": dm.group(3), "mask": dm.group(4),
                 "count": int(dm.group(5)),
                 "vp": vp.group(1) if vp else None, "sc": sc.group(1) if sc else None,
                 "tgt": tgt.group(1) if tgt else None}
            cur["draws"].append(d)
            cur["fs"].append(d["fs"])
        else:
            cur["bad"].append(ln)
            anomalies.append(ln)
    return passes, anomalies


def load_index(path):
    """旧接口：只返回 passes 列表（summary / diff 用）。"""
    with open(path, encoding="utf-8", errors="replace") as f:
        passes, _ = parse_index_text(f.read())
    return passes


# --------------------------------------------------------------------------- D-2：按完整 FS key 聚合比较
RE_TOTAL = re.compile(r"passdump: frame (\d+) passes=(\d+) draws=(\d+)")
RE_TOTAL_LINE = re.compile(r"^passdump: frame (\d+) passes=(\d+) draws=(\d+)$", re.M)  # b223 (review3): full-line, frame N
RE_HEX16 = re.compile(r"^[0-9a-fA-F]{16}$")
GEO_FIELDS = ("vs", "count", "vp", "sc", "tgt")
GEO_OPTIONAL = ("vp", "sc", "tgt")  # (旧格式没有这三个字段：缺项按「未知」处理，≠「不同」)


def total_sidecar(path):
    """同帧日志总数旁证：pull 在 f<N>_index.txt 旁写 f<N>_total.txt（passdump: frame N passes P draws D 原始行）。
    b223 (review3): 旁证只接受「恰好一行完整 total 行 且 帧号 == 文件名里的 N」；多行/追加冲突记录/帧号不符/
    读不到都按无旁证据处理（返回 None → 尾段未核实），不再拿第一条匹配就标「完整」。
    返回 (P, D) 或 None（无旁证 → 尾段未核实）。"""
    base = os.path.basename(path)
    m = re.match(r"^f(\d+)_index\.txt$", base)
    if not m:
        return None
    frame = int(m.group(1))
    tp = os.path.join(os.path.dirname(path), "f%d_total.txt" % frame)
    if not os.path.isfile(tp):
        return None
    try:
        with open(tp, encoding="utf-8", errors="replace") as f:
            lines = [ln.strip() for ln in f.read().splitlines() if ln.strip()]
    except OSError:
        return None
    if len(lines) != 1:
        return None
    mt = RE_TOTAL_LINE.match(lines[0])
    if not mt or int(mt.group(1)) != frame:
        return None
    return (int(mt.group(2)), int(mt.group(3)))


def assess_index(path, strict=True):
    """检查一份 index 是否可比：声明/解析数、截断（256 pass / 16384 draw 上限）、格式异常。
    strict（完整帧模式，agg 默认）：pass 编号须从 0 连续、不重复，VS/FS 须为 16 位十六进制；
    有同帧日志总数旁证（f<N>_total.txt）时还核对 pass/draw 总数，无旁证标「尾段未核实」。
    返回 (info, passes)。info["ok"] 为 False 时主比较应拒收。"""
    info = {"path": path, "name": os.path.basename(path), "passes": 0, "declared": 0, "parsed": 0,
            "reject": [], "trunc": [], "note": [], "ok": False}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError as e:
        info["reject"].append("读不到文件: %s" % e)
        return info, None
    passes, anomalies = parse_index_text(text)
    info["passes"] = len(passes)
    info["declared"] = sum(p["n"] for p in passes)
    info["parsed"] = sum(len(p["draws"]) for p in passes)
    if not passes:
        info["reject"].append("空文件/无 pass 行")
    for p in passes:
        got = len(p["draws"])
        if got != p["n"]:
            info["reject"].append("p%d 声明 %d 解析 %d（缺 %d）" % (p["id"], p["n"], got, p["n"] - got))
        if p["bad"]:
            info["reject"].append("p%d 有 %d 行无法解析" % (p["id"], len(p["bad"])))
    if anomalies and not any(p["bad"] for p in passes):
        info["reject"].append("有 %d 行不在任何 pass 内" % len(anomalies))
    if strict and passes:
        ids = [p["id"] for p in passes]
        dup = sorted(set(x for x in ids if ids.count(x) > 1))
        if dup:
            info["reject"].append("pass 编号重复: %s" % ",".join(map(str, dup[:8])))
        elif ids != list(range(len(ids))):
            miss = sorted(set(range(max(ids) + 1)) - set(ids))
            info["reject"].append("pass 编号非从 0 连续: 缺 %s（A=%s）" %
                                  (",".join(map(str, miss[:8])) or "-", ",".join(map(str, ids[:8]))))
        short = []
        for p in passes:
            for d in p["draws"]:
                for fld in ("vs", "fs"):
                    if not RE_HEX16.match(d[fld] or ""):
                        short.append("p%d %s=%s" % (p["id"], fld.upper(), (d[fld] or "")[:20]))
                        break
            if len(short) >= 4:
                break
        if short:
            info["reject"].append("VS/FS 不是 16 位十六进制（严格模式要求完整键）: %s" % "; ".join(short))
    tot = total_sidecar(path)
    if tot is not None:
        tp, td = tot
        if info["passes"] != tp or info["declared"] != td or info["parsed"] != td:
            info["reject"].append("索引与同帧日志总数不一致: 日志 passes=%d draws=%d，索引 passes=%d 声明=%d 解析=%d（尾段可能缺失）"
                                  % (tp, td, info["passes"], info["declared"], info["parsed"]))
        else:
            info["note"].append("完整（同帧日志 passes=%d draws=%d）" % (tp, td))
    elif strict:
        info["note"].append("尾段未核实（无同帧日志总数旁证）")
    if len(passes) >= PD_MAX_PASS:
        info["trunc"].append("pass 数达到上限 %d（疑似截断）" % PD_MAX_PASS)
    if max(info["declared"], info["parsed"]) >= PD_MAX_DRAW:
        info["trunc"].append("draw 数达到上限 %d（疑似截断）" % PD_MAX_DRAW)
    info["ok"] = not info["reject"] and not info["trunc"]
    return info, passes


def _geo_cmp(ga, gb):
    """逐字段比较两侧几何签名（已排序的 (vs,count,vp,sc,tgt) 列表）。
    返回 (diff, unknown)：diff=两侧都有该字段且值不同；unknown=至少一侧缺该字段（旧格式/部分帧）。
    缺项不冒充「不同」——只在共同字段上判不同。"""
    if ga == gb:
        return [], []
    diff, unknown = [], []
    for fi, name in enumerate(GEO_FIELDS):
        va = [e[fi] for e in ga]
        vb = [e[fi] for e in gb]
        if va == vb:
            continue
        if name in GEO_OPTIONAL and (any(x is None for x in va) or any(x is None for x in vb)):
            unknown.append(name)
        else:
            diff.append(name)
    return diff, unknown


def _side_agg(paths):
    """单侧（1 或多帧）聚合：逐文件计数、pass 集合、VS 集合、几何签名。"""
    files, counts, pids, vss, geos = [], [], [], [], []
    for p in paths:
        info, passes = assess_index(p)
        files.append(info)
        c, pid, vs, g = {}, {}, {}, {}
        for ps in (passes or []):
            for d in ps["draws"]:
                k = d["fs"]
                c[k] = c.get(k, 0) + 1
                pid.setdefault(k, set()).add(ps["id"])
                vs.setdefault(k, set()).add(d["vs"])
                g.setdefault(k, []).append((d["vs"], d["count"], d["vp"], d["sc"], d["tgt"]))
        for k in g:
            g[k] = sorted(g[k], key=repr)
        counts.append(c)
        pids.append(pid)
        vss.append(vs)
        geos.append(g)
    return {"files": files, "ok": all(f["ok"] for f in files), "counts": counts, "pids": pids,
            "vss": vss, "geos": geos}


def _fmt_set(vals):
    return ",".join(str(v) for v in sorted(vals)) if vals else "-"


def agg_report(a_paths, b_paths):
    """D-2：按完整 FS key 聚合比较。返回 (lines, code)；code=0 比较完成，2 拒收（输入不可比）。"""
    A, B = _side_agg(a_paths), _side_agg(b_paths)
    L = ["== 1. 输入可比性 =="]
    for tag, S in (("A", A), ("B", B)):
        for f in S["files"]:
            if f["ok"]:
                st = "OK"
            else:
                st = "拒收: " + "；".join(f["reject"] + f["trunc"])
            if f.get("note"):
                st += " | " + "；".join(f["note"])
            L.append("%s: %s | passes=%d 声明=%d 解析=%d | %s" %
                     (tag, f["name"], f["passes"], f["declared"], f["parsed"], st))
    rej = [t for t, S in (("A", A), ("B", B)) if not S["ok"]]
    if rej:
        L.append("主比较拒收（%s 侧不可比）：先解决上面的缺口/截断/格式问题再比较。" % "/".join(rej))
        return L, 2

    na, nb = len(A["counts"]), len(B["counts"])
    keys = set()
    for c in A["counts"] + B["counts"]:
        keys.update(c)
    rows = []
    for k in keys:
        al = [c.get(k, 0) for c in A["counts"]]
        bl = [c.get(k, 0) for c in B["counts"]]
        va = len(set(al)) > 1
        vb = len(set(bl)) > 1
        vary = va or vb
        if vary:
            delta = "需复核"
        else:
            delta = "%+d" % (bl[0] - al[0])
        only = "both" if (any(al) and any(bl)) else ("仅A" if any(al) else "仅B")
        a_pid, b_pid = set(), set()
        for m in A["pids"]:
            a_pid |= m.get(k, set())
        for m in B["pids"]:
            b_pid |= m.get(k, set())
        a_vs, b_vs = set(), set()
        for m in A["vss"]:
            a_vs |= m.get(k, set())
        for m in B["vss"]:
            b_vs |= m.get(k, set())
        notes = []
        if vary:
            notes.append("波动/需复核(A=%s B=%s)" % ("/".join(map(str, al)), "/".join(map(str, bl))))
        if a_vs != b_vs:
            notes.append("VS变化")
        if not vary:
            ga = A["geos"][0].get(k)
            gb = B["geos"][0].get(k)
            gdiff, gunknown = _geo_cmp(ga or [], gb or [])
            if gdiff:
                notes.append("几何信息不同(%s)" % ",".join(gdiff))
            if gunknown:
                notes.append("几何信息未知(缺项: %s)" % ",".join(gunknown))
        # 同侧多帧内部几何不一致也标波动
        for tag, S in (("A", A), ("B", B)):
            if len(S["geos"]) > 1:
                gs = [g.get(k) for g in S["geos"]]
                if any(x != gs[0] for x in gs[1:]):
                    notes.append("%s 侧多帧几何波动/需复核" % tag)
        rows.append((k, al, bl, delta, only, a_pid, b_pid, a_vs, b_vs, notes))
    try:
        rows.sort(key=lambda r: (-abs(int(r[3])), r[0]))
    except ValueError:
        rows.sort(key=lambda r: (0 if r[3] != "需复核" else 1, r[0]))

    L.append("== 2. 按完整 FS key 的绘制次数（到达探针；count 为几何数、不计入次数）==")
    L.append("%d 个 FS key：A 帧数=%d，B 帧数=%d" % (len(rows), na, nb))
    for k, al, bl, delta, only, a_pid, b_pid, a_vs, b_vs, notes in rows:
        L.append("FS %s | A=%s | B=%s | delta=%s | %s | A_passes=%s | B_passes=%s | A_vs=%s | B_vs=%s | notes=%s" %
                 (k, "/".join(map(str, al)), "/".join(map(str, bl)), delta, only,
                  ",".join("p%d" % x for x in sorted(a_pid)) or "-",
                  ",".join("p%d" % x for x in sorted(b_pid)) or "-",
                  _fmt_set(a_vs), _fmt_set(b_vs), "; ".join(notes) or "-"))
    L.append("== 3. 比较限制 ==")
    L.append("- 索引只代表 draw「到达探针」（passdbg_draw 在停绘过滤与管线检查之前记录），不等于已提交/已发出，也不证明写了像素。")
    L.append("- 未提交、主动过滤（skipfs/onlyfs/attctl）、管线创建失败与最终画面要分开看。")
    L.append("- count 是索引/顶点数，不是绘制次数；count 变化只标「几何信息不同」。")
    L.append("- 多帧（同侧多文件）不一致标「波动/需复核」，跨后端不要直接定性为缺失。")
    return L, 0


def agg(a_paths, b_paths):
    lines, code = agg_report(a_paths, b_paths)
    print("\n".join(lines))
    return code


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
    if cmd == "agg":  # D-2: 按完整 FS key 聚合比较（只读本地 index，不建 HDC 连接）
        a = [x for x in args[0].split(",") if x]
        b = [x for x in args[1].split(",") if x]
        return agg(a, b)
    if cmd == "pipes":
        pipes(args[0], int(args[1]) if len(args) > 1 else 0)
        return 0

    h = Hdc(load_cfg())
    # b223 (review3): a failed transfer is a failure - every control write below exits non-zero when send_bytes failed
    if cmd == "req_next":
        ok = h.send_bytes(b"next", "passdump_req")[0]
        print("req_next", ok)
        return 0 if ok else 1
    elif cmd == "req":
        ok = h.send_bytes(args[0].encode("ascii"), "passdump_req")[0]
        print("req", args[0], ok)
        return 0 if ok else 1
    elif cmd == "skipfs":
        data = ",".join(x for x in (args[0] if args else "").split(",") if x).encode("ascii")
        ok = h.send_bytes(data, "skipfs")[0]
        print("skipfs", repr(data), ok)
        return 0 if ok else 1
    elif cmd == "onlyfs":  # b133: keep-list - draw only these fs key prefixes, skip everything else ("" clears)
        data = ",".join(x for x in (args[0] if args else "").split(",") if x).encode("ascii")
        ok = h.send_bytes(data, "onlyfs")[0]
        print("onlyfs", repr(data), ok)
        return 0 if ok else 1
    elif cmd == "attctl":
        data = ",".join(x for x in (args[0] if args else "").split(",") if x).encode("ascii")
        ok = h.send_bytes(data, "attctl")[0]
        print("attctl", repr(data), ok)
        return 0 if ok else 1
    elif cmd == "drawctl":  # b267: per-pass skip rules (p<id>:<fs> / p<id>:* / p<id>), "" clears
        data = ",".join(x for x in (args[0] if args else "").split(",") if x).encode("ascii")
        ok = h.send_bytes(data, "drawctl")[0]
        print("drawctl", repr(data), ok)
        return 0 if ok else 1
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
        tot_line = None
        for m in RE_TOTAL_LINE.finditer(text):
            fr = int(m.group(1)); tot_line = m.group(0)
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
        # 同帧日志总数旁证（尾段完整性的唯一外证）：落 f<N>_total.txt，agg 的 assess_index 会读它核对
        rc = 0
        if tot_line:
            tp = os.path.join(outdir, f"f{fr}_total.txt")
            with open(tp, "w", encoding="utf-8") as f:
                f.write(tot_line + "\n")
            mt = RE_TOTAL_LINE.match(tot_line)
            ps, _ = parse_index_text(raw.decode("utf-8", "replace"))
            got_p, got_d = len(ps), sum(len(p["draws"]) for p in ps)
            live = (got_p, got_d) == (int(mt.group(2)), int(mt.group(3)))
            print("total check: log passes=%s draws=%s | index passes=%d draws=%d -> %s (saved %s)" %
                  (mt.group(2), mt.group(3), got_p, got_d, "一致" if live else "不一致（尾段可能缺失）",
                   os.path.basename(tp)))
            if not live:
                rc = 3  # b223 (review3): index vs same-frame log total mismatch -> non-zero exit
        else:
            print("no same-frame total in botw-native.log -> 尾段未核实（无旁证）")
        summary(fn)
        return rc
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
        if not ids:
            print("f%d index has no passes" % fr)
            return 1
        okn = 0
        missing = []
        for i in ids:
            if want is not None and i not in want:
                continue
            got = 0
            ok, data = h.recv(f"passdump/f{fr}/p{i:03d}.png")
            if ok:
                with open(os.path.join(outdir, f"p{i:03d}.png"), "wb") as f:
                    f.write(data)
                okn += 1
                got += 1
            else:
                # b223 (review3): also pull slot-suffixed dumps (p<id>_c<slot>.png, LARECOMP_MLN_PDPNG_PASSES mode)
                for suf in range(8):
                    ok, data = h.recv(f"passdump/f{fr}/p{i:03d}_c{suf}.png")
                    if not ok:
                        break
                    with open(os.path.join(outdir, f"p{i:03d}_c{suf}.png"), "wb") as f:
                        f.write(data)
                    okn += 1
                    got += 1
            if got == 0:
                missing.append(i)
                print("p%03d: missing" % i)
        print("frame %d: pulled %d png(s) -> %s" % (fr, okn, outdir))
        if want is not None:
            absent = sorted(set(want) - set(ids))
            if absent:
                print("requested pass ids not in index: %s" % ",".join(map(str, absent)))
                return 1
            if missing:
                return 1  # b223 (review3): a requested pass image that is absent is an error
        elif okn == 0:
            return 1
    elif cmd == "read":
        ok, raw = h.recv(args[0])
        print("read", args[0], ok, raw[:400] if ok else raw)
        if not ok:
            return 1
    else:
        print("unknown cmd:", cmd)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())