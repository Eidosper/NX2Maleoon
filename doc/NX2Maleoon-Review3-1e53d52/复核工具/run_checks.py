"""Offline checks ONLY. From the pinned NX2Maleoon root: python -B ../.../run_checks.py"""
from pathlib import Path
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
here = Path(__file__).resolve().parent
old = Path("doc/NX2Maleoon-Review2-d8df0be/复核工具")
if not Path("tools/tests/test_mln_view_extent.py").is_file():
    sys.exit("Run from the NX2Maleoon 1e53d52 root.")


def run(title, *args, check_skips=False):
    print("\n==== " + title + " ====", flush=True)
    if check_skips:
        res = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=240)
        sys.stdout.buffer.write(res.stdout)
        sys.stdout.flush()
        if b"skipped=" in res.stdout or b"Ran 19 tests" not in res.stdout:
            raise SystemExit("Unexpected test count or skip. Check the SDK, compiler and checkout.")
        res.check_returncode()
    else:
        subprocess.run(args, check=True, timeout=240)


py = [sys.executable, "-B"]
run("Repository tests", *py, "-m", "unittest", "discover", "-s", "tools/tests", "-p", "test_*.py",
    check_skips=True)
run("Graphics control-flow witnesses", *py, here / "verify_b221.py")
run("CLI witnesses", *py, here / "nxreview3_evidence.py")
run("Frame checker - synthetic only", *py, here / "check_frame.py", "--self-test")
if (old / "verify_d8.py").exists():
    run("Previous D2 cases", *py, old / "verify_d8.py", "--python-only")
else:
    print("OPTIONAL previous D2 tool absent")
if shutil.which("pwsh") and (old / "measure_rate.ps1").is_file():
    run("Rate parser - synthetic only", "pwsh", "-NoProfile", "-File", old / "measure_rate.ps1", "-SelfTest")
else:
    print("OPTIONAL rate self-test unavailable")
print("\nBASELINE REPRODUCED. Known defects are expected here. No device used.")
