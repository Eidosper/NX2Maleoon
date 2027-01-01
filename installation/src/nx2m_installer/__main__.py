"""CLI entry: python -m nx2m_installer [--config path] [--selftest]"""
from __future__ import annotations

import argparse

from . import __version__
from .config import DEFAULT_CONFIG
from .gui import launch


def main() -> int:
    ap = argparse.ArgumentParser(description="NX2Maleoon Release 安装器（筹备版 GUI）")
    ap.add_argument("--config", default=str(DEFAULT_CONFIG), help="本地配置文件路径")
    ap.add_argument("--selftest", action="store_true", help="构建窗口后立即退出（用于验证可启动）")
    ap.add_argument("--version", action="version", version=f"nx2m_installer {__version__}")
    args = ap.parse_args()
    return launch(args.config, selftest=args.selftest)


if __name__ == "__main__":
    raise SystemExit(main())
