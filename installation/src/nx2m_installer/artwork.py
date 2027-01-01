"""Automatic game icon extraction from the player's own game files (local only, no network).

Priority per game:
1. NUP package meta block (TLV type 3 icon, else localized TLV 10) - unencrypted.
2. XCI / NSP container control NCA's icon_<language>.dat via vendor/switchfs,
   preferring Simplified Chinese -> Traditional Chinese -> Japanese -> English.
   Requires prod.keys (located via recursive directory search).
3. Extracted game directory or its parent folder's icon_*.dat / icon.png / icon.jpg files.

Extracted images are cached under installation/icons/<TITLEID>.<ext> and paths stored on
LibraryEntry.icon. A small background queue extracts icons without blocking the UI.
"""
from __future__ import annotations

import os
import queue
import struct
import threading
from io import BytesIO
from pathlib import Path

from .config import INSTALL_DIR
from .games import base_of

ICONS_DIR = INSTALL_DIR / "icons"
TMP_DIR = INSTALL_DIR / "work" / "tmp"

# NUP meta records (same layout read by NX2Harmony icon.py)
PKG = struct.Struct("<QIIIIBBHIQI20x")
TLV = struct.Struct("<HHI")
T_ICON, T_NAME, T_LNAMES, T_LICONS = 3, 5, 9, 10
LANGS = ("zh-hans", "zh-cn", "zh", "zh-hant", "zh-tw", "en-us", "en")


def _localized(payload: bytes) -> dict[str, bytes]:
    out, p = {}, 0
    while p < len(payload):
        ln = payload[p]
        tag = payload[p + 1:p + 1 + ln].decode("utf-8", "replace").lower()
        p += 1 + ln
        if p + 4 > len(payload):
            break
        n = struct.unpack_from("<I", payload, p)[0]
        p += 4
        out.setdefault(tag, payload[p:p + n])
        p += n
    return out


def nup_icon(path: Path, title_id: str) -> bytes:
    """Icon from a NUP container's meta records (no prod.keys needed)."""
    target_base = base_of(title_id.upper())
    metas = []
    with open(path, "rb") as f:
        head = f.read(0xB0)
        if head[:4] != b"NUP\x01":
            return b""
        count = struct.unpack_from("<I", head, 0x84)[0]
        for i in range(min(count, 64)):
            f.seek(0xB0 + PKG.size * i)
            rec = f.read(PKG.size)
            if len(rec) < PKG.size:
                break
            tid, _r, _e, _f, version, kind, _fl, _a, _b, moff, msize = PKG.unpack(rec)
            if kind > 1 or not msize or msize > (16 << 20):
                continue
            if tid and base_of(f"{tid:016X}") != target_base:
                continue
            f.seek(moff)
            b, p, meta = f.read(msize), 0, {}
            while p + TLV.size <= len(b):
                t, _, n = TLV.unpack_from(b, p)
                p += TLV.size
                meta.setdefault(t, b[p:p + n])
                p += n
            if 0 in meta and meta[0][:4] == b"META":
                meta = {t + 1: v for t, v in meta.items()}
            metas.append((kind, version, meta))
    merged: dict[int, bytes] = {}
    for _, _, meta in sorted(metas, key=lambda m: (m[0], m[1])):
        merged.update(meta)
    if merged.get(T_ICON):
        return merged[T_ICON]
    icons = _localized(merged.get(T_LICONS, b""))
    return next((icons[l] for l in LANGS if l in icons), next(iter(icons.values()), b""))


def control_icon(game: Path, keys_file: Path, title: str) -> bytes:
    """Icon from a card image / NSP's control NCA (in-process vendor/switchfs)."""
    from .vendor.switchfs import extract_app_icon as e
    from .vendor.switchfs.extract_shared_fonts import load_keys

    preferred = ["SimplifiedChinese", "TraditionalChinese", "Japanese", "AmericanEnglish"]
    langs = preferred + [l for l in e.LANGUAGES if l not in preferred]
    if e.LANGUAGES != langs:
        e.LANGUAGES = langs
    TMP_DIR.mkdir(parents=True, exist_ok=True)
    keys = load_keys(Path(keys_file))
    data, _label = e.read_control_data(
        Path(game), keys, title.lower(), temp_dir=str(TMP_DIR))
    return data


