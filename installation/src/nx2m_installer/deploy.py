"""Real device deployment: HAP install, game body push, DLC push (with progress & cancel).

Safety rules (aligned with project conventions):
- `hdc file send -b <bundle>` into /data/storage/el2/base/haps/entry/files/... (app sandbox)
- Skip files already on device with identical size + SHA-256 (16 sampled MiB blocks for big files)
- Never touch files/save/ or save-points/
- Keep phone awake only via non-locking screen timeout override? We deliberately do NOT change
  system power settings here; pushes run in background threads with cancellable subprocesses.
"""
from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from . import hdc, signing
from .config import INSTALL_DIR, InstallerConfig
from .hdc import APP_FILES_VFS, app_shell_root


class DeployError(Exception):
    pass


class DeployCancelled(Exception):
    pass


def _check_cancel(cancel: threading.Event | None) -> None:
    if cancel is not None and cancel.is_set():
        raise DeployCancelled("用户取消了操作")


def _read_bytes(p: subprocess.Popen) -> int:
    """Bytes read by hdc process so far (Windows I/O counters; 0 on mac/linux)."""
    if sys.platform != "win32":
        return 0
    import ctypes

    class IoCounters(ctypes.Structure):
        _fields_ = [(n, ctypes.c_ulonglong) for n in
                    ("ReadOps", "WriteOps", "OtherOps", "ReadBytes", "WriteBytes", "OtherBytes")]

    io = IoCounters()
    ok = ctypes.windll.kernel32.GetProcessIoCounters(ctypes.c_void_p(int(p._handle)), ctypes.byref(io))
    return int(io.ReadBytes) if ok else 0


def _remote_size(cfg: InstallerConfig, remote_abs: str) -> int | None:
    out = hdc.shell(f"stat -c %s '{remote_abs}' 2>/dev/null", cfg, timeout=15).strip()
    return int(out) if out.isdigit() else None


