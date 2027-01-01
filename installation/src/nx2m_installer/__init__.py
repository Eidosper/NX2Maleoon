"""NX2Maleoon release installer (cross-platform, Python stdlib only).

Designed to be embedded by an external release shell (exe / macOS .app):
    from nx2m_installer import launch
    launch()                       # open the Tk GUI
    launch(config_path="...")      # open with a specific config file
"""

__version__ = "0.1.0"


def launch(config_path=None, selftest: bool = False) -> int:
    """Open the GUI; deferred import keeps package import lightweight."""
    from .config import DEFAULT_CONFIG
    from .gui import launch as _launch
    return _launch(config_path=config_path or DEFAULT_CONFIG, selftest=selftest)