def _is_image_bytes(data: bytes) -> bool:
    if len(data) < 1024:
        return False
    if not (data[:2] == b"\xff\xd8" or data[:8] == b"\x89PNG\r\n\x1a\n"):
        return False
    try:
        from PIL import Image
        im = Image.open(BytesIO(data))
        im.load()
        return min(im.size) >= 32
    except Exception:
        return False


_ICON_EXTS = (".dat", ".jpg", ".jpeg", ".png")
_ICON_SKIP_DIRS = {
    "romfs", "exefs", "save", "saves", "save-backup", "cache", "logs", "log",
    "profile", "licenses", "shader-cache", "screenshots", "node_modules", ".git",
}


def _iter_icon_files(base: Path, max_depth: int, budget: list):
    """Yield control-RomFS-style icon files under base (bounded depth / entry budget).

    Only accepts `icon_<lang>.dat|jpg|png` (the control NCA's RomFS root naming) or
    `icon*` inside a `control` directory — never a runtime's custom `icon.png`.
    """
    stack = [(base, 0)]
    while stack:
        d, lvl = stack.pop()
        try:
            with os.scandir(d) as it:
                entries = list(it)
        except OSError:
            continue
        budget[0] -= len(entries)
        for e in entries:
            if budget[0] <= 0:
                return
            nl = e.name.lower()
            if nl.startswith("."):
                continue
            try:
                if e.is_file(follow_symlinks=False):
                    if Path(nl).suffix not in _ICON_EXTS:
                        continue
                    in_control = Path(e.path).parent.name.lower() == "control"
                    if nl.startswith("icon_") or (in_control and nl.startswith("icon")):
                        yield Path(e.path), lvl
                elif e.is_dir(follow_symlinks=False) and lvl < max_depth and nl not in _ICON_SKIP_DIRS:
                    stack.append((Path(e.path), lvl + 1))
            except OSError:
                continue


def _icon_from_dir(folder: Path) -> bytes:
    """Icon carried by an extracted folder (same files as a control NCA's RomFS root).

    Looks for control-data icon files (`icon_<lang>.dat` / `icon_*.png|jpg`, or
    `icon*` inside a `control` directory) in the extracted folder, its `control`
    subdirectory, and nearby parent directories. A runtime's own `icon.png` is NOT
    treated as the game's official icon.
    """
    roots: list[tuple[Path, int, int]] = []   # (dir, depth, distance-from-folder)
    bases = [folder, folder / "control", folder.parent, folder.parent / "control",
             folder.parent.parent, folder.parent.parent / "control"]
    for i, base in enumerate(bases):
        if base.is_dir():
            depth = 2 if i < 2 else 1
            roots.append((base, depth, i))
    cands: list[tuple[int, int, int, Path]] = []
    budget = [8000]
    seen: set[str] = set()
    for base, depth, dist in roots:
        for p, lvl in _iter_icon_files(base, depth, budget):
            key = str(p).lower()
            if key in seen:
                continue
            seen.add(key)
            nl = p.name.lower()
            pref = 0 if ("chinese" in nl or "zh" in nl or "sc" in nl) else 1
            cands.append((pref, dist + lvl, 0 if p.suffix.lower() != ".dat" else 1, p))
    cands.sort(key=lambda t: (t[0], t[1], t[2], str(t[3]).lower()))
    for _, _, _, p in cands[:12]:
        try:
            data = p.read_bytes()
        except OSError:
            continue
        if _is_image_bytes(data):
            return data
    return b""


def _container_title(path: Path) -> str:
    """Base title ID of a container, cheaply (filename tag first, then header parse)."""
    from .scan import TAG_TITLE, identify_container
    tags = TAG_TITLE.findall(path.name)
    if tags:
        return base_of(tags[0].upper())
    try:
        return identify_container(path).base_title or ""
    except Exception:
        return ""


