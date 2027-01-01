"""Cross-platform hdc discovery and invocation (no hard-coded user paths)."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

from .config import INSTALL_DIR, InstallerConfig

DEV_ECO_DEFAULTS = (
    r"C:\Program Files\Huawei\DevEco Studio",
    r"D:\Program Files\Huawei\DevEco Studio",
    r"D:\DevEco Studio",
)
APP_FILES_VFS = "/data/storage/el2/base/haps/entry/files"   # used by `hdc file send -b`
_Udid_RE = re.compile(r"\b([0-9A-Fa-f]{64})\b")


def app_shell_root(bundle: str) -> str:
    return f"/data/app/el2/100/base/{bundle}/haps/entry/files"


def find_hdc(configured: str = "") -> str:
    """Resolve hdc executable: env > config > bundled tools > PATH > DevEco toolchains."""
    plat_dir = {"win32": "win-x64", "darwin": "mac", "linux": "linux-x64"}.get(sys.platform, sys.platform)
    exe_name = "hdc.exe" if sys.platform == "win32" else "hdc"
    candidates = [
        os.environ.get("NX2M_HDC", ""),
        configured,
        str(INSTALL_DIR / "tools" / plat_dir / exe_name),
        str(INSTALL_DIR / "tools" / sys.platform / exe_name),
        str(INSTALL_DIR / "tools" / exe_name),
        shutil.which("hdc") or "",
    ]
    deveco_roots = []
    if os.environ.get("TOTK_DEVECO"):
        deveco_roots.append(Path(os.environ["TOTK_DEVECO"]))
    if sys.platform == "win32":
        deveco_roots += [Path(p) for p in DEV_ECO_DEFAULTS]
    for r in deveco_roots:
        candidates.append(str(r / "sdk" / "default" / "openharmony" / "toolchains" / exe_name))
    for c in candidates:
        if c and (Path(c).is_file() or shutil.which(c)):
            return c
    return ""


def run_hdc(args: list[str], cfg: InstallerConfig, timeout: int = 8,
            with_target: bool = True) -> tuple[bool, str]:
    exe = find_hdc(cfg.hdc_path)
    if not exe:
        return False, "未找到 hdc（请设置 NX2M_HDC 或把 hdc 放到 installation/tools/）"
    env = os.environ.copy()
    env["HDC_SERVER_PORT"] = str(cfg.hdc_port)
    cmd = [exe]
    if cfg.device and with_target:
        cmd += ["-t", cfg.device]
    cmd += [str(a) for a in args]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True,
                           encoding="utf-8", errors="replace",
                           timeout=timeout, env=env)
        out = (r.stdout or "") + (r.stderr or "")
        return r.returncode == 0, out.strip()
    except (OSError, subprocess.SubprocessError) as e:
        return False, f"hdc 调用失败: {e}"


def shell(cmd: str, cfg: InstallerConfig, timeout: int = 20) -> str:
    _ok, out = run_hdc(["shell", cmd], cfg, timeout=timeout)
    return out


def detect_device(cfg: InstallerConfig) -> tuple[bool, str]:
    ok, out = run_hdc(["list", "targets"], cfg, timeout=8, with_target=False)
    lines = []
    for ln in out.splitlines():
        s = ln.strip()
        if not s or s.startswith("[") or "Connect server failed" in s or "error" in s.lower():
            continue
        if re.fullmatch(r"[0-9A-Za-z][0-9A-Za-z._:-]*", s):
            lines.append(s)
    if not lines:
        return False, "未检测到设备（请确认 USB 连接与开发者模式 / USB 调试授权）"
    if cfg.device and cfg.device in lines:
        return True, cfg.device
    cfg.device = lines[0]
    return True, lines[0]


def get_udid(cfg: InstallerConfig) -> str:
    out = shell("bm get --udid", cfg, timeout=10)
    m = _Udid_RE.search(out)
    return m.group(1).upper() if m else ""


def get_model(cfg: InstallerConfig) -> str:
    out = shell("param get const.product.model", cfg, timeout=10).strip()
    return out if out and not out.startswith("[") and len(out) < 64 else ""


def get_free_space(cfg: InstallerConfig) -> int:
    """Free space on /data in bytes (0 if unknown)."""
    out = shell("df -k /data", cfg, timeout=10).strip()
    for ln in reversed(out.splitlines()):
        parts = ln.split()
        if len(parts) >= 4 and parts[3].isdigit():
            return int(parts[3]) * 1024
    return 0


def remote_sizes(cfg: InstallerConfig, paths: list[str]) -> dict[str, int]:
    if not paths:
        return {}
    quoted = " ".join(f"'{p}'" for p in paths)
    out = shell(f"stat -c '%s %n' {quoted} 2>/dev/null", cfg, timeout=15)
    res: dict[str, int] = {}
    for ln in out.splitlines():
        parts = ln.strip().split(None, 1)
        if len(parts) == 2 and parts[0].isdigit():
            res[parts[1].strip()] = int(parts[0])
    return res


def probe_device(cfg: InstallerConfig, game=None) -> dict:
    """Check HAP / game body / DLC presence on the connected phone for cfg.bundle.

    Returns {"device", "model", "udid", "free", "hap", "game", "dlc",
             "sizes", "notes", "files_root"}.
    """
    ok, dev = detect_device(cfg)
    result = {
        "device": dev if ok else "", "model": "", "udid": "", "free": 0,
        "hap": None, "game": None, "dlc": None,
        "sizes": {}, "notes": [], "files_root": "",
    }
    if not ok:
        result["notes"].append(dev)
        return result
    cfg.device = dev

    ok_hap, out_hap = run_hdc(["shell", "bm", "dump", "-n", cfg.bundle], cfg, timeout=12)
    head = out_hap.lower()
    result["hap"] = bool(ok_hap and cfg.bundle in out_hap and '"bundleName"' in out_hap
                         and not out_hap.startswith("error:"))

    # Device-level info is independent of whether this bundle is installed
    result["udid"] = get_udid(cfg)
    result["model"] = get_model(cfg)
    result["free"] = get_free_space(cfg)

    root = app_shell_root(cfg.bundle)
    result["files_root"] = root

    # Game body: legacy/primary game-botw/romfs.bin + runtime-index.bin, or game.data_dir/romfs.bin
    romfs_rel = (game.data_dir if (game and game.data_dir) else "game-botw") + "/romfs.bin"
    index_rel = (game.data_dir if (game and game.data_dir) else "game-botw") + "/runtime-index.bin"
    exefs_rel = "extracted/exefs/main"
    dlc_candidates = []
    if game and game.dlc_file:
        dlc_candidates.append(game.dlc_file)
    for extra in ("dlc/aoc.bin", "v190/dlc/aoc.bin"):
        if extra not in dlc_candidates:
            dlc_candidates.append(extra)

    check_paths = [f"{root}/{romfs_rel}", f"{root}/{index_rel}", f"{root}/{exefs_rel}",
                   f"{root}/extracted/romfs.bin"] + [f"{root}/{d}" for d in dlc_candidates]
    sizes = remote_sizes(cfg, check_paths)
    result["sizes"] = sizes

    romfs_sz = sizes.get(f"{root}/{romfs_rel}", 0)
    index_sz = sizes.get(f"{root}/{index_rel}", 0)
    alt_sz = sizes.get(f"{root}/extracted/romfs.bin", 0)
    exefs_sz = sizes.get(f"{root}/{exefs_rel}", 0)
    min_romfs = (10 << 30) if cfg.bundle.endswith("botw") or (game and game.slug == "botw") else 1

    if (romfs_sz >= min_romfs and (index_sz > 0 or alt_sz >= min_romfs)) or alt_sz >= min_romfs:
        result["game"] = True
        if exefs_sz == 0:
            result["notes"].append("ROMFS 镜像已在位，extracted/exefs/main 未找到（部分包内置代码库时可正常启动）")
    else:
        result["game"] = False

    dlc_hit = next((f"{root}/{d}" for d in dlc_candidates if sizes.get(f"{root}/{d}", 0) > (1 << 20)), None)
    result["dlc"] = dlc_hit is not None
    if dlc_hit:
        result["dlc_path"] = dlc_hit[len(root) + 1:]
    result["checked_at"] = time.time()
    return result


def install_hap_file(cfg: InstallerConfig, hap: Path, timeout: int = 600,
                     progress=None) -> tuple[bool, str]:
    shell(f"aa force-stop {cfg.bundle}", cfg, timeout=10)
    ok, out = run_hdc(["install", "-r", str(hap)], cfg, timeout=timeout)
    success = ok and "success" in out.lower() and "fail" not in out.lower()[:80]
    if progress:
        progress(out)
    return success, out
