#!/usr/bin/env python3
"""NX2Maleoon 1e53d52 的 passdbg_cli 离线复核。只依赖 Python 3.8+ 标准库。

在该版本仓库根目录运行 python -B path/to/nxreview3_evidence.py。
不读取本地设备配置，不启动 HDC。测试数据、传输和文件写入均在内存里模拟。
仅测试 Python 端的索引判断、文件名和返回码，不验证 PNG 像素或 GPU 行为。

SAME 表示与旧版实测一致，target 为建议的修复后行为。
退出码 0 表示全部复现（包括缺陷），1 表示行为变化，2 表示运行错误。
"""

import contextlib
import hashlib
import importlib.util
import io
from pathlib import Path
import sys
from unittest.mock import Mock, mock_open, patch


SOURCE = Path("tools/passdbg_cli.py")
BASE_SHA256 = "6b31d4c2e5ab173a8a5b055f714f69c4922bc6e87f457de8967f5fd474644c7b"
INDEX = (
    "pass 0: 1 draws\n"
    "  c0: ser 1 800x450 nvnfmt 0x25 vk 37\n"
    "  c1: ser 2 800x450 nvnfmt 0x25 vk 37\n"
    "  draw: vs 1111111111111111 fs 123456780000000a blend 0x0 colour mask 0xff count 3\n"
)
TOTAL = "passdump: frame 7 passes=1 draws=1\n"
WRONG_COUNT = TOTAL.replace("draws=1", "draws=2")


def load_cli():
    sys.dont_write_bytecode = True
    data = SOURCE.read_bytes()
    # Git checkouts on Windows may have CRLF instead of LF.
    same = hashlib.sha256(data.replace(b"\r\n", b"\n")).hexdigest() == BASE_SHA256
    print("tools/passdbg_cli.py | normalized content vs 1e53d52:", "same" if same else "different")
    spec = importlib.util.spec_from_file_location("review_passdbg_cli", SOURCE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def assess(cli, sidecar):
    files = {"f7_index.txt": INDEX}
    if sidecar is not None:
        files["f7_total.txt"] = sidecar

    def read(path, *args, **kwargs):
        return io.StringIO(files[str(path)])

    with patch("builtins.open", side_effect=read), patch("os.path.isfile", side_effect=files.__contains__):
        info, _ = cli.assess_index("f7_index.txt")
    if not info["ok"]:
        return "rejected"
    if any(note.startswith("完整") for note in info["note"]):
        return "complete"
    if any("未核实" in note for note in info["note"]):
        return "unverified"
    return "other"


def run_cli(cli, args, images=None):
    device = {"botw-native.log": TOTAL.encode(), "passdump/f7/index.txt": INDEX.encode()}
    for name, payload in (images or {}).items():
        device["passdump/f7/" + name] = payload
    hdc = Mock(spec=cli.Hdc)
    hdc.recv.side_effect = lambda p: (p in device, device.get(p, b"missing"))
    hdc.send_bytes.return_value = (False, "simulated send failure")
    sink = mock_open()
    out = io.StringIO()
    with contextlib.ExitStack() as stack:
        stack.enter_context(patch.object(cli, "Hdc", return_value=hdc))
        stack.enter_context(patch.object(cli, "load_cfg", return_value="test"))
        stack.enter_context(patch.object(sys, "argv", ["passdbg_cli.py"] + args))
        stack.enter_context(patch("subprocess.Popen", side_effect=RuntimeError("no subprocess allowed")))
        stack.enter_context(patch("os.makedirs"))
        stack.enter_context(patch("builtins.open", sink))
        stack.enter_context(contextlib.redirect_stdout(out))
        rc = cli.main()
    return rc, hdc, sink, out.getvalue()


def cases(cli):
    for label, sidecar, baseline, target in [
        ("A1 matching f7", TOTAL, "complete", "complete"),
        ("A2 absent", None, "unverified", "unverified"),
        ("A3 wrong count", WRONG_COUNT, "rejected", "rejected"),
        ("A4 f8 in f7_total", TOTAL.replace("frame 7", "frame 8"), "complete", "rejected"),
        ("A5 conflicting f7 totals", TOTAL + WRONG_COUNT, "complete", "rejected"),
    ]:
        yield label, assess(cli, sidecar), baseline, target

    # The HDC stub returns opaque bytes. No image decoder is involved in the CLI.
    for label, images, saved, target in [
        ("B1 default", {"p000.png": b"main"}, 1, "save main, rc=0"),
        ("B2 selected MRT", {"p000_c0.png": b"c0", "p000_c1.png": b"c1"}, 0,
         "fetch c0+c1 in selected mode or report failure, rc!=0 on zero saves"),
        ("B3 missing", {}, 0, "rc!=0 for explicitly requested pass"),
    ]:
        rc, hdc, sink, _ = run_cli(cli, ["pullpng", "out", "0"], images)
        names = [c.args[0] for c in hdc.recv.call_args_list]
        png = [p for p in names if p.endswith(".png")]
        writes = sink.return_value.write.call_count
        actual = "request={} saved={} rc={}".format(",".join(png), writes, rc)
        baseline = "request=passdump/f7/p000.png saved={} rc=0".format(saved)
        yield label, actual, baseline, target

    for number, args, remote, payload in [
        (1, ["req_next"], "passdump_req", b"next"),
        (2, ["req", "7"], "passdump_req", b"7"),
        (3, ["skipfs", "12345678"], "skipfs", b"12345678"),
        (4, ["onlyfs", "12345678"], "onlyfs", b"12345678"),
        (5, ["attctl", "12345678:2"], "attctl", b"12345678:2"),
    ]:
        rc, hdc, _, out = run_cli(cli, args)
        hdc.send_bytes.assert_called_once_with(payload, remote)
        actual = "printed_False={} rc={}".format("False" in out, rc)
        yield "C{} {} send failure".format(number, args[0]), actual, "printed_False=True rc=0", "rc!=0"


def main():
    print("SAME = reproduced 1e53d52 behavior, including defects. Target = recommended behavior.")
    count = changed = 0
    try:
        for label, actual, baseline, target in cases(load_cli()):
            count += 1
            changed += actual != baseline
            state = "SAME" if actual == baseline else "CHANGED"
            print("[{}] {} | actual={} | target={}".format(state, label, actual, target))
            if actual != baseline:
                print("  baseline=" + baseline)
    except Exception as exc:
        print("ERROR", type(exc).__name__, str(exc), file=sys.stderr)
        return 2
    print("Reproduced {}/{} behaviors. These are not device tests.".format(count - changed, count))
    return 1 if changed else 0


if __name__ == "__main__":
    sys.exit(main())