def find_title_container(roots: list[Path], title_id: str, max_depth: int = 2) -> Path | None:
    """Find a local game container (XCI/NSP/NSZ/XCZ/NUP) carrying title_id near the given roots.

    Used for extracted folders that have no icon files of their own: the same control-data
    extraction used for containers can then read the icon from the matching archive.
    """
    from .scan import EXTS, MIN_SIZE, SKIP
    target = base_of(title_id.upper())
    tried = 0
    rank = {".xci": 0, ".nsp": 1, ".xcz": 2, ".nsz": 3, ".nup": 4}
    hits: list[tuple[int, Path]] = []
    budget = [60000]
    for root in roots:
        if not root or not root.is_dir():
            continue
        stack = [(root, 0)]
        while stack and budget[0] > 0:
            d, lvl = stack.pop()
            try:
                with os.scandir(d) as it:
                    entries = list(it)
            except OSError:
                continue
            budget[0] -= len(entries)
            for e in entries:
                nl = e.name.lower()
                if nl.startswith(".") or nl in SKIP:
                    continue
                try:
                    if e.is_dir(follow_symlinks=False):
                        if lvl < max_depth:
                            stack.append((Path(e.path), lvl + 1))
                        continue
                    p = Path(e.path)
                    ext = p.suffix.lower()
                    if ext not in EXTS:
                        continue
                    if e.stat().st_size < MIN_SIZE:
                        continue
                except OSError:
                    continue
                tried += 1
                if tried > 4000:
                    return hits[0][1] if hits else None
                try:
                    if _container_title(p) == target:
                        hits.append((rank.get(ext, 9), p))
                        if rank.get(ext, 9) == 0:
                            return p
                except Exception:
                    continue
    hits.sort(key=lambda t: (t[0], str(t[1]).lower()))
    return hits[0][1] if hits else None


def _cached_file(title_id: str) -> Path | None:
    ICONS_DIR.mkdir(parents=True, exist_ok=True)
    for ext in (".jpg", ".png"):
        p = ICONS_DIR / f"{title_id.upper()}{ext}"
        if p.is_file() and p.stat().st_size > 0:
            return p
    return None


def cached_icon_path(title_id: str) -> Path | None:
    return _cached_file(title_id)


def _write_icon(title_id: str, data: bytes) -> Path | None:
    if not _is_image_bytes(data):
        return None
    ext = ".jpg" if data[:2] == b"\xff\xd8" else ".png"
    ICONS_DIR.mkdir(parents=True, exist_ok=True)
    out = ICONS_DIR / f"{title_id.upper()}{ext}"
    tmp = out.with_suffix(out.suffix + ".tmp")
    tmp.write_bytes(data)
    tmp.replace(out)
    for other in (".png", ".jpg"):
        if other != ext:
            stale = ICONS_DIR / f"{title_id.upper()}{other}"
            if stale.is_file():
                try:
                    stale.unlink()
                except OSError:
                    pass
    return out


def _entry_key(entry) -> str:
    raw = (getattr(entry, "title_id", "") or getattr(entry, "slug", "") or "unknown").strip()
    return "".join(ch if (ch.isalnum() or ch in "-_.") else "_" for ch in raw) or "unknown"


