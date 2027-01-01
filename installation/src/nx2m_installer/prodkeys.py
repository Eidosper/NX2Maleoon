"""prod.keys lookup: direct file or recursive search across directory & subdirectories.

Keys are referenced in place on disk (never copied into the repo, uploaded or printed).
"""
from __future__ import annotations

import os
from pathlib import Path

KEY_FILE_NAME = "prod.keys"
PRUNE_DIRS = {
    "$recycle.bin", "system volume information", "windows", "program files",
    "program files (x86)", "programdata", "recovery", "perflogs", "winsxs",
    "node_modules", ".git", ".svn", "__pycache__", "appdata", "site-packages",
}
MAX_SEARCH_DEPTH = 8


def find_prod_keys(start: str | Path, max_depth: int = MAX_SEARCH_DEPTH) -> list[Path]:
    """Return prod.keys files under `start`, shallowest first, sorted by path.

    If `start` is itself a file, returns it directly (user explicitly chose a file).
    """
    p = Path(start).expanduser()
    if p.is_file():
        return [p.resolve()]
    if not p.is_dir():
        return []
    root = p.resolve()
    found: list[tuple[int, str, Path]] = []
    for dirpath, dirnames, filenames in os.walk(root):
        try:
            rel_depth = len(Path(dirpath).relative_to(root).parts)
        except ValueError:
            continue
        dirnames[:] = sorted(
            d for d in dirnames
            if d.lower() not in PRUNE_DIRS and not d.startswith(".")
            and rel_depth < max_depth
        )
        for fn in filenames:
            if fn.lower() == KEY_FILE_NAME:
                full = (Path(dirpath) / fn).resolve()
                found.append((rel_depth + 1, str(full).lower(), full))
    found.sort(key=lambda t: (t[0], t[1]))
    return [t[2] for t in found]


def resolve_prod_keys(cfg) -> Path | None:
    """Best prod.keys file for config: explicit file -> keys_dir (recursive)."""
    explicit = getattr(cfg, "prod_keys", "") or ""
    if explicit and Path(explicit).is_file():
        return Path(explicit)
    kd = getattr(cfg, "keys_dir", "") or ""
    if kd:
        kp = Path(kd)
        if (kp / KEY_FILE_NAME).is_file():
            return (kp / KEY_FILE_NAME).resolve()
        hits = find_prod_keys(kp)
        if hits:
            return hits[0]
    return None


def remember_prod_keys(cfg, key_file: str | Path) -> Path:
    """Persist the chosen prod.keys path on cfg (both file path and parent dir)."""
    kp = Path(key_file).expanduser().resolve()
    cfg.prod_keys = str(kp)
    cfg.keys_dir = str(kp.parent)
    return kp
