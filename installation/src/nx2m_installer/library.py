"""Persistent game library: open a folder -> auto-scan -> auto-import -> auto icon extraction.

Stored in installation/library.json (gitignored with the whole installation/ directory).
Icons are extracted locally from the player's game files (NUP meta, XCI/NSP control NCA
with prod.keys, or icon files in extracted folders) and cached under installation/icons/.
"""
from __future__ import annotations

import hashlib
import json
import re
import time
from dataclasses import dataclass, field, asdict
from pathlib import Path

from . import artwork
from .config import INSTALL_DIR
from .games import BY_SLUG, GameSpec
from .scan import ScanResult, scan_source

LIBRARY_FILE = INSTALL_DIR / "library.json"
UNSUPPORTED_STATUS = "暂不支持"


@dataclass
class LibraryEntry:
    slug: str
    title_id: str
    name: str
    status: str = ""
    backend: str = ""
    sources: list[dict] = field(default_factory=list)
    icon: str = ""                 # cached path of icon extracted from game files
    added_at: str = ""
    bundle: str = ""

    @property
    def spec(self) -> GameSpec | None:
        return BY_SLUG.get(self.slug)

    @property
    def supported(self) -> bool:
        """True when the game is in the curated support list (has a GameSpec)."""
        return self.spec is not None

    @property
    def default_bundle(self) -> str:
        if self.bundle:
            return self.bundle
        if self.spec:
            return self.spec.default_bundle
        tail = re.sub(r"[^a-z0-9]", "", (self.title_id or self.slug).lower())[-4:] or "game"
        return f"nx2m.000000.u{tail}"

    @property
    def summary(self) -> str:
        kinds = sorted({s.get("label", "") for s in self.sources})
        return " · ".join(k for k in kinds if k)

    @property
    def version_text(self) -> str:
        for s in self.sources:
            v = (s.get("version") or "").strip().lstrip("v")
            if v:
                return f"v{v}"
        return ""

    @property
    def has_archive_only(self) -> bool:
        return bool(self.sources) and not any(s.get("kind") == "dir" for s in self.sources)

    def primary_dir(self) -> Path | None:
        for s in self.sources:
            if s.get("kind") == "dir":
                p = Path(s.get("path", ""))
                if p.is_dir():
                    return p
        return None

    def primary_archive(self) -> Path | None:
        for s in self.sources:
            p = Path(s.get("path", ""))
            if p.is_file():
                return p
        return None