def extract_entry_icon(entry, keys_file: str | Path | None = None,
                       force: bool = False, log=None,
                       extra_dirs: list | None = None) -> Path | None:
    """Extract and cache one LibraryEntry's icon from its own sources."""
    say = log or (lambda _m: None)
    existing = Path(entry.icon) if entry.icon else None
    if existing and existing.is_file() and not force:
        return existing
    cache_key = _entry_key(entry)
    cached = _cached_file(cache_key)
    if cached and not force:
        entry.icon = str(cached)
        return cached

    sources = entry.sources or []
    # 1. NUP (no keys required)
    if entry.title_id:
        for s in sources:
            kind, path = s.get("kind"), Path(s.get("path", ""))
            if kind == "nup" and path.is_file():
                try:
                    data = nup_icon(path, entry.title_id)
                    out = _write_icon(cache_key, data)
                    if out:
                        entry.icon = str(out)
                        say(f"已从 NUP 元数据提取 {entry.name} 图标")
                        return out
                except Exception as e:
                    say(f"读取 NUP 图标失败（{path.name}）：{type(e).__name__}")

    # 2. XCI / NSP / XCZ containers via prod.keys
    keys_p = Path(keys_file) if keys_file else None
    if keys_p and keys_p.is_file() and entry.title_id:
        tids = [entry.title_id.upper()]
        try:
            upd = f"{(int(entry.title_id, 16) + 0x800) & 0xFFFFFFFFFFFFFFFF:016X}"
            if upd not in tids:
                tids.append(upd)
        except ValueError:
            pass
        rank = {"xci": 0, "nsp": 1, "xcz": 2, "nsz": 3}
        conts = sorted(
            [s for s in sources if s.get("kind") in rank and Path(s.get("path", "")).is_file()],
            key=lambda s: rank.get(s.get("kind"), 9))
        for s in conts:
            path = Path(s["path"])
            for tid in tids:
                try:
                    data = control_icon(path, keys_p, tid)
                    out = _write_icon(cache_key, data)
                    if out:
                        entry.icon = str(out)
                        say(f"已从 {s.get('label', '游戏包')} 控制数据提取 {entry.name} 官方图标")
                        return out
                except Exception as e:
                    say(f"从 {path.name} 读取封面未成功：{type(e).__name__}: {str(e)[:80]}")
                    break
    elif keys_p and not entry.title_id:
        pass
    elif any(s.get("kind") in ("xci", "nsp", "xcz", "nsz") for s in sources):
        say(f"{entry.name}：XCI/NSP 封面需要 prod.keys，选好 prod.keys 后自动补齐")

    # 3. Extracted directory: icon files from an extracted control RomFS / runtime assets
    dirs: list[Path] = []
    for s in sources:
        if s.get("kind") == "dir":
            d = Path(s.get("path", ""))
            if d.is_dir():
                dirs.append(d)
                data = _icon_from_dir(d)
                if data:
                    out = _write_icon(cache_key, data)
                    if out:
                        entry.icon = str(out)
                        say(f"已从已解压目录的图标文件（control 图标 / 本地 icon 文件）提取 {entry.name} 封面")
                        return out

    # 4. Extracted directory without its own control data: same control-NCA extraction as
    #    archives, using a matching local container found beside the folder or in known dirs.
    if dirs and entry.title_id:
        if keys_p and keys_p.is_file():
            roots: list[Path] = []
            seen_dirs: set[str] = set()

            def add_root(p: Path | str):
                if not p:
                    return
                q = Path(p)
                if q.is_dir():
                    k = str(q.resolve()).lower()
                    if k not in seen_dirs:
                        seen_dirs.add(k)
                        roots.append(q)

            for d in dirs:
                add_root(d.parent)
                add_root(d)
            for p in (extra_dirs or []):
                add_root(p)
            cont = find_title_container(roots, entry.title_id)
            if cont is not None:
                tids = [entry.title_id.upper()]
                try:
                    upd = f"{(int(entry.title_id, 16) + 0x800) & 0xFFFFFFFFFFFFFFFF:016X}"
                    if upd not in tids:
                        tids.append(upd)
                except ValueError:
                    pass
                for tid in tids:
                    try:
                        data = control_icon(cont, keys_p, tid)
                        out = _write_icon(cache_key, data)
                        if out:
                            entry.icon = str(out)
                            say(f"已从同游戏压缩包 {cont.name} 的控制数据提取 {entry.name} 官方图标")
                            return out
                    except Exception as e:
                        say(f"从 {cont.name} 读取封面未成功：{type(e).__name__}: {str(e)[:80]}")
                        break
            else:
                say(f"{entry.name}：已解压目录未找到 control 图标文件，也未在附近找到同游戏压缩包")
        else:
            say(f"{entry.name}：已解压目录未找到 control 图标文件；选好 prod.keys 后可尝试从同游戏压缩包提取")
    return None


# ---------------- Background extraction queue ----------------

_Q: "queue.Queue[tuple]" = queue.Queue()
_LOCK = threading.Lock()
_PENDING: set[str] = set()
_WORKER: threading.Thread | None = None


def _worker_loop() -> None:
    while True:
        item = _Q.get()
        entry, keys_file, on_done, force, log, extra_dirs = item
        tid = _entry_key(entry).upper()
        try:
            extract_entry_icon(entry, keys_file=keys_file, force=force, log=log,
                               extra_dirs=extra_dirs)
        except Exception:
            pass
        finally:
            with _LOCK:
                _PENDING.discard(tid)
        if on_done is not None:
            try:
                on_done(entry)
            except Exception:
                pass
        _Q.task_done()


def request_icon(entry, keys_file: str | Path | None = None, on_done=None,
                 force: bool = False, log=None, extra_dirs: list | None = None) -> bool:
    """Queue background icon extraction; on_done(entry) called from worker thread."""
    global _WORKER
    existing = Path(entry.icon) if entry.icon else None
    key = _entry_key(entry)
    if not force and (existing and existing.is_file()):
        return False
    if not force and _cached_file(key):
        entry.icon = str(_cached_file(key))
        return False
    tid = key.upper()
    with _LOCK:
        if tid in _PENDING:
            return False
        _PENDING.add(tid)
        if _WORKER is None or not _WORKER.is_alive():
            _WORKER = threading.Thread(target=_worker_loop, name="nx2m-icon-extract", daemon=True)
            _WORKER.start()
    _Q.put((entry, keys_file, on_done, force, log, extra_dirs))
    return True