def _sha256_local(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(4 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _same_on_phone(cfg: InstallerConfig, local: Path, rel: str) -> bool:
    root = app_shell_root(cfg.bundle)
    rpath = f"{root}/{rel}"
    size = local.stat().st_size
    if _remote_size(cfg, rpath) != size:
        return False
    if size <= 16 << 20:
        want = _sha256_local(local)
        got = hdc.shell(f"sha256sum '{rpath}'", cfg, timeout=60).split()
        return bool(got) and got[0] == want
    mb = max(size >> 20, 1)
    offs = sorted({i * (mb - 1) // 15 for i in range(16)})
    want = []
    with open(local, "rb") as f:
        for o in offs:
            f.seek(o << 20)
            want.append(hashlib.sha256(f.read(1 << 20)).hexdigest())
    cmd = ("for o in " + " ".join(map(str, offs))
           + f"; do dd if='{rpath}' bs=1048576 skip=$o count=1 2>/dev/null | sha256sum; done")
    got = [ln.split()[0] for ln in hdc.shell(cmd, cfg, timeout=120).splitlines() if ln.strip()]
    return got == want


def _ensure_dirs(cfg: InstallerConfig, rel_dirs: list[str]) -> bool:
    root = app_shell_root(cfg.bundle)
    ok_all = True
    for i in range(0, len(rel_dirs), 40):
        chunk = rel_dirs[i:i + 40]
        cmd = "mkdir -p " + " ".join(f"'{root}/{d}'" for d in chunk)
        out = hdc.shell(cmd, cfg, timeout=20)
        if "No such file" in out or "Permission denied" in out:
            ok_all = False
    return ok_all


def bootstrap_sandbox(cfg: InstallerConfig, wait_dir: str = "", log=None) -> bool:
    """Start runtime once without game page so ArkTS creates sandbox dirs, then stop it."""
    b = cfg.bundle
    if log:
        log("沙箱目录尚未就绪，正在启动一次应用运行时以创建目录…")
    hdc.shell(f"aa force-stop {b}", cfg, timeout=10)
    hdc.shell(f"aa start -b {b} -a EntryAbility --ps command start", cfg, timeout=15)
    root = app_shell_root(b)
    t0 = time.time()
    time.sleep(3)
    while time.time() - t0 < 25:
        if not wait_dir:
            break
        out = hdc.shell(f"ls -d '{root}/{wait_dir}' 2>&1", cfg, timeout=8)
        if "No such file" not in out and f"/{wait_dir}" in out:
            break
        time.sleep(2)
    time.sleep(2)
    hdc.shell(f"aa force-stop {b}", cfg, timeout=10)
    return True


def push_file(cfg: InstallerConfig, local: Path, rel: str,
              done_base: int = 0, total_bytes: int = 0, progress=None,
              log=None, cancel: threading.Event | None = None) -> int:
    """Send one file to files/<rel>; returns size sent (0 if skipped). Never touches save/."""
    _check_cancel(cancel)
    if rel.startswith("save") or "/save/" in f"/{rel}":
        raise DeployError(f"安全红线：拒绝写入存档目录 {rel}")
    local = Path(local)
    if not local.is_file():
        raise DeployError(f"本地文件不存在：{local}")
    size = local.stat().st_size
    rel = rel.replace("\\", "/").lstrip("/")
    rel_dir = rel.rsplit("/", 1)[0] if "/" in rel else ""

    if rel_dir and not _ensure_dirs(cfg, [rel_dir]):
        bootstrap_sandbox(cfg, rel_dir, log=log)
        _ensure_dirs(cfg, [rel_dir])

    if _same_on_phone(cfg, local, rel):
        if log:
            log(f"跳过相同文件：{rel}（手机端大小与哈希一致）")
        if progress:
            progress(done_base + size, max(total_bytes, size), f"已跳过 {local.name}")
        return 0

    if log:
        log(f"开始发送 {local.name}（{size / (1 << 20):.1f} MB）→ {rel}")

    exe = hdc.find_hdc(cfg.hdc_path)
    env = os.environ.copy()
    env["HDC_SERVER_PORT"] = str(cfg.hdc_port)
    args = [exe]
    if cfg.device:
        args += ["-t", cfg.device]
    remote_vfs = f"{APP_FILES_VFS}/{rel}"
    args += ["file", "send", "-b", cfg.bundle, str(local), remote_vfs]

    for attempt in (1, 2):
        _check_cancel(cancel)
        try:
            p = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        except OSError as e:
            raise DeployError(f"无法启动 hdc file send：{e}")
        chunks: list[bytes] = []

        def reader():
            try:
                while True:
                    b = p.stdout.read(65536)
                    if not b:
                        break
                    chunks.append(b)
            except Exception:
                pass

        th = threading.Thread(target=reader, daemon=True)
        th.start()
        cancelled = False
        while True:
            try:
                p.wait(timeout=0.8)
                break
            except subprocess.TimeoutExpired:
                if cancel is not None and cancel.is_set():
                    p.kill()
                    cancelled = True
                    break
                if progress:
                    n = _read_bytes(p)
                    progress(done_base + min(n, size), max(total_bytes, size),
                             f"发送 {local.name} · {size / (1 << 20):.0f} MB")
        th.join(timeout=10)
        if cancelled:
            raise DeployCancelled("推送已被取消（中断的文件下次会完整重传覆盖）")

        out = b"".join(chunks).decode("utf-8", "replace")
        if "finish" in out.lower() or "file transfer success" in out.lower() or (
                "success" in out.lower() and "fail" not in out.lower()):
            if progress:
                progress(done_base + size, max(total_bytes, size), f"已发送 {local.name}")
            return size
        if attempt == 1 and ("/" not in out or True):
            # folder missing in sandbox: bootstrap runtime and retry once
            if log:
                log(f"{local.name} 首次发送未完成，正在重建沙箱目录后重试…")
            bootstrap_sandbox(cfg, rel_dir, log=log)
            _ensure_dirs(cfg, [rel_dir]) if rel_dir else None
            continue
        raise DeployError(f"发送 {local.name} 失败：{out.strip()[-300:]}")
    return size


def push_many(cfg: InstallerConfig, pairs: list[tuple[Path, str]], progress=None,
              log=None, cancel: threading.Event | None = None) -> tuple[int, int]:
    """Push (local, rel) list with size/hash skip; returns (sent_count, skipped_count)."""
    if not pairs:
        raise DeployError("没有可推送的文件")
    missing = [str(p) for p, _ in pairs if not Path(p).is_file()]
    if missing:
        raise DeployError("缺少要推送的本地文件：" + "、".join(missing[:3]))
    ok, dev = hdc.detect_device(cfg)
    if not ok:
        raise DeployError(dev)
    total = sum(Path(p).stat().st_size for p, _ in pairs)
    done = 0
    sent = skipped = 0
    for local, rel in pairs:
        _check_cancel(cancel)
        sz = Path(local).stat().st_size
        before_done = done
        n = push_file(cfg, local, rel, done_base=before_done, total_bytes=total,
                      progress=progress, log=log, cancel=cancel)
        done = before_done + sz
        if progress:
            progress(done, total, f"推送中 · {local.name}")
        if n == 0:
            skipped += 1
        else:
            sent += 1
    if log:
        log(f"本批次完成：发送 {sent} 个文件，{skipped} 个已在手机端且完全一致已跳过")
    return sent, skipped


# ---------------- High-level operations (run on worker threads) ----------------

def prepare_hap(cfg: InstallerConfig, bundle: str, src_hap: str | Path | None = None,
                log=None) -> tuple[Path, signing.SigningMaterial]:
    mat, info = signing.material_for(cfg, bundle, hdc.get_udid(cfg) if hdc.detect_device(cfg)[0] else "")
    if not mat:
        raise DeployError(f"还没有适用于包名 {bundle} 的签名材料。\n"
                          "请先点「登录华为网页获取签名材料」，或「导入签名材料」选择已有的 .p12/.cer/.p7b。")
    if not info.get("valid"):
        raise DeployError(f"签名材料校验未通过：{'；'.join(info.get('problems', []))}\n请重新获取或导入匹配该包名的材料。")
    src = Path(src_hap) if src_hap else signing.default_source_hap(cfg)
    out, msg = signing.prepare_signed_hap(cfg, bundle, mat, src_hap=src, log=log)
    if out is None:
        raise DeployError(msg)
    return out, mat


def push_hap(cfg: InstallerConfig, bundle: str, src_hap: str | Path | None = None,
             progress=None, log=None, cancel: threading.Event | None = None) -> None:
    _check_cancel(cancel)
    ok, dev = hdc.detect_device(cfg)
    if not ok:
        raise DeployError(dev)
    log and log(f"目标设备 {dev}，准备推送 HAP（包名 {bundle}）…")
    if progress:
        progress(0, 100, "正在检查/生成签名 HAP…")
    signed_hap, _mat = prepare_hap(cfg, bundle, src_hap, log=log)
    _check_cancel(cancel)
    if progress:
        progress(10, 100, "正在安装 HAP 到手机…")
    log and log(f"执行 hdc install -r {signed_hap.name} …")
    success, out = hdc.install_hap_file(cfg, signed_hap, timeout=600)
    if not success:
        hint = ""
        if "9568423" in out or "unauthorized" in out.lower() or "udid" in out.lower():
            hint = "\n提示：设备 UDID 不在 Profile 白名单内，请重新获取签名材料（会自动登记当前手机 UDID）后重试。"
        raise DeployError("HAP 安装失败：" + out.strip()[-400:] + hint)
    log and log("HAP 安装成功，正在启动一次运行时初始化沙箱目录…")
    bootstrap_sandbox(cfg, "", log=log)
    if progress:
        progress(100, 100, "HAP 已安装")
    log and log("推送 HAP 完成（同包名覆盖安装不会影响 files/save 存档）。")


def resolve_extracted_dir(cfg: InstallerConfig, entry, log=None,
                          allow_unpack: bool = True) -> Path:
    """Find an unpacked BOTW dir (exefs + romfs) or extract an archive using prod.keys."""
    p = entry.primary_dir()
    if p is not None and (p / "exefs").is_dir():
        return p
    # check entry archive or cfg.library_dir subpaths
    arc = entry.primary_archive()
    if arc and allow_unpack and entry.slug == "botw":
        from .prodkeys import resolve_prod_keys
        keys = resolve_prod_keys(cfg)
        if not keys or not keys.is_file():
            raise DeployError("当前只识别到压缩包本体，解包需要 prod.keys：请先点「选择 prod.keys」（支持选目录自动遍历子目录）。")
        repo = INSTALL_DIR.parent
        script = repo / "backends" / "BOTW2MaleoonNative" / "native-harmonyos" / "tools" / "extract_botw.py"
        if not script.is_file():
            raise DeployError(f"未找到解包脚本：{script}")
        # find update nca/nsp beside base if only one archive recorded: look for v1114112 / update tag in same folder
        folder = arc.parent
        updates = [x for x in folder.glob("*") if x.suffix.lower() in (".nsp", ".nsz", ".xci")
                   and (x.name != arc.name) and any(k in x.name for k in ("v1114112", "update", "Update", "1.9.0", "upd"))]
        upd = updates[0] if updates else arc
        if upd == arc:
            raise DeployError("压缩包模式下还需要找到 1.9.0 更新包（v1114112）才能合并出 1.9.0 目录；"
                              "建议直接选择已解压缩的 extracted 目录（exefs/ + romfs/）。")
        out = INSTALL_DIR / "work" / entry.slug / "extracted"
        log and log(f"正在从压缩包解包合并 1.9.0（约需数十 GB 磁盘空间与时间）→ {out}")
        cmd = [sys.executable, "-I", str(script), "--base", str(arc), "--update", str(upd),
               "--keys", str(keys), "--out", str(out)]
        proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=7200)
        if proc.returncode != 0 or not (out / "exefs").is_dir():
            raise DeployError("容器解包失败：" + ((proc.stdout or "") + (proc.stderr or "")).strip()[-400:])
        log and log("容器解包合并完成。")
        return out
    raise DeployError("该游戏条目下没有已解压目录（需要包含 exefs/ 和 romfs/ 的目录）。请重新打开对应文件夹入库。")


def find_local_romfs_packed(cfg: InstallerConfig, src_dir: Path | None) -> tuple[Path | None, Path | None]:
    """Locate romfs.bin + runtime-index.bin from known dirs."""
    candidates = []
    if cfg.romfs_dir:
        candidates.append(Path(cfg.romfs_dir))
        candidates.append(Path(cfg.romfs_dir) / "romfs-packed")
    candidates.append(INSTALL_DIR / "work" / "botwrecomp" / "romfs-packed")
    repo = INSTALL_DIR.parent
    candidates += [
        repo / "backends" / "BOTW" / "prepared" / "botw-1.9.0" / "romfs-packed",
        repo / "temp" / "prepared" / "botw-1.9.0" / "romfs-packed",
        repo / "prepared" / "botw-1.9.0" / "romfs-packed",
    ]
    if src_dir:
        candidates += [src_dir / "romfs-packed", src_dir.parent / "romfs-packed", src_dir / "packed"]
    for d in candidates:
        if (d / "romfs.bin").is_file() and (d / "runtime-index.bin").is_file():
            return d / "romfs.bin", d / "runtime-index.bin"
    # search shallow romfs.bin files paired with runtime-index.bin (bounded)
    if src_dir:
        for f in src_dir.glob("**/romfs.bin"):
            try:
                if f.stat().st_size > (1 << 30) and (f.parent / "runtime-index.bin").is_file():
                    return f, f.parent / "runtime-index.bin"
            except OSError:
                pass
    return None, None


def push_game_body(cfg: InstallerConfig, entry, romfs_packed_dir: str | Path | None = None,
                   progress=None, log=None, cancel: threading.Event | None = None) -> None:
    """Push exefs, optional botwgame.so, ROMFS image (skipped when already on phone), link."""
    if not entry:
        raise DeployError("未选择游戏")
    ok, dev = hdc.detect_device(cfg)
    if not ok:
        raise DeployError(dev)
    src_dir = resolve_extracted_dir(cfg, entry, log=log)
    log and log(f"游戏本体来源目录：{src_dir}")

    pairs: list[tuple[Path, str]] = []
    exefs = src_dir / "exefs"
    for f in sorted(exefs.iterdir()):
        if f.is_file():
            pairs.append((f, f"extracted/exefs/{f.name}"))

    repo = INSTALL_DIR.parent
    gamelib = repo / "work" / "botwrecomp-recomp" / "gamelib-build"
    for name in ("botwgame.so", "botwgame.so.id"):
        f = gamelib / name
        if f.is_file():
            pairs.append((f, f"extracted/{name}"))

    # Check if phone already holds full ROMFS pair in this sandbox
    root = app_shell_root(cfg.bundle)
    sizes = hdc.remote_sizes(cfg, [f"{root}/game-botw/romfs.bin", f"{root}/game-botw/runtime-index.bin",
                                  f"{root}/extracted/romfs.bin"])
    has_romfs = (sizes.get(f"{root}/game-botw/romfs.bin", 0) > (10 << 30)
                 and sizes.get(f"{root}/game-botw/runtime-index.bin", 0) > (1 << 20)) \
        or sizes.get(f"{root}/extracted/romfs.bin", 0) > (10 << 30)
    if has_romfs:
        log and log("手机当前沙箱已有完整 ROMFS 镜像与索引，跳过 15 GB 大文件传输，只同步代码库与链接。")
        with tempfile.NamedTemporaryFile("w", suffix=".link", delete=False, encoding="utf-8") as tf:
            tf.write("game-botw/romfs.bin")
            link_tmp = Path(tf.name)
        pairs.append((link_tmp, "extracted/romfs.link"))
    else:
        if romfs_packed_dir:
            cfg.romfs_dir = str(romfs_packed_dir)
            cfg.save()
        romfs_bin, index_bin = find_local_romfs_packed(cfg, src_dir)
        if not romfs_bin or not index_bin:
            raise DeployError(
                "手机端还没有游戏 ROMFS 镜像，且本机未找到打包好的 romfs.bin + runtime-index.bin。\n"
                "请点击「选择 ROMFS 包目录」指定包含这两个文件的 romfs-packed 目录（通常来自已解包/旧后端准备目录）。")
        pairs.append((index_bin, "game-botw/runtime-index.bin"))
        pairs.append((romfs_bin, "game-botw/romfs.bin"))
        with tempfile.NamedTemporaryFile("w", suffix=".link", delete=False, encoding="utf-8") as tf:
            tf.write("game-botw/romfs.bin")
            link_tmp = Path(tf.name)
        pairs.append((link_tmp, "extracted/romfs.link"))
        log and log("手机端缺少 ROMFS，本次将推送完整镜像（约 15 GB，视 USB 速度需数分钟，可随时取消）。")

    try:
        push_many(cfg, pairs, progress=progress, log=log, cancel=cancel)
    finally:
        for p, rel in pairs:
            if rel.endswith("romfs.link") and str(p).startswith(tempfile.gettempdir()):
                Path(p).unlink(missing_ok=True)
    log and log("游戏本体推送完成。")


def find_local_dlc(entry, src_dir: Path | None) -> Path | None:
    for base in filter(None, [src_dir, Path(entry.primary_archive()).parent if entry.primary_archive() else None]):
        for rel in ("dlc/aoc.bin", "dlc/aoc/aoc.bin", "aoc.bin"):
            p = base / rel
            if p.is_file() and p.stat().st_size > (100 << 20):
                return p
    return None


def push_dlc(cfg: InstallerConfig, entry, local_dlc: str | Path | None = None,
             progress=None, log=None, cancel: threading.Event | None = None) -> None:
    if not entry:
        raise DeployError("未选择游戏")
    ok, dev = hdc.detect_device(cfg)
    if not ok:
        raise DeployError(dev)
    src_dir = entry.primary_dir()
    dlc = Path(local_dlc) if local_dlc else find_local_dlc(entry, src_dir)
    if dlc is None or not Path(dlc).is_file():
        raise DeployError("未在已解压目录的 dlc/aoc.bin 找到 DLC 镜像，请手动选择 aoc.bin 文件。")
    dlc = Path(dlc)
    log and log(f"DLC 来源：{dlc}（{dlc.stat().st_size / (1 << 30):.2f} GB）→ files/dlc/aoc.bin（不触碰 files/save/）")
    push_many(cfg, [(dlc, "dlc/aoc.bin")], progress=progress, log=log, cancel=cancel)
    log and log("DLC 推送完成。")


def launch_game(cfg: InstallerConfig, bundle: str) -> tuple[bool, str]:
    out = hdc.shell(f"aa force-stop {bundle}; aa start -b {bundle} -a EntryAbility", cfg, timeout=20)
    ok = "success" in out.lower() or "start ability" in out.lower()
    return ok, out
