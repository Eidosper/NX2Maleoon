"""Identify the player's game source folder (pure stdlib, no keys required).

Reuses the header-only approach of temp/nx2h/scan.py + buildids.py:
- NSP/NSZ: PFS0 file names, rights ID from *.tik
- XCI/XCZ: 'HEAD' at 0x100 + [titleID][vN] filename tags
- NUP: 'NUP\\x01' + TOC\\x01 parts
- extracted folder: NSO0 header build id at 0x40 of exefs/main
"""
from __future__ import annotations

import os
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path

from .games import SUPPORTED_GAMES, GameSpec, base_of, match_title, role_of

EXTS = {".nsp", ".nsz", ".xci", ".xcz", ".nup"}
TAG_TITLE = re.compile(r"\[([0-9A-Fa-f]{16})\]")
TAG_VERSION = re.compile(r"\[v(\d+)\]")
SKIP = {
    "$recycle.bin", "system volume information", "windows", "program files",
    "program files (x86)", "programdata", "appdata", "node_modules", ".git",
    ".svn", "__pycache__", "nx2h-stage", ".nx2h-stage", "_internal", "site-packages",
}
MIN_SIZE = 1 << 20     # ignore tiny files with game extensions
MAX_DEPTH = 5
GENERIC_DIR_NAMES = {"extracted", "dump", "dumped", "romfs", "nsp", "xci", "nup", "game", "games", "switch"}
_NUP_PKG = struct.Struct("<QIIIIBBHIQI20x")
_NUP_TLV = struct.Struct("<HHI")
_NUP_T_LNAMES, _NUP_T_NAME = 9, 5
_NUP_LANGS = ("zh-hans", "zh-cn", "zh", "zh-hant", "zh-tw", "en-us", "en")
_TAG_BRACKETS = re.compile(r"\[[^\]]*\]|\([^)]*\)|（[^）]*）")


def clean_display_name(path: Path) -> str:
    """Human-friendly game name from a file/folder name (for unsupported games)."""
    p = path
    if p.is_dir():
        name = p.name
        if name.lower() in GENERIC_DIR_NAMES and p.parent.name:
            name = p.parent.name
    else:
        name = p.stem
    s = _TAG_BRACKETS.sub(" ", name)
    s = re.sub(r"[_]+", " ", s)
    s = re.sub(r"\s*-\s*$", "", s)
    s = re.sub(r"\s+", " ", s).strip(" .-–—·")
    return s or icon_safe_stem(path)


def icon_safe_stem(path: Path) -> str:
    return path.name if path.is_dir() else path.stem


def _nup_localized(payload: bytes) -> dict[str, bytes]:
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


def nup_display_name(path: Path, base_title: str) -> str:
    """Game name carried by a NUP meta block (localized TLV 9 first, else TLV 5)."""
    metas = []
    try:
        with open(path, "rb") as f:
            head = f.read(0xB0)
            if head[:4] != b"NUP\x01":
                return ""
            count = struct.unpack_from("<I", head, 0x84)[0]
            for i in range(min(count, 64)):
                f.seek(0xB0 + _NUP_PKG.size * i)
                rec = f.read(_NUP_PKG.size)
                if len(rec) < _NUP_PKG.size:
                    break
                tid, _r, _e, _f, version, kind, _fl, _a, _b, moff, msize = _NUP_PKG.unpack(rec)
                if kind > 1 or not msize or msize > (16 << 20):
                    continue
                if tid and base_title and base_of(f"{tid:016X}") != base_title:
                    continue
                f.seek(moff)
                b, p, meta = f.read(msize), 0, {}
                while p + _NUP_TLV.size <= len(b):
                    t, _, n = _NUP_TLV.unpack_from(b, p)
                    p += _NUP_TLV.size
                    meta.setdefault(t, b[p:p + n])
                    p += n
                if 0 in meta and meta[0][:4] == b"META":
                    meta = {t + 1: v for t, v in meta.items()}
                metas.append((kind, version, meta))
    except (OSError, struct.error):
        return ""
    merged: dict[int, bytes] = {}
    for _, _, meta in sorted(metas, key=lambda m: (m[0], m[1])):
        merged.update(meta)
    names = {k: v.decode("utf-8", "replace").strip() for k, v in _nup_localized(merged.get(_NUP_T_LNAMES, b"")).items()}
    name = next((names[l] for l in _NUP_LANGS if names.get(l)), "")
    return name or merged.get(_NUP_T_NAME, b"").decode("utf-8", "replace").strip()


