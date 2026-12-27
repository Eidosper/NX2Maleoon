# -*- coding: utf-8 -*-
"""Check a single explicit frame/pass and PNG(s). No capture, input or device writes.
Run from NX2Maleoon 1e53d52. Requires Pillow. --self-test uses only synthetic data.
--local DIR expects fN_total.txt, fN_index.txt and pNNN[_cI].png in DIR.
--device reads existing files through the repository HDC receiver into a new host directory.
"""
import argparse
from datetime import datetime, timezone
from hashlib import sha256
import importlib.util
import io
import json
from pathlib import Path
import re
import sys
import tempfile
from PIL import Image

sys.dont_write_bytecode = True
source = Path("tools/passdbg_cli.py")
if not source.is_file():
    sys.exit("Run from the trusted NX2Maleoon root.")
spec = importlib.util.spec_from_file_location("repo_passdbg", source)
cli = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cli)
ATT = re.compile(r"c(\d+): ser (-?\d+) (\d+)x(\d+) nvnfmt (0x[0-9a-fA-F]+) vk (\d+)")


def require(ok, why):
    if not ok:
        raise ValueError(why)


def check(read, wd, frame, pid, slots):
    """Reject ambiguous data. Matching frame numbers cannot prove run or image identity."""
    prefix = f"passdump/f{frame}/"
    lines = read("botw-native.log").decode("utf-8", "replace").splitlines()
    hits = [s.strip() for s in lines if re.match(rf"^passdump: frame {frame}\b", s.strip())]
    require(len(hits) == 1 and cli.RE_TOTAL.fullmatch(hits[0]), "missing, repeated or invalid frame total")
    total = (hits[0] + "\n").encode("utf-8")
    index = read(prefix + "index.txt")
    index.decode("utf-8")
    index_file = wd / f"f{frame}_index.txt"
    index_file.write_bytes(index)
    (wd / f"f{frame}_total.txt").write_bytes(total)
    info, passes = cli.assess_index(str(index_file), strict=True)
    require(info["ok"] and not info["trunc"], "invalid index: " + str(info["reject"] + info["trunc"]))
    require(0 <= pid < len(passes) and passes[pid]["id"] == pid, "pass missing")
    atts = {}
    for line in passes[pid]["atts"]:
        if line.startswith("depth"):
            continue
        m = ATT.fullmatch(line)
        require(m, "unrecognized attachment: " + line)
        slot, ser, w, h, fmt, vk = (int(v, 0) for v in m.groups())
        require(slot not in atts, "duplicate slot")
        atts[slot] = (ser, w, h, fmt, vk)
    requested = [0] if slots is None else slots
    require(requested and len(set(requested)) == len(requested), "empty/duplicate slot selection")
    stat = {"frame": frame, "pass": pid, "index_sha256": sha256(index).hexdigest(),
            "total": hits[0], "files": [],
            "note": "File checks only. Verify run, active view, generation and writer independently."}
    for slot in requested:
        require(slot in atts and 0 <= slot < 8, f"c{slot} absent from this pass")
        ser, w, h, fmt, vk = atts[slot]
        suffix = "" if slots is None else f"_c{slot}"
        name = f"p{pid:03d}{suffix}.png"
        payload = read(prefix + name)
        with Image.open(io.BytesIO(payload)) as im:
            require(im.format == "PNG" and im.size == (w, h), "format or extent mismatch: " + name)
            im.verify()
        row = dict(name=name, serial=ser, width=w, height=h, guest_fmt=hex(fmt),
                   vk=vk, sha256=sha256(payload).hexdigest())
        with Image.open(io.BytesIO(payload)) as im:
            im.load()
            if vk == 64:
                require("A" in im.getbands(), "alpha channel missing: " + name)
                hist = im.getchannel("A").histogram()
                row["alpha_counts"] = {str(i): hist[i] for i in (0, 85, 170, 255)}
                require(sum(row["alpha_counts"].values()) == w*h, "unexpected two-bit alpha encoding")
        (wd / name).write_bytes(payload)
        stat["files"].append(row)
    return stat


