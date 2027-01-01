"""External shell entry point (exe / macOS .app can call this directly).

Usage:
    python installation/src/run_gui.py
    PyInstaller --onefile --windowed installation/src/run_gui.py
"""
from pathlib import Path
import sys

SRC = Path(__file__).resolve().parent
if str(SRC) not in sys.path:
    sys.path.insert(0, str(SRC))

from nx2m_installer import launch  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(launch())
