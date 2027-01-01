"""HarmonyOS Sketch-based '沉浸光感' theme for the release installer (Tk + Canvas).

Tokens follow official Sketch libraries in installation/design:
- Button/Emphasized (Phone&Tablet Library): capsule radius = height/2 (20 on 40dp),
  solid brand blue fill, white text, pressed state darkens ~10%.
- Button/Normal (Sketch): black 5% fill (#F2F2F2 on white) + #0A59F7 text,
  hover/press darkened by 3%/5%.
- Service Widget card: #FFFFFF card, ~3% black hairline border, 12-28 radius,
  soft blue/violet radial glow background (#007DFF / #479FFE -> #0D80FF family).
"""
from __future__ import annotations

import ctypes
import math
import sys
import tkinter as tk
import tkinter.font as tkfont
from pathlib import Path

# ---------------- Official palette ----------------
BG = "#F3F6FC"              # mist page background
BG_ICE = "#F5FCFF"          # widget sketch ice tint
CARD = "#FFFFFF"            # card white (90-100%)
BORDER = "#E4EBF6"          # ~3% dark hairline, visible on mist
SHADOW = "#E8EFF9"
TEXT = "#182431"            # HarmonyOS primary text
MUTED = "#4E5969"           # secondary text
SUBTLE = "#8A94A6"          # caption / placeholder

ACCENT = "#007DFF"          # HarmonyOS brand blue
EMPH_BLUE = "#0A59F7"       # Phone&Tablet Sketch Emphasized fill
ACCENT_HOVER = "#006BE0"
ACCENT_PRESS = "#0059C7"
ACCENT_SOFT = "#E8F2FF"
ACCENT_SOFT_HOVER = "#D6E9FF"
ACCENT_SOFT_PRESS = "#C6E1FF"
ACCENT_LINE = "#B9D8FF"

SUCCESS = "#0E9F6E"
SUCCESS_SOFT = "#E6F7F0"
SUCCESS_LINE = "#BDEAD6"
WARN = "#C26A00"
WARN_TEXT = "#B45E00"
WARN_SOFT = "#FFF6E5"
WARN_LINE = "#FAD7A1"
DANGER = "#E84026"
DANGER_SOFT = "#FDEEEB"

CHIP_BG = "#EFF3F9"
FIELD_BG = "#F4F6F9"
FIELD_LINE = "#DDE4EE"
NEUTRAL_BTN = "#F2F2F2"     # Sketch Normal: #000000 at 5% on white
NEUTRAL_HOVER = "#EBEBEB"
NEUTRAL_PRESS = "#E5E5E5"

GLOW_BLUE = "#CCE4FF"
GLOW_VIOLET = "#E6D2FF"
GLOW_CYAN = "#B8F5EA"

SCALE = 1.0
_FAMILIES = None
FONT_STATUS = "未加载"
_PRIVATE_LOADED = False

FONT_FILES = [
    Path(__file__).resolve().parents[2] / "design" / "HarmonyOS-Sans" / "HarmonyOS Sans"
    / "HarmonyOS_Sans_SC" / "HarmonyOS_Sans_SC_Regular.ttf",
    Path(__file__).resolve().parents[2] / "design" / "HarmonyOS-Sans" / "HarmonyOS Sans"
    / "HarmonyOS_Sans_SC" / "HarmonyOS_Sans_SC_Medium.ttf",
    Path(__file__).resolve().parents[2] / "design" / "HarmonyOS-Sans" / "HarmonyOS Sans"
    / "HarmonyOS_Sans_SC" / "HarmonyOS_Sans_SC_Bold.ttf",
    Path("C:/Windows/Fonts/HarmonyOS_Sans_SC.ttf"),
    Path.home() / "AppData/Local/Microsoft/Windows/Fonts/HarmonyOS_Sans_SC.ttf",
]

# variant: (normal_fill, hover_fill, press_fill, text_color, border_color, disabled_fill)
BUTTON_STYLES = {
    "accent": (ACCENT, ACCENT_HOVER, ACCENT_PRESS, "#FFFFFF", "", "#A9D3FF"),
    "soft": (ACCENT_SOFT, ACCENT_SOFT_HOVER, ACCENT_SOFT_PRESS, ACCENT, "", "#F3F6FB"),
    "normal": (NEUTRAL_BTN, NEUTRAL_HOVER, NEUTRAL_PRESS, ACCENT, "", "#F6F6F6"),
    "neutral": (NEUTRAL_BTN, NEUTRAL_HOVER, NEUTRAL_PRESS, TEXT, "", "#F6F6F6"),
    "outline": (CARD, "#F4F9FF", ACCENT_SOFT, TEXT, "#D6E0EE", "#FAFBFD"),
    "ghost": (CARD, "#EEF4FC", "#E2ECFA", MUTED, "", CARD),
    "danger": (DANGER_SOFT, "#FBE2DE", "#F7D1CB", DANGER, "", "#FDF4F3"),
}
# legacy name used in older code: bg/fg/active
BUTTONS = {
    k: dict(bg=v[0], active=v[1], fg=v[3], active_fg=v[3], padx=16, pady=8, bold=(k == "accent"))
    for k, v in BUTTON_STYLES.items()
}


# ---------------- DPI & fonts ----------------

def load_harmony_font() -> str:
    """Load official HarmonyOS Sans SC privately into this process (FR_PRIVATE)."""
    global _PRIVATE_LOADED, FONT_STATUS
    if sys.platform != "win32" or _PRIVATE_LOADED:
        return FONT_STATUS
    _PRIVATE_LOADED = True
    loaded = []
    for p in FONT_FILES[:3]:
        if not p.is_file():
            continue
        try:
            if ctypes.windll.gdi32.AddFontResourceExW(str(p), 0x10, None):
                loaded.append(p.name)
        except Exception:
            pass
    FONT_STATUS = "HarmonyOS Sans SC" if loaded else "系统字体"
    return FONT_STATUS


