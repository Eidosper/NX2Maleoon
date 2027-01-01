"""Supported game registry (mirrors temp/nx2h/backends + buildids.py).

One entry per adapted (game, version). The release installer uses this list to decide
which games a selected folder/source belongs to, and what install steps each game needs.
"""
from __future__ import annotations

from dataclasses import dataclass, field


@dataclass(frozen=True)
class GameSpec:
    title_id: str
    slug: str
    name: str
    backend: str
    update: str                       # nx2h version tag, e.g. "v1114112"
    display_version: str = ""         # human-readable, e.g. "1.9.0"
    build_ids: tuple[str, ...] = ()   # NSO0 0x40 build id of exefs/main
    data_dir: str = ""                # device path relative to app sandbox files/
    dlc_file: str = ""                # device path relative to app sandbox files/
    bundle_suffix: str = ""           # default bundle suffix, e.g. "botw"
    status: str = "已验证"             # 已验证 / 优化中 / 适配中
    containers: tuple[str, ...] = ("nsp", "nsz", "dir")
    note: str = ""
    tags: tuple[str, ...] = field(default_factory=tuple)

    @property
    def default_bundle(self) -> str:
        return f"nx2m.000000.{self.bundle_suffix}" if self.bundle_suffix else "nx2m.000000.botw"


SUPPORTED_GAMES: tuple[GameSpec, ...] = (
    GameSpec(
        title_id="01007EF00011E000", slug="botw", name="塞尔达传说 旷野之息",
        backend="botwrecomp", update="v1114112", display_version="1.9.0",
        build_ids=("cd57b23fa4bbad65803d9788c01821ee",),
        data_dir="game-botw", dlc_file="dlc/aoc.bin",
        bundle_suffix="botw", status="已验证",
        containers=("nsp", "nsz", "dir"),
        note="当前主线已验证；本体约 15.1 GB，DLC(aoc.bin) 约 1.39 GB",
        tags=("romfs.bin", "aoc.bin", "01007EF00011E000"),
    ),
    GameSpec(
        title_id="0100F2C0115B6000", slug="totk", name="塞尔达传说 王国之泪",
        backend="totkrecomp", update="v720896", display_version="1.4.3",
        build_ids=("277178b7dba1b6d4949a84778d4abc58",),
        data_dir="", dlc_file="",
        bundle_suffix="totk", status="优化中",
        containers=("nsp", "nsz", "xci", "xcz", "dir"),
        note="适配中/优化中；设备数据目录与 DLC 路径待定",
        tags=("0100F2C0115B6000",),
    ),
    GameSpec(
        title_id="0100F43008C44000", slug="za", name="宝可梦传说 Z-A",
        backend="za_202", update="v393216", display_version="2.0.2",
        bundle_suffix="za", status="适配中",
        containers=("nup",),
        note="Switch 2 NUP 容器，需 prod.keys",
        tags=("0100F43008C44000",),
    ),
    GameSpec(
        title_id="0400486024DEC000", slug="oot", name="塞尔达传说 时之笛",
        backend="oot_v131072", update="v131072", display_version="",
        bundle_suffix="oot", status="适配中",
        containers=("nup",),
        note="Switch 2 NUP 容器，需 prod.keys",
        tags=("0400486024DEC000",),
    ),
)

BY_TITLE = {g.title_id: g for g in SUPPORTED_GAMES}
BY_BUILD_ID = {bid: g for g in SUPPORTED_GAMES for bid in g.build_ids}
BY_SLUG = {g.slug: g for g in SUPPORTED_GAMES}


def base_of(title: str) -> str:
    """Base game title id: update is base+0x800, DLC is base+0x1000+n."""
    try:
        t = int(title, 16)
    except ValueError:
        return title
    return f"{(t - 0x1000 if t & 0xFFF not in (0, 0x800) else t) & ~0xFFF:016X}"


def role_of(title: str) -> str:
    try:
        low = int(title, 16) & 0xFFF
    except ValueError:
        return "unknown"
    return "base" if low == 0 else "update" if low == 0x800 else "dlc"


def match_title(title: str) -> GameSpec | None:
    return BY_TITLE.get(title.upper()) or BY_TITLE.get(base_of(title).upper())
