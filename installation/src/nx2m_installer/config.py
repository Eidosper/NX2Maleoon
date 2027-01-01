"""Local configuration for the release installer (gitignored directory)."""
from __future__ import annotations

import json
import secrets
from dataclasses import dataclass, asdict, field
from pathlib import Path

INSTALL_DIR = Path(__file__).resolve().parents[2]   # installation/
DEFAULT_CONFIG = INSTALL_DIR / "config.json"
DEFAULT_BUNDLE = "nx2m.000000.botw"
DEFAULT_HDC_PORT = 8710


def randomize_bundle(bundle: str = DEFAULT_BUNDLE) -> str:
    """Replace only the middle 6-digit segment: nx2m.000000.botw -> nx2m.482913.botw."""
    tag = f"{secrets.randbelow(1_000_000):06d}"
    parts = bundle.strip().split(".")
    if len(parts) == 3:
        parts[1] = tag
        return ".".join(parts)
    if len(parts) >= 2:
        return ".".join(parts[:-1]) + f".{tag}." + parts[-1]
    return f"{bundle}.{tag}"


@dataclass
class InstallerConfig:
    bundle: str = DEFAULT_BUNDLE
    device: str = ""
    hdc_port: int = DEFAULT_HDC_PORT
    hdc_path: str = ""
    game_kind: str = "folder"          # legacy, kept for compatibility
    game_path: str = ""                # legacy, kept for compatibility
    source_dir: str = ""               # legacy: chosen folder
    library_dir: str = ""              # folder used to import games into the library
    keys_dir: str = ""                 # optional prod.keys folder (for container icons)
    selected_games: list = field(default_factory=list)   # legacy: slugs
    bundles: dict = field(default_factory=dict)          # slug -> bundle name
    active_slug: str = ""              # last opened game in the library
    prod_keys: str = ""
    hap_path: str = ""                 # user-picked source HAP (default: installation/hap/*.hap)
    romfs_dir: str = ""                # folder holding romfs.bin + runtime-index.bin
    manual_sign: dict = field(default_factory=dict)   # bundle -> non-secret material summary
    dev_log_visible: bool = False      # player mode hides raw log by default
    deveco_root: str = ""              # local HAP build: DevEco Studio root (tools/hvigor, sdk)
    build_and_push: bool = True        # local build: push built HAP automatically after build

    @classmethod
    def load(cls, path: Path | str = DEFAULT_CONFIG) -> "InstallerConfig":
        p = Path(path)
        if not p.is_file():
            return cls()
        try:
            raw = json.loads(p.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return cls()
        return cls(**{k: v for k, v in raw.items() if k in cls.__dataclass_fields__})

    def save(self, path: Path | str = DEFAULT_CONFIG) -> None:
        p = Path(path)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps(asdict(self), ensure_ascii=False, indent=2), encoding="utf-8")