def enable_dpi_awareness() -> float:
    """Must be called before tk.Tk(); returns physical/logical scale."""
    global SCALE
    if sys.platform == "win32":
        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except Exception:
            try:
                ctypes.windll.user32.SetProcessDPIAware()
            except Exception:
                pass
        try:
            SCALE = ctypes.windll.user32.GetDpiForSystem() / 96.0
        except Exception:
            SCALE = 1.0
        load_harmony_font()
    return SCALE


def px(v: float) -> int:
    return max(1, int(round(v * SCALE)))


def _family() -> str:
    global _FAMILIES
    if _FAMILIES is None:
        try:
            _FAMILIES = set(tkfont.families())
        except Exception:
            _FAMILIES = set()
    preferred = (
        "HarmonyOS Sans SC", "HarmonyOS Sans SC Regular", "HarmonyOS Sans",
        "Huawei Sans", "微软雅黑", "Microsoft YaHei UI", "Microsoft YaHei",
        "PingFang SC", "Noto Sans CJK SC", "Helvetica Neue",
    )
    for name in preferred:
        if name in _FAMILIES:
            return name
    return "TkDefaultFont"


def font(size: int = 10, bold: bool = False) -> tuple:
    return (_family(), size, "bold" if bold else "normal")


def mono(size: int = 10) -> tuple:
    fam = "Consolas" if sys.platform == "win32" else "Menlo"
    return (fam, size)


# ---------------- color & geometry helpers ----------------

def _hex(c: str) -> tuple[int, int, int]:
    return tuple(int(c.lstrip("#")[i:i + 2], 16) for i in (0, 2, 4))


def _blend(c1: str, c2: str, t: float) -> str:
    a, b = _hex(c1), _hex(c2)
    t = max(0.0, min(1.0, t))
    return "#%02x%02x%02x" % tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def parent_bg(parent: tk.Misc, fallback: str = CARD) -> str:
    """Best-effort background color of the parent so rounded corners blend seamlessly."""
    try:
        bg = str(parent.cget("bg"))
        if bg.startswith("#") and len(bg) == 7:
            return bg
    except Exception:
        pass
    return fallback


def capsule_points(x0: float, y0: float, x1: float, y1: float, r: float | None = None) -> list[float]:
    """Exact circular-arc capsule points (no spline overshoot)."""
    w, h = x1 - x0, y1 - y0
    if r is None:
        r = min(w, h) / 2.0
    r = max(0.5, min(r, w / 2.0, h / 2.0))
    pts: list[float] = []
    # top-right arc from -90 to 0, bottom-right 0 to 90, bottom-left 90 to 180, top-left 180 to 270
    centers = ((x1 - r, y0 + r, -90.0), (x1 - r, y1 - r, 0.0),
               (x0 + r, y1 - r, 90.0), (x0 + r, y0 + r, 180.0))
    for cx, cy, a0 in centers:
        for i in range(13):
            a = math.radians(a0 + i * 90.0 / 12.0)
            pts.extend((cx + r * math.cos(a), cy + r * math.sin(a)))
    return pts


_RR_CACHE: dict = {}
_RR_KEYS: list = []
_RR_MAX = 600


def _rgba(col: str) -> tuple[int, int, int, int]:
    c = (col or "").strip()
    if not c or c.lower() == "none":
        return (0, 0, 0, 0)
    if c.startswith("#") and len(c) == 7:
        return (*_hex(c), 255)
    return (0, 0, 0, 0)


def _rounded_rect_photo(iw: int, ih: int, r: float, fill: str, outline: str, line_w: float):
    key = (iw, ih, round(float(r), 2), fill or "", outline or "", round(float(line_w), 2))
    photo = _RR_CACHE.get(key)
    if photo is not None:
        return photo
    from PIL import Image, ImageChops, ImageDraw, ImageTk

    ss = 4
    W, H = max(1, iw * ss), max(1, ih * ss)
    rad = max(0.0, min(float(r), iw / 2.0, ih / 2.0)) * ss
    m_out = Image.new("L", (W, H), 0)
    ImageDraw.Draw(m_out).rounded_rectangle((0, 0, W - 1, H - 1), radius=rad, fill=255)

    fill_c = _rgba(fill)
    ol_c = _rgba(outline)
    lw = max(0.0, float(line_w)) if outline else 0.0
    im = Image.new("RGBA", (W, H), (0, 0, 0, 0))

    if lw > 0 and ol_c[3] > 0:
        m_in = Image.new("L", (W, H), 0)
        ins = min(lw * ss, W / 2.0, H / 2.0)
        if W - 1 - ins > ins and H - 1 - ins > ins:
            ImageDraw.Draw(m_in).rounded_rectangle(
                (ins, ins, W - 1 - ins, H - 1 - ins), radius=max(0.0, rad - ins), fill=255)
        ring = ImageChops.subtract(m_out, m_in)
        im.paste(Image.new("RGBA", (W, H), ol_c), (0, 0), ring)
    else:
        m_in = m_out

    if fill_c[3] > 0:
        im.paste(Image.new("RGBA", (W, H), fill_c), (0, 0), m_in)

    photo = ImageTk.PhotoImage(im.resize((max(1, iw), max(1, ih)), Image.Resampling.LANCZOS))
    _RR_CACHE[key] = photo
    _RR_KEYS.append(key)
    if len(_RR_KEYS) > _RR_MAX:
        old = _RR_KEYS.pop(0)
        _RR_CACHE.pop(old, None)
    return photo