@dataclass
class SourceItem:
    path: Path
    kind: str                                   # nsp/nsz/xci/xcz/nup/dir
    titles: list[tuple[str, str | None, str]] = field(default_factory=list)
    note: str = ""
    game: GameSpec | None = None
    name: str = ""                              # display name (used when game is unsupported)
    version: str = ""                           # Version.txt if extracted

    @property
    def base_title(self) -> str | None:
        return base_of(self.titles[0][0]) if self.titles else None

    @property
    def label(self) -> str:
        return {
            "dir": "已解压目录", "nsp": "NSP", "nsz": "NSZ",
            "xci": "XCI", "xcz": "XCZ", "nup": "NUP",
        }.get(self.kind, self.kind)


@dataclass
class ScanResult:
    root: Path
    source_kind: str = "empty"                  # empty / extracted / archive / mixed
    games: list[GameSpec] = field(default_factory=list)
    items: list[SourceItem] = field(default_factory=list)
    unmatched: list[SourceItem] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)


def main_build_id(exefs: Path) -> str:
    p = exefs / "main" if exefs.is_dir() else exefs
    try:
        with open(p, "rb") as f:
            head = f.read(0x60)
    except OSError:
        return ""
    if len(head) < 0x60 or head[:4] != b"NSO0":
        return ""
    return head[0x40:0x60].hex()[:32]


def looks_extracted(folder: Path) -> bool:
    return (folder / "exefs" / "main").is_file() and (folder / "romfs").is_dir()


def version_file(folder: Path) -> str:
    try:
        return (folder / "romfs" / "System" / "Version.txt").read_text(
            encoding="utf-8", errors="replace").strip() or ""
    except OSError:
        return ""


def _pfs0_names(f) -> list[str]:
    head = f.read(16)
    if head[:4] != b"PFS0":
        return []
    n, strsize = struct.unpack_from("<II", head, 4)
    if n > 4096 or strsize > 1 << 20:
        return []
    entries = f.read(0x18 * n)
    strings = f.read(strsize)
    out = []
    for i in range(n):
        off = struct.unpack_from("<I", entries, 0x18 * i + 0x10)[0]
        end = strings.find(b"\0", off)
        out.append(strings[off:end if end >= 0 else None].decode("utf-8", "replace"))
    return out


def _nup_parts(f) -> list[tuple[str, str | None, str]]:
    head = f.read(0x80 + 0x30)
    if head[:4] != b"NUP\x01" or head[0x80:0x84] != b"TOC\x01":
        return []
    parts = struct.unpack_from("<I", head, 0x84)[0]
    out = []
    for _ in range(min(parts, 64)):
        rec = f.read(0x40)
        if len(rec) < 0x40:
            break
        title, _root, _exefs, _romfs, version, kind, _flags = struct.unpack_from("<QIIIIBB", rec, 0)
        if title == 0 or kind == 4:
            continue
        out.append((f"{title:016X}", f"v{version}", {0: "base", 1: "update"}.get(kind, "dlc")))
    return out


def identify_extracted(folder: Path) -> SourceItem:
    item = SourceItem(folder, "dir")
    item.name = clean_display_name(folder)
    bid = main_build_id(folder / "exefs")
    item.version = version_file(folder)
    game = next((g for g in SUPPORTED_GAMES if bid in g.build_ids), None)
    if game:
        item.game = game
        item.titles = [(game.title_id, game.update, "base")]
        item.note = "已解包目录（构建 ID 匹配）"
    else:
        item.note = ("暂不支持：已解包目录，但 exefs/main 的构建 ID 不在支持表中"
                     + (f"（{bid[:16]}…）" if bid else "（读不出 NSO 头）"))
    return item