class Library:
    def __init__(self, path: Path | str = LIBRARY_FILE):
        self.path = Path(path)
        self.entries: dict[str, LibraryEntry] = {}
        self.load()

    def load(self) -> None:
        try:
            raw = json.loads(self.path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return
        for row in raw.get("entries", []):
            try:
                e = LibraryEntry(**{k: v for k, v in row.items() if k in LibraryEntry.__dataclass_fields__})
                self.entries[e.slug] = e
            except TypeError:
                continue

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(
            json.dumps({"version": 1, "entries": [asdict(e) for e in self.entries.values()]},
                       ensure_ascii=False, indent=2),
            encoding="utf-8",
        )

    def sync_cached_icons(self) -> None:
        """Adopt already-cached local icons for entries that do not have a valid icon file."""
        for e in self.entries.values():
            if not (e.icon and Path(e.icon).is_file()):
                cached = artwork.cached_icon_path(e.title_id or e.slug)
                if cached:
                    e.icon = str(cached)

    def queue_icon_extraction(self, keys_file: str | Path | None = None, on_icon=None,
                              log=None, entries: list[LibraryEntry] | None = None,
                              extra_dirs: list | None = None) -> int:
        """Queue background icon extraction for entries still lacking a local icon."""
        count = 0
        for e in (entries if entries is not None else list(self.entries.values())):
            has_icon = bool(e.icon and Path(e.icon).is_file())
            if has_icon:
                continue
            if artwork.request_icon(e, keys_file=keys_file, on_done=on_icon, log=log,
                                    extra_dirs=extra_dirs):
                count += 1
        return count

    def add_folder(self, folder: str | Path, keys_file: str | Path = "",
                   online: bool = False, on_icon=None, log=None,
                   extra_dirs: list | None = None) -> tuple[list[LibraryEntry], dict]:
        """Auto-scan a folder and merge every found game (supported or not) into the library."""
        return self.merge_result(scan_source(folder), keys_file=keys_file,
                                 on_icon=on_icon, log=log, extra_dirs=extra_dirs)

    @staticmethod
    def _unsupported_slug(key_kind: str, key: str) -> str:
        if key_kind == "tid":
            return f"u_{key.lower()}"
        return "u_" + hashlib.sha1(key.lower().encode("utf-8")).hexdigest()[:10]

    @staticmethod
    def _unsupported_bundle(slug: str, title_id: str) -> str:
        tail = re.sub(r"[^a-z0-9]", "", (title_id or slug).lower())[-4:] or "game"
        if not title_id:
            tail = hashlib.sha1(slug.encode("utf-8")).hexdigest()[:4]
        return f"nx2m.000000.u{tail}"

    def merge_result(self, res: ScanResult, keys_file: str | Path = "",
                     online: bool = False, on_icon=None, log=None,
                     extra_dirs: list | None = None) -> tuple[list[LibraryEntry], dict]:
        """Merge a ScanResult into library.json.

        Supported games are grouped by their GameSpec slug; anything else is still
        auto-imported as a library entry with status「暂不支持」, grouped by its base
        title ID (or by the source path when no title ID can be read).
        """
        now = time.strftime("%Y-%m-%d %H:%M")
        touched: list[LibraryEntry] = []
        supported_groups: dict[str, list] = {}
        unsupported_groups: dict[tuple[str, str], list] = {}
        for it in res.items:
            if it.game:
                supported_groups.setdefault(it.game.slug, []).append(it)
            else:
                if it.base_title:
                    key = ("tid", it.base_title.upper())
                else:
                    key = ("src", str(it.path).lower())
                unsupported_groups.setdefault(key, []).append(it)

        def merge_sources(entry: LibraryEntry, items: list) -> int:
            seen = {s["path"] for s in entry.sources}
            added = 0
            for it in items:
                key = str(it.path)
                if key in seen:
                    continue
                seen.add(key)
                entry.sources.append({
                    "kind": it.kind, "label": it.label, "path": key,
                    "version": it.version, "note": it.note,
                })
                added += 1
            return added

        new_count = 0
        unsupported_new = 0

        for slug, items in supported_groups.items():
            g = items[0].game
            entry = self.entries.get(slug)
            if entry is None:
                entry = LibraryEntry(slug=slug, title_id=g.title_id, name=g.name,
                                     status=g.status, backend=g.backend,
                                     added_at=now, bundle=g.default_bundle)
                self.entries[slug] = entry
                new_count += 1
            merge_sources(entry, items)
            touched.append(entry)

        for (key_kind, key), items in unsupported_groups.items():
            title_id = key.upper() if key_kind == "tid" else ""
            slug = self._unsupported_slug(key_kind, key)
            while slug in self.entries and self.entries[slug].spec is not None:
                slug += "_u"
            entry = self.entries.get(slug)
            if entry is None:
                name = next((it.name for it in items if it.name), "") or items[0].path.stem
                entry = LibraryEntry(
                    slug=slug, title_id=title_id, name=name,
                    status=UNSUPPORTED_STATUS, backend="",
                    added_at=now,
                    bundle=self._unsupported_bundle(slug, title_id))
                self.entries[slug] = entry
                new_count += 1
                unsupported_new += 1
            else:
                if not entry.title_id and title_id:
                    entry.title_id = title_id
                if not entry.name and items[0].name:
                    entry.name = items[0].name
                if entry.status != UNSUPPORTED_STATUS and entry.spec is None:
                    entry.status = UNSUPPORTED_STATUS
            merge_sources(entry, items)
            touched.append(entry)

        self.sync_cached_icons()
        self.save()
        kp = keys_file if keys_file and Path(keys_file).is_file() else None
        self.queue_icon_extraction(keys_file=kp, on_icon=on_icon, log=log,
                                   entries=touched, extra_dirs=extra_dirs)
        stats = {
            "root": str(res.root), "source_kind": res.source_kind,
            "items": len(res.items), "matched": len(touched),
            "new": new_count, "unmatched": len(res.unmatched), "notes": res.notes,
            "unsupported": len(unsupported_groups), "unsupported_new": unsupported_new,
        }
        return touched, stats

    def remove(self, slug: str) -> None:
        self.entries.pop(slug, None)
        self.save()

    def ordered(self) -> list[LibraryEntry]:
        rank = {"已验证": 0, "优化中": 1, "适配中": 2, UNSUPPORTED_STATUS: 9}
        return sorted(self.entries.values(),
                      key=lambda e: (rank.get(e.status, 9), e.name))