def round_rect(canvas: tk.Canvas, x0: float, y0: float, x1: float, y1: float,
               r: float, **kw):
    """Anti-aliased rounded rectangle drawn as a supersampled RGBA image.

    Tk's native create_polygon is neither anti-aliased on Windows nor circular in
    its outline joins; rendering with Pillow at 4x and downsampling with LANCZOS
    produces smooth circular arcs with no facets and no broken border corners.
    """
    fill = kw.get("fill", "")
    outline = kw.get("outline", "")
    line_w = kw.get("width", 1)
    tags = kw.get("tags")
    tag_tuple = (tags,) if isinstance(tags, str) else tuple(tags or ())
    ix0, iy0 = int(round(x0)), int(round(y0))
    iw, ih = max(1, int(round(x1 - x0))), max(1, int(round(y1 - y0)))
    photo = _rounded_rect_photo(iw, ih, r, fill, outline, line_w)
    item_id = canvas.create_image(ix0, iy0, anchor="nw", image=photo, tags=tag_tuple)
    refs = getattr(canvas, "_rr_refs", None)
    if refs is None:
        refs = canvas._rr_refs = {}
    alive = set(canvas.find_all())
    for k in list(refs.keys()):
        if k not in alive:
            refs.pop(k, None)
    refs[item_id] = photo
    return item_id


# ---------------- Rounded card ----------------

def card(parent: tk.Misc, padx: int = 20, pady: int = 16, radius: int = 16,
         bg: str | None = None, line: str | None = None,
         width: int | None = None) -> tuple[tk.Canvas, tk.Frame]:
    """Rounded white card with soft shadow and hairline border.

    The inner frame is inset far enough (>= 0.34*r) that its square corners stay
    strictly inside the rounded arc and never cover the border stroke.
    """
    outer_bg = bg or parent_bg(parent, BG)
    outer = tk.Canvas(parent, bg=outer_bg, highlightthickness=0, bd=0)
    outer._line = line or BORDER
    outer._radius = radius
    outer._fixed_w = px(width) if width else None
    if outer._fixed_w:
        outer.configure(width=outer._fixed_w)
    inner = tk.Frame(outer, bg=CARD, padx=px(padx), pady=px(pady))
    outer.create_window(0, 0, anchor="nw", window=inner, tags="win")
    guard = {"fit": False}

    def _inset() -> int:
        # inner square Frame corner must stay strictly inside the arc of radius r
        # centered at (m + r, m + r): condition is ins >= m + r*(1 - 1/sqrt(2))
        m = px(2)
        return int(m + px(outer._radius) * 0.30) + px(2)

    def _paint(_e=None):
        w, h = outer.winfo_width(), outer.winfo_height()
        if w <= 8 or h <= 8:
            return
        r = px(outer._radius)
        outer.delete("bg")
        m = px(2)
        dy = max(1, px(2))
        ins = _inset()
        round_rect(outer, m, m + dy, w - m, h - m, r,
                   fill=SHADOW, outline="", tags="bg")
        round_rect(outer, m, m, w - m, h - m - dy, r,
                   fill=CARD, outline=getattr(outer, "_line", BORDER),
                   width=max(1.0, SCALE), tags="bg")
        outer.tag_lower("bg")
        outer.coords("win", ins, ins)
        outer.itemconfigure("win", width=max(1, w - 2 * ins))

    def _fit(_e=None):
        if guard["fit"]:
            return
        guard["fit"] = True
        try:
            ih = inner.winfo_reqheight()
            nh = ih + 2 * _inset() + px(2)
            if abs(int(float(outer.cget("height"))) - nh) > 2:
                outer.configure(height=nh)
        finally:
            guard["fit"] = False

    outer.bind("<Configure>", _paint)
    inner.bind("<Configure>", _fit)
    outer.after_idle(_fit)
    return outer, inner


# ---------------- Capsule button (Sketch Button/Emphasized, Button/Normal) ----------------