def identify_container(path: Path) -> SourceItem:
    kind = path.suffix.lower()[1:]
    item = SourceItem(path, kind)
    item.name = clean_display_name(path)
    tag_t = TAG_TITLE.findall(path.name)
    tag_v = TAG_VERSION.findall(path.name)
    try:
        with open(path, "rb") as f:
            if kind in ("nsp", "nsz"):
                names = _pfs0_names(f)
                if not names:
                    item.note = "不是有效的 PFS0（NSP/NSZ）文件"
                    return item
                tiks = sorted({n[:16].upper() for n in names
                               if n.endswith(".tik") and len(n) >= 36})
                for t in tiks or [x.upper() for x in tag_t[:1]]:
                    item.titles.append((t, f"v{tag_v[0]}" if tag_v else None, role_of(t)))
            elif kind in ("xci", "xcz"):
                f.seek(0x100)
                if f.read(4) != b"HEAD":
                    item.note = "不是有效的卡带镜像（XCI/XCZ）"
                    return item
                if tag_t:
                    t = tag_t[0].upper()
                    v = f"v{tag_v[0]}" if tag_v else None
                    item.titles.append((t, "v0", "base"))
                    if v and v != "v0":
                        item.titles.append((t[:13] + "800", v, "update"))
                else:
                    item.note = "文件名无 [titleID] 标签，XCI 内容需密钥才能识别"
            elif kind == "nup":
                item.titles = _nup_parts(f)
                if not item.titles:
                    item.note = "不是有效的 NUP 文件"
                else:
                    nm = nup_display_name(path, base_of(item.titles[0][0]))
                    if nm:
                        item.name = nm
    except OSError as e:
        item.note = f"读不了：{e}"
    if item.titles:
        item.game = match_title(item.titles[0][0])
    return item


def scan_source(root: Path | str) -> ScanResult:
    """Walk a chosen folder and match its contents against SUPPORTED_GAMES."""
    root = Path(root).expanduser()
    res = ScanResult(root=root)
    if not root.is_dir():
        res.notes.append("所选路径不是文件夹")
        return res

    seen: set[tuple] = set()
    found: list[SourceItem] = []

    def add(item: SourceItem):
        try:
            st = item.path.stat()
            key = (st.st_dev, st.st_ino) if st.st_ino else str(item.path).lower()
        except OSError:
            key = str(item.path).lower()
        if key not in seen:
            seen.add(key)
            found.append(item)

    def walk(d: Path, depth: int = 0):
        if depth > MAX_DEPTH:
            return
        try:
            with os.scandir(d) as it:
                entries = sorted(it, key=lambda e: e.name.lower())
        except OSError:
            return
        if looks_extracted(d):
            add(identify_extracted(d))
            return
        for e in entries:
            if e.name.startswith(".") or e.name.lower() in SKIP:
                continue
            p = Path(e.path)
            try:
                if e.is_dir(follow_symlinks=False):
                    walk(p, depth + 1)
                elif e.is_file(follow_symlinks=False) and p.suffix.lower() in EXTS:
                    try:
                        if e.stat().st_size < MIN_SIZE:
                            continue
                    except OSError:
                        continue
                    add(identify_container(p))
            except OSError:
                continue

    walk(root)
    res.items = found
    for item in found:
        if item.game:
            continue
        # fallback: match by filename title tags / folder name
        texts = [item.path.name] + [t for t, _, _ in item.titles]
        hit = None
        for g in SUPPORTED_GAMES:
            if any(g.title_id.lower() in s.lower() for s in texts):
                hit = g
                break
        if hit:
            item.game = hit
        else:
            if not item.name:
                item.name = clean_display_name(item.path)
            res.unmatched.append(item)

    for item in found:
        if item.game and item.game not in res.games:
            res.games.append(item.game)
    kinds = {it.kind for it in found}
    if kinds <= {"dir"} and kinds:
        res.source_kind = "extracted"
    elif kinds and "dir" not in kinds:
        res.source_kind = "archive"
    elif kinds:
        res.source_kind = "mixed"
    if not found:
        res.notes.append("未发现已解包游戏目录或 NSP/NSZ/XCI/XCZ/NUP 文件")
    if res.unmatched:
        res.notes.append(f"{len(res.unmatched)} 个来源属于暂不支持的游戏，仍会自动入库并标记「暂不支持」")
    return res