def self_test():
    def png(w, a):
        buf = io.BytesIO()
        im = Image.new("RGBA", (w, 1), (10, 20, 30, a))
        im.save(buf, format="PNG")
        return buf.getvalue()

    t = b"passdump: frame 7 passes=1 draws=1\n"
    ix = (b"pass 0: 1 draws\n  c0: ser 1 2x1 nvnfmt 0x3d vk 64\n  c2: ser 2 2x1 nvnfmt 0x25 vk 37\n"
          b"  draw: vs 1111111111111111 fs 123456780000000a blend 0x0 colour mask 0xf count 3\n")
    folder = "passdump/f7/"
    data = {"botw-native.log": t, folder+"index.txt": ix, folder+"p000.png": png(2, 170),
            folder+"p000_c0.png": png(2, 85), folder+"p000_c2.png": png(2, 255)}
    tests = [
        ("default", None, {}, True),
        ("selected", [0, 2], {}, True),
        ("wrong frame", None, {"botw-native.log": t.replace(b"7", b"8")}, False),
        ("ambiguous", None, {"botw-native.log": t+t.replace(b"draws=1", b"draws=2")}, False),
        ("wrong totals", None, {"botw-native.log": t.replace(b"draws=1", b"draws=2")}, False),
        ("stale hole", [1], {folder+"p000_c1.png": png(2, 255)}, False),
        ("wrong width", [0], {folder+"p000_c0.png": png(1, 255)}, False),
        ("bad alpha", [0], {folder+"p000_c0.png": png(2, 128)}, False),
        ("missing", [0, 2], {folder+"p000_c2.png": None}, False),
    ]
    for name, slots, updates, want in tests:
        fake = dict(data)
        fake.update(updates)

        def read(key):
            if not fake.get(key):
                raise FileNotFoundError(key)
            return fake[key]
        with tempfile.TemporaryDirectory() as root:
            try:
                result = check(read, Path(root), 7, 0, slots)
            except (ValueError, OSError):
                success = False
            else:
                success = True
                expected = "170" if slots is None else "85"
                require(result["files"][0]["alpha_counts"][expected] == 2, "wrong alpha histogram")
            require(want == success, "self-test failed: " + name)
            print("PASS", name, "accept" if success else "reject")
    print(f"{len(tests)}/{len(tests)} synthetic cases; no HDC.")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--self-test", action="store_true")
    mode.add_argument("--local", type=Path)
    mode.add_argument("--device", action="store_true", help="read existing captures via repository HDC")
    ap.add_argument("--frame", type=int)
    ap.add_argument("--pass-id", type=int)
    ap.add_argument("--slots", help="selected attachments, e.g. 0,2. Omit for unsuffixed default C0.")
    args = ap.parse_args()
    if args.self_test:
        self_test()
        return
    n, p = args.frame, args.pass_id
    require(n is not None and n >= 0 and p is not None and 0 <= p < 256, "set --frame N and --pass-id P")
    slots = None if args.slots is None else [int(x) for x in args.slots.split(",")]
    with tempfile.TemporaryDirectory(prefix="nx-frame-") as tmp:
        wd = Path(tmp) / "checked"
        wd.mkdir()
        if args.device:
            class Receiver(cli.Hdc):
                def __init__(self):
                    self.exe, self.bundle, self.work = cli.find_hdc(), cli.load_cfg(), tmp
            hdc = Receiver()

            def read(key):
                ok, raw = hdc.recv(key)
                require(ok and raw, "could not receive " + key)
                return raw
        else:
            def read(key):
                if key == "botw-native.log":
                    content = (args.local / f"f{n}_total.txt").read_bytes()
                    require(len(content.strip().splitlines()) == 1, "local total must be a single line")
                    return content
                name = Path(key).name
                return (args.local / (f"f{n}_index.txt" if name == "index.txt" else name)).read_bytes()
        result = check(read, wd, n, p, slots)
        report = json.dumps(result, indent=2, ensure_ascii=False)
        print(report)
        if args.device:
            stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
            dest = Path("log") / "review3" / stamp / f"f{n}"
            dest.mkdir(parents=True, exist_ok=False)
            for f in wd.iterdir():
                (dest / f.name).write_bytes(f.read_bytes())
            (dest / "checked.json").write_text(report + "\n", encoding="utf-8")
            print("Saved", dest)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, cli.subprocess.TimeoutExpired) as error:
        sys.exit("REJECT: " + str(error))