class HmButton(tk.Canvas):
    """HarmonyOS capsule button with real rounded corners, optional icon, hover/press/disabled.

    Font & icon are vertically centered pixel-exactly inside a fixed-height capsule.
    """

    SIZES = {
        "sm": (30, 14, 9, 12),
        "md": (36, 16, 10, 16),
        "lg": (40, 18, 11, 20),
    }

    def __init__(self, parent: tk.Misc, text: str = "", command=None,
                 style: str = "accent", icon: str | None = None,
                 size: str = "md", bg: str | None = None, min_width: int = 0):
        self.variant = style if style in BUTTON_STYLES else "soft"
        self._command = command
        self._text = text
        self._icon = icon
        self._state = "normal"
        self._hover = False
        self._press = False
        self._size_name = size if size in self.SIZES else "md"
        self._min_width = min_width
        h_log, ic_log, fpt, pad_log = self.SIZES[self._size_name]
        self._icon_px = px(ic_log)
        self._font = font(fpt, True) if self.variant in ("accent", "soft", "normal") else font(fpt, False)
        self._pad = px(pad_log)
        self._parent_bg = bg or parent_bg(parent, CARD)
        super().__init__(parent, bg=self._parent_bg,
                         highlightthickness=0, bd=0, takefocus=0)
        self._measure = tkfont.Font(font=self._font)
        self._icon_img = None
        self._rebuild()

    def _make_root(self, parent):
        return parent

    # keep normal Tk geometry methods inherited from Canvas
    def _calc_width(self) -> int:
        h_log, _ic, _fp, _pad = self.SIZES[self._size_name]
        tw = self._measure.measure(self._text) if self._text else 0
        iw = self._icon_px if self._icon else 0
        gap = px(7) if (self._icon and self._text) else 0
        w = tw + iw + gap + 2 * self._pad
        if self._min_width:
            w = max(w, px(self._min_width))
        return max(px(40), w)

    def _rebuild(self):
        for item in self.find_all():
            self.delete(item)
        h_log = self.SIZES[self._size_name][0]
        h = px(h_log)
        w = self._calc_width()
        self.configure(width=w, height=h, cursor="hand2" if self._state != "disabled" else "arrow")
        self._draw()

    def _draw(self):
        self.delete("all")
        nf, hf, pf, fg, border, df = BUTTON_STYLES.get(self.variant, BUTTON_STYLES["soft"])
        disabled = self._state == "disabled"
        if disabled:
            fill = df if self.variant != "outline" else "#F7F9FC"
            text_fg = "#FFFFFF" if self.variant == "accent" else "#A8B3C4"
            line_col = border if self.variant == "outline" else ""
        elif self._press:
            fill, text_fg, line_col = pf, fg, border
        elif self._hover:
            fill, text_fg, line_col = hf, fg, border
        else:
            fill, text_fg, line_col = nf, fg, border

        # blend button fill into parent background when button style is ghost
        if self.variant == "ghost" and fill == CARD:
            fill = self._parent_bg
        elif self.variant == "ghost" and self._hover and not self._press:
            fill = _blend(self._parent_bg, "#000000", 0.06)

        w, h = int(float(self.cget("width"))), int(float(self.cget("height")))
        pad = max(1, int(round(SCALE)))
        bw = max(1, int(round(SCALE))) if (line_col or border) else 0
        kw = dict(fill=fill, tags="body")
        if line_col and bw:
            kw["outline"] = line_col
            kw["width"] = bw
        else:
            kw["outline"] = ""
        round_rect(self, 0, 0, w, h, h / 2.0, **kw)

        ic_col = text_fg
        img = None
        if self._icon:
            from . import icons
            img = icons.icon_photo(self._icon, self._icon_px, ic_col, fill)
            self._icon_img = img
        gap = px(7) if (img and self._text) else 0
        iw = self._icon_px if img else 0
        tw = self._measure.measure(self._text) if self._text else 0
        total = iw + gap + tw
        cx = (w - total) / 2.0
        cy = h / 2.0
        if img:
            self.create_image(cx + iw / 2.0, cy, anchor="center", image=img)
            cx += iw + gap
        if self._text:
            self.create_text(cx + tw / 2.0, cy, anchor="center", text=self._text,
                             font=self._font, fill=text_fg)

        if not self.bind("<Enter>"):
            self.bind("<Enter>", self._on_enter)
            self.bind("<Leave>", self._on_leave)
            self.bind("<ButtonPress-1>", self._on_press)
            self.bind("<ButtonRelease-1>", self._on_release)

    # event handlers
    def _on_enter(self, _e):
        if self._state == "disabled":
            return
        self._hover = True
        self._draw()

    def _on_leave(self, _e):
        self._hover = False
        self._press = False
        self._draw()

    def _on_press(self, _e):
        if self._state == "disabled":
            return
        self._press = True
        self._draw()

    def _on_release(self, e):
        if self._state == "disabled":
            return
        inside = 0 <= e.x <= self.winfo_width() and 0 <= e.y <= self.winfo_height()
        was_press = self._press
        self._press = False
        self._draw()
        if was_press and inside and self._command:
            self._command()

    # public API
    def set_variant(self, style: str) -> None:
        if style in BUTTON_STYLES:
            self.variant = style
            self._font = font(self.SIZES[self._size_name][2],
                              True if self.variant in ("accent", "soft", "normal") else False)
            self._measure.configure(font=self._font)
            self._rebuild()

    def set_text(self, text: str) -> None:
        self._text = text
        self._rebuild()

    def set_icon(self, icon: str | None) -> None:
        self._icon = icon
        self._rebuild()

    def configure(self, cnf=None, **kw):  # noqa: C901 - small option bridge
        opts = dict(cnf) if isinstance(cnf, dict) else {}
        opts.update(kw)
        redraw = False
        if "state" in opts:
            self._state = str(opts.pop("state"))
            redraw = True
        if "command" in opts:
            self._command = opts.pop("command")
        if "text" in opts:
            self._text = str(opts.pop("text"))
            redraw = True
        if "style" in opts or "variant" in opts:
            st = str(opts.pop("style", opts.pop("variant", self.variant)))
            if st in BUTTON_STYLES:
                self.variant = st
                redraw = True
        if "icon" in opts:
            self._icon = opts.pop("icon")
            redraw = True
        if "bg" in opts:
            self._parent_bg = str(opts["bg"])
            if self.variant == "ghost":
                redraw = True
        res = super().configure(**opts) if opts else super().configure()
        if redraw:
            self._rebuild()
        return res

    config = configure

    def cget(self, key):
        if key == "state":
            return self._state
        return super().cget(key)


def button(parent: tk.Misc, text: str, command, style: str = "ghost",
           icon: str | None = None, size: str = "md", **kw) -> HmButton:
    b = HmButton(parent, text=text, command=command, style=style, icon=icon, size=size)
    for k, v in kw.items():
        b.configure(**{k: v})
    return b


# ---------------- Capsule chip ----------------

CHIP_PALETTE = {
    "neutral": (CHIP_BG, MUTED),
    "accent": (ACCENT_SOFT, ACCENT),
    "success": (SUCCESS_SOFT, SUCCESS),
    "warn": (WARN_SOFT, WARN_TEXT),
    "warn_chip": ("#FFE5B4", "#A85800"),
    "done_chip": ("#D3F2E4", "#0E9F6E"),
    "info_chip": ("#DCEBFF", "#0A59F7"),
    "danger": (DANGER_SOFT, DANGER),
}


class PillChip(tk.Canvas):
    def __init__(self, parent: tk.Misc, text: str, tone: str = "neutral", bg: str | None = None):
        self._tone = tone
        self._text = text
        self._f = font(8, True)
        self._mf = tkfont.Font(font=self._f)
        self._pbg = bg or parent_bg(parent, CARD)
        super().__init__(parent, bg=self._pbg, highlightthickness=0, bd=0)
        self._redraw()

    def _redraw(self):
        bg, fg = CHIP_PALETTE.get(self._tone, CHIP_PALETTE["neutral"])
        tw = self._mf.measure(self._text)
        padx = px(9)
        w = tw + 2 * padx
        h = px(22)
        self.configure(width=w, height=h)
        self.delete("all")
        round_rect(self, 0, 0, w, h, h / 2.0, fill=bg, outline="")
        self.create_text(w / 2.0, h / 2.0, anchor="center", text=self._text, font=self._f, fill=fg)

    def set(self, text: str, tone: str | None = None) -> None:
        self._text = text
        if tone:
            self._tone = tone
        self._redraw()

    def configure(self, cnf=None, **kw):
        if isinstance(cnf, dict):
            kw = {**cnf, **kw}
        elif cnf is not None:
            return super().configure(cnf, **kw)
        if "bg" in kw:
            self._pbg = str(kw["bg"])
        return super().configure(**kw)

    config = configure


def chip(parent: tk.Misc, text: str, tone: str = "neutral", bg: str | None = None) -> PillChip:
    return PillChip(parent, text, tone, bg=bg)


def set_chip(label, text: str, tone: str = "neutral") -> None:
    if isinstance(label, PillChip):
        label.set(text, tone)
    else:
        bg, fg = CHIP_PALETTE.get(tone, CHIP_PALETTE["neutral"])
        label.configure(text=text, bg=bg, fg=fg)


# ---------------- Icon tile & step header ----------------

def icon_tile(parent: tk.Misc, icon: str | None, size: int = 36, icon_size: int = 18,
              bg: str = ACCENT_SOFT, fg: str = ACCENT, radius: int = 10) -> tk.Canvas:
    """Rounded square tile with an SVG icon pixel-centered inside."""
    outer_bg = parent_bg(parent, CARD)
    s = px(size)
    c = tk.Canvas(parent, width=s, height=s, bg=outer_bg, highlightthickness=0, bd=0)
    round_rect(c, 0, 0, s, s, px(radius), fill=bg, outline="")
    if icon:
        from . import icons
        img = icons.icon_photo(icon, px(icon_size), fg, bg)
        c._icon_ref = img
        c.create_image(s / 2.0, s / 2.0, anchor="center", image=img, tags="ic")
    c._tile_args = (size, icon_size, bg, fg, radius)
    return c


def set_tile_icon(tile: tk.Canvas, icon: str | None, fg: str | None = None, bg: str | None = None) -> None:
    size, icon_size, cur_bg, cur_fg, radius = tile._tile_args
    bg = bg or cur_bg
    fg = fg or cur_fg
    tile._tile_args = (size, icon_size, bg, fg, radius)
    s = px(size)
    tile.delete("all")
    round_rect(tile, 0, 0, s, s, px(radius), fill=bg, outline="")
    if icon:
        from . import icons
        img = icons.icon_photo(icon, px(icon_size), fg, bg)
        tile._icon_ref = img
        tile.create_image(s / 2.0, s / 2.0, anchor="center", image=img, tags="ic")


def step_header(parent: tk.Misc, num: str, title: str, subtitle: str = "",
                icon: str | None = None, size: int = 38) -> tk.Frame:
    bg = parent_bg(parent, CARD)
    row = tk.Frame(parent, bg=bg)
    if icon:
        t = icon_tile(row, icon, size=size, icon_size=int(size * 0.48), radius=11)
        t.pack(side="left", anchor="center", padx=(0, px(11)))
    elif num:
        b = chip(row, str(num), "accent")
        b.pack(side="left", anchor="center", padx=(0, px(8)))
    col = tk.Frame(row, bg=bg)
    col.pack(side="left", anchor="center")
    tk.Label(col, text=title, font=font(12, True), bg=bg, fg=TEXT, anchor="w").pack(anchor="w")
    if subtitle:
        tk.Label(col, text=subtitle, font=font(8), bg=bg, fg=SUBTLE, anchor="w").pack(anchor="w", pady=(px(2), 0))
    return row


_GAME_GRADIENTS = [
    ("#4FB4E3", "#3B7BFF"),   # sky -> brand blue
    ("#36C6A8", "#1683E8"),   # teal -> blue
    ("#8E7BFF", "#4C6FFF"),   # violet -> indigo
    ("#5AC8FA", "#0A59F7"),   # cyan -> deep blue
]
_GRAD_CACHE: dict = {}


def gradient_icon_badge(parent: tk.Misc, icon: str | None,
                        pair: tuple[str, str] | None = None, seed: str = "",
                        size: int = 56, icon_size: int = 28, radius: int = 16,
                        bg: str | None = None) -> tk.Canvas:
    """Pillow-rendered gradient rounded app badge with a white HarmonyOS glyph."""
    outer_bg = bg or parent_bg(parent, CARD)
    if pair is None:
        pair = _GAME_GRADIENTS[sum(ord(c) for c in seed) % len(_GAME_GRADIENTS)]
    s = px(size)
    key = (s, pair, radius, icon, px(icon_size))
    img = _GRAD_CACHE.get(key)
    if img is None:
        try:
            from PIL import Image, ImageChops, ImageDraw, ImageTk
            ss = 2
            dim = s * ss
            im = Image.new("RGBA", (dim, dim), (0, 0, 0, 0))
            c1, c2 = _hex(pair[0]), _hex(pair[1])
            grad = Image.new("RGBA", (dim, dim))
            gd = ImageDraw.Draw(grad)
            for y in range(dim):
                t = y / max(dim - 1, 1)
                gd.line([(0, y), (dim, y)], fill=tuple(int(c1[k] + (c2[k] - c1[k]) * t) for k in range(3)) + (255,))
            mask = Image.new("L", (dim, dim), 0)
            ImageDraw.Draw(mask).rounded_rectangle((0, 0, dim - 1, dim - 1),
                                                   radius=int(px(radius) * ss), fill=255)
            im.paste(grad, (0, 0), mask)
            # subtle top gloss
            gloss = Image.new("RGBA", (dim, dim), (0, 0, 0, 0))
            ImageDraw.Draw(gloss).ellipse((-dim * 0.3, -dim * 0.65, dim * 1.1, dim * 0.65),
                                          fill=(255, 255, 255, 34))
            # composite gloss using its own alpha so badge base stays opaque
            gloss.putalpha(ImageChops.multiply(gloss.getchannel("A"), mask))
            im = Image.alpha_composite(im, gloss)
            im = im.resize((s, s), Image.Resampling.LANCZOS)
            img = ImageTk.PhotoImage(im)
            _GRAD_CACHE[key] = img
        except Exception:
            img = None
    c = tk.Canvas(parent, width=s, height=s, bg=outer_bg, highlightthickness=0, bd=0)
    if img is not None:
        c.create_image(0, 0, anchor="nw", image=img)
        c._badge_img = img
    else:
        round_rect(c, 0, 0, s, s, px(radius), fill=pair[0], outline="")
    if icon:
        from . import icons
        ic = icons.icon_photo(icon, px(icon_size), "#FFFFFF", pair[0])
        if ic is not None:
            c._ic_img = ic
            c.create_image(s / 2.0, s / 2.0, anchor="center", image=ic)
    return c


_APPICON_CACHE: dict = {}


def app_icon_badge(parent: tk.Misc, image_path: str | Path, size: int = 58,
                   radius: int = 16, bg: str | None = None) -> tk.Canvas:
    """Rounded anti-aliased thumbnail of a game's extracted icon file."""
    outer_bg = bg or parent_bg(parent, CARD)
    s = max(2, px(size))
    p = Path(str(image_path))
    try:
        mt = p.stat().st_mtime_ns
    except OSError:
        mt = 0
    key = (str(p), mt, s, px(radius))
    photo = _APPICON_CACHE.get(key) if mt else None
    if photo is None and mt:
        try:
            from PIL import Image, ImageChops, ImageDraw, ImageOps, ImageTk
            ss = 4
            dim = s * ss
            im = Image.open(p).convert("RGBA")
            im = ImageOps.fit(im, (dim, dim), Image.Resampling.LANCZOS)
            mask = Image.new("L", (dim, dim), 0)
            rr = min(float(px(radius)) * ss, dim / 2.0)
            ImageDraw.Draw(mask).rounded_rectangle((0, 0, dim - 1, dim - 1), radius=rr, fill=255)
            out = Image.new("RGBA", (dim, dim), (0, 0, 0, 0))
            out.paste(im, (0, 0), mask)
            # faint inner hairline so light icons stay defined on white cards
            bw = max(1, ss)
            ImageDraw.Draw(out).rounded_rectangle(
                (bw / 2.0, bw / 2.0, dim - 1 - bw / 2.0, dim - 1 - bw / 2.0),
                radius=rr, outline=(15, 35, 65, 24), width=bw)
            out.putalpha(ImageChops.multiply(out.getchannel("A"), mask))
            photo = ImageTk.PhotoImage(out.resize((s, s), Image.Resampling.LANCZOS))
            _APPICON_CACHE[key] = photo
        except Exception:
            photo = None
    c = tk.Canvas(parent, width=s, height=s, bg=outer_bg, highlightthickness=0, bd=0)
    if photo is not None:
        c.create_image(0, 0, anchor="nw", image=photo)
        c._badge_img = photo
    else:
        round_rect(c, 0, 0, s, s, px(radius), fill="#E8F2FF", outline="")
    return c


# ---------------- HarmonyOS CheckBox ----------------

class CheckBox(tk.Canvas):
    """Anti-aliased rounded checkbox with official HarmonyOS check glyph."""

    def __init__(self, parent: tk.Misc, text: str, variable: tk.BooleanVar,
                 command=None, bg: str | None = None):
        self._var = variable
        self._text = text
        self._cmd = command
        self._pbg = bg or parent_bg(parent, CARD)
        f = font(9, False)
        mf = tkfont.Font(font=f)
        s = px(20)
        w = s + px(8) + mf.measure(text) + px(6)
        h = max(s + px(4), px(30))
        super().__init__(parent, width=w, height=h, bg=self._pbg,
                         highlightthickness=0, bd=0, cursor="hand2")
        self._s = s
        self._h = h
        self._f = f
        self.bind("<Button-1>", self._toggle)
        self._draw()

    def _toggle(self, _e=None):
        self._var.set(not bool(self._var.get()))
        self._draw()
        if self._cmd:
            self._cmd()

    def set(self, value: bool) -> None:
        self._var.set(bool(value))
        self._draw()

    def _draw(self):
        self.delete("all")
        s, h = self._s, self._h
        ox, oy = px(2), (h - s) / 2.0
        on = bool(self._var.get())
        fill = EMPH_BLUE if on else "#FFFFFF"
        line = EMPH_BLUE if on else "#C4D0E4"
        round_rect(self, ox, oy, ox + s, oy + s, px(5), fill=fill, outline=line,
                   width=max(1.0, SCALE), tags="box")
        if on:
            from . import icons
            ic = icons.icon_photo("Public/ic_public_ok", px(14), "#FFFFFF", fill)
            if ic is not None:
                self._ic_ref = ic
                self.create_image(ox + s / 2.0, oy + s / 2.0, anchor="center", image=ic)
        self.create_text(ox + s + px(8), h / 2.0, anchor="w", text=self._text, font=self._f, fill=TEXT)


# ---------------- Rounded entry field ----------------

class RoundedField(tk.Canvas):
    def __init__(self, parent: tk.Misc, textvariable, width: int = 40,
                 mono_font: bool = False, bg: str | None = None):
        self._pbg = bg or parent_bg(parent, CARD)
        h = px(38)
        w = max(px(180), px(width * 7.2))
        super().__init__(parent, width=w, height=h, bg=self._pbg,
                         highlightthickness=0, bd=0)
        self._cw, self._ch = w, h
        self._f = mono(10) if mono_font else font(10)
        self.entry = tk.Entry(
            self, textvariable=textvariable, font=self._f,
            bg=FIELD_BG, fg=TEXT, relief="flat", bd=0,
            insertbackground=ACCENT, insertwidth=px(2),
        )
        self._win = self.create_window(px(13), h / 2.0, anchor="w", window=self.entry)
        self._focused = False
        self.entry.bind("<FocusIn>", self._focus_in)
        self.entry.bind("<FocusOut>", self._focus_out)
        self._paint()
        self.bind("<Button-1>", lambda _e: self.entry.focus_set())

    def _paint(self):
        self.delete("box")
        self._paint_bg = ACCENT if self._focused else FIELD_LINE
        round_rect(self, 0, 0, self._cw, self._ch, px(10),
                   fill=FIELD_BG, outline=self._paint_bg,
                   width=max(1.5, SCALE * 1.6) if self._focused else max(1.0, SCALE),
                   tags="box")
        self.tag_lower("box")
        self.itemconfigure(self._win, width=self._cw - px(26))

    def _focus_in(self, _e):
        self._focused = True
        self._paint()

    def _focus_out(self, _e):
        self._focused = False
        self._paint()

    def configure(self, cnf=None, **kw):
        if "state" in kw:
            self.entry.configure(state=kw.pop("state"))
        if kw:
            super().configure(**kw)
        return super().configure()


def entry(parent: tk.Misc, textvariable, width: int = 40, mono_font: bool = False) -> RoundedField:
    return RoundedField(parent, textvariable, width=width, mono_font=mono_font)


def notice_box(parent: tk.Misc, text: str, kind: str = "warn", bg_parent: str | None = None) -> tk.Canvas:
    """Rounded soft info/warning notice banner that auto-fits wrapped text height."""
    pbg = bg_parent or parent_bg(parent, CARD)
    palette = {
        "warn": ("#FFF8EB", "#FCE4B8", "#F29900", "#A85800"),
        "info": ("#F0F7FF", "#D4E8FF", ACCENT, "#23508F"),
    }
    fill, line, dot_col, txt_col = palette.get(kind, palette["warn"])
    c = tk.Canvas(parent, bg=pbg, highlightthickness=0, bd=0)
    c._text = text

    def _paint(_e=None):
        w = c.winfo_width()
        if w <= 20:
            return
        c.delete("all")
        fnt = font(8, False)
        tw = w - px(54)
        # measure wrapped text height via temporary text item
        tid = c.create_text(px(36), 0, anchor="nw", text=c._text, width=tw, font=fnt, fill=txt_col)
        bb = c.bbox(tid)
        th = (bb[3] - bb[1]) if bb else px(20)
        h = th + px(22)
        c.configure(height=h)
        round_rect(c, 0, 0, w, h, px(10), fill=fill, outline=line, width=max(1.0, SCALE))
        r = px(9)
        cy = h / 2.0
        cx = px(18)
        c.create_oval(cx - r, cy - r, cx + r, cy + r, fill=dot_col, outline="")
        c.create_text(cx, cy - px(0.5), text="!" if kind == "warn" else "i",
                      anchor="center", font=font(8, True), fill="#FFFFFF")
        c.coords(tid, px(36), (h - th) / 2.0 - px(1))
        c.tag_raise(tid)

    def _set(text: str):
        c._text = str(text)
        _paint()

    c.set = _set
    c.bind("<Configure>", _paint)
    return c


def info_tile(parent: tk.Misc, label: str, value: str = "-", bg: str = "#F6F8FC",
              width: int = 150) -> tk.Canvas:
    """Small rounded stat tile (label over bold value) used inside device card."""
    c = tk.Canvas(parent, width=px(width), height=px(58), bg=parent_bg(parent, CARD),
                  highlightthickness=0, bd=0)
    w, h = px(width), px(58)
    round_rect(c, 0, 0, w, h, px(10), fill=bg, outline="")
    c.create_text(px(12), px(15), anchor="w", text=label, font=font(8), fill=SUBTLE)
    vid = c.create_text(px(12), px(37), anchor="w", text=value, font=font(10, True), fill=TEXT)
    c._vid = vid

    def set_value(text: str, color: str = TEXT):
        txt = str(text)
        if len(txt) > 24:
            txt = "…" + txt[-21:]
        c.itemconfigure(vid, text=txt, fill=color)

    c.set_value = set_value
    return c


# ---------------- Progress bar ----------------

class ProgressBar(tk.Canvas):
    """Thin rounded HarmonyOS progress bar with determinate + indeterminate modes."""

    def __init__(self, parent: tk.Misc, height: int = 6, bg: str | None = None):
        self._h = px(height)
        self._pbg = bg or parent_bg(parent, CARD)
        self._frac = 0.0
        self._indet = False
        self._phase = 0.0
        self._job = None
        super().__init__(parent, height=self._h, bg=self._pbg, highlightthickness=0, bd=0)
        self.bind("<Configure>", lambda _e: self._paint())

    def _paint(self):
        self.delete("all")
        w = max(self.winfo_width(), 10)
        h = self._h
        r = h / 2.0
        round_rect(self, 0, 0, w, h, r, fill="#E9EEF6", outline="")
        if self._indet:
            seg = max(w * 0.3, h)
            x0 = (self._phase % 1.6) - 0.4 * seg / max(w, 1)
            a = max(0, x0 * w)
            b = min(w, (x0 + seg / w) * w)
            if b > a + 2:
                round_rect(self, a, 0, b, h, r, fill=ACCENT, outline="")
        elif self._frac > 0:
            fw = max(h, min(w, w * self._frac))
            round_rect(self, 0, 0, fw, h, r, fill=ACCENT, outline="")

    def set(self, frac: float | None) -> None:
        self.stop()
        self._frac = max(0.0, min(1.0, frac or 0.0))
        self._paint()

    def start_indeterminate(self) -> None:
        self.stop()
        self._indet = True
        self._tick()

    def _tick(self):
        self._phase = (self._phase + 0.025) % 1.6
        self._paint()
        self._job = self.after(40, self._tick)

    def stop(self) -> None:
        self._indet = False
        if self._job is not None:
            try:
                self.after_cancel(self._job)
            except Exception:
                pass
            self._job = None


# ---------------- Immersive glow banner ----------------

def _glow_image(w: int, h: int, variant: int = 0):
    """Smooth low-res radial glow field upscaled bicubically (no banding)."""
    from PIL import Image
    lw, lh = max(24, w // 8), max(8, h // 8)
    base = (238, 246, 255)
    blobs = [
        (0.80, 0.30, 0.46, (122, 190, 255), 0.82),
        (0.58, 1.08, 0.44, (205, 180, 255), 0.58),
        (0.14, 1.12, 0.40, (142, 236, 218), 0.42),
        (0.36, -0.25, 0.38, (172, 214, 255), 0.45),
    ]
    if variant:
        blobs[0], blobs[1] = blobs[1], blobs[0]
    px_list = []
    for yy in range(lh):
        ny = yy / max(lh - 1, 1)
        for xx in range(lw):
            nx = xx / max(lw - 1, 1)
            r, g, b = base
            for cx, cy, rad, col, strength in blobs:
                d2 = ((nx - cx) ** 2 + ((ny - cy) * 1.8) ** 2) / (rad * rad)
                k = math.exp(-2.6 * d2) * strength
                k = min(k, 0.92)
                r = int(r + (col[0] - r) * k)
                g = int(g + (col[1] - g) * k)
                b = int(b + (col[2] - b) * k)
            # fade edges slightly toward ice white so it melts into the page
            px_list.append((min(r + 12, 255), min(g + 8, 255), min(b + 6, 255)))
    im = Image.new("RGB", (lw, lh))
    im.putdata(px_list)
    return im.resize((w, h), Image.Resampling.BICUBIC)


def glow_banner(parent: tk.Misc, title: str, subtitle: str, badge: str,
                height: int = 96, variant: int = 0) -> tk.Canvas:
    """Immersive blue/violet/cyan soft glow header (HarmonyOS Service Widget sketch)."""
    h = px(height)
    c = tk.Canvas(parent, height=h, bg=BG_ICE, highlightthickness=0, bd=0)
    state = {"photo": None, "key": None}

    def _paint(_e=None):
        w = max(c.winfo_width(), 10)
        key = (w, h, variant)
        try:
            if state["key"] != key:
                from PIL import ImageTk
                im = _glow_image(w, h, variant)
                state["photo"] = ImageTk.PhotoImage(im)
                state["key"] = key
            c.delete("glowimg")
            c.create_image(0, 0, anchor="nw", image=state["photo"], tags="glowimg")
            c.tag_lower("glowimg")
        except Exception:
            pass
        # glass action panel on right & hairline
        c.delete("fg")
        c.create_line(0, h - 1, w, h - 1, fill="#DFEAF7", width=1, tags="fg")
        c.create_text(px(28), px(37), text=title, anchor="w", font=font(20, True), fill=TEXT, tags="fg")
        c.create_text(px(28), px(68), text=subtitle, anchor="w", font=font(9), fill=MUTED, tags="fg")
        ph = px(56)
        fx1 = w - px(22)
        fx0 = fx1 - px(330)
        fy0, fy1 = (h - ph) / 2.0, (h + ph) / 2.0
        round_rect(c, fx0, fy0, fx1, fy1, ph / 2.0,
                   fill="#FFFFFF", outline="#DCEBFF", width=max(1.0, SCALE), tags="fg")
        c._frost_box = (fx0, fy0, fx1, fy1)
        if badge:
            c.create_text(w - px(40), h / 2.0, text=badge, anchor="e", font=font(9, True), fill=ACCENT, tags="fg")

    c.bind("<Configure>", _paint)
    return c
