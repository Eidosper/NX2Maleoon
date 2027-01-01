"""Render official HarmonyOS SVG assets on Tk widgets (stdlib only; optional Pillow AA).

Assets live in installation/design (official Huawei downloads, gitignored). When absent,
callers simply get no icon — the GUI still works with text only.
"""
from __future__ import annotations

import math
import re
import tkinter as tk
import xml.etree.ElementTree as ET
from pathlib import Path

DESIGN = Path(__file__).resolve().parents[2] / "design"
ICON_DIR = DESIGN / "HarmonyOS_Icons"
LOGO_RED = DESIGN / "svg" / "svg" / "logo-svg" / "logo-红.svg"
LOGO_WHITE = DESIGN / "svg" / "svg" / "logo-svg" / "logo-白.svg"

_TITLE_RE = re.compile(r"<title>(.*?)</title>", re.S)
_VIEWBOX_RE = re.compile(r'viewBox="([^"]+)"', re.I)
_PATH_RE = re.compile(r"<path\b([^>]*?)/?>", re.S)
_D_RE = re.compile(r'\bd="([^"]+)"', re.S)
_TOKEN_RE = re.compile(r"[MmLlHhVvCcSsQqTtAaZz]|[-+]?(?:\d*\.\d+|\d+\.?)(?:[eE][-+]?\d+)?")
_XFORM_RE = re.compile(r"(matrix|translate|scale|rotate|skewX|skewY)\s*\(([^)]*)\)")

_INDEX: dict[str, Path] | None = None
_CACHE: dict[tuple, object] = {}
_PARSED: dict[str, tuple] = {}


def icon_index() -> dict[str, Path]:
    """Map SVG <title> (e.g. 'Public/ic_public_devices_phone') -> file path."""
    global _INDEX
    if _INDEX is None:
        _INDEX = {}
        if ICON_DIR.is_dir():
            for p in ICON_DIR.glob("*.svg"):
                try:
                    m = _TITLE_RE.search(p.read_text(encoding="utf-8", errors="ignore"))
                    if m:
                        _INDEX[m.group(1).strip()] = p
                except OSError:
                    pass
    return _INDEX


def find_icon(title: str) -> Path | None:
    return icon_index().get(title)


# ---------------- affine transforms (SVG 2x3 matrix) ----------------

def _mat_mul(m1, m2):
    """m1 after m2 (apply m2 first, then m1)."""
    a1, b1, c1, d1, e1, f1 = m1
    a2, b2, c2, d2, e2, f2 = m2
    return (
        a1 * a2 + c1 * b2,
        b1 * a2 + d1 * b2,
        a1 * c2 + c1 * d2,
        b1 * c2 + d1 * d2,
        a1 * e2 + c1 * f2 + e1,
        b1 * e2 + d1 * f2 + f1,
    )


def _parse_transform(s: str):
    mat = (1.0, 0.0, 0.0, 1.0, 0.0, 0.0)
    if not s:
        return mat
    for fn, argstr in _XFORM_RE.findall(s):
        nums = [float(v) for v in re.findall(r"[-+]?(?:\d*\.\d+|\d+\.?)(?:[eE][-+]?\d+)?", argstr)]
        t = (1.0, 0.0, 0.0, 1.0, 0.0, 0.0)
        if fn == "translate" and nums:
            tx, ty = nums[0], nums[1] if len(nums) > 1 else 0.0
            t = (1, 0, 0, 1, tx, ty)
        elif fn == "scale" and nums:
            sx, sy = nums[0], nums[1] if len(nums) > 1 else nums[0]
            t = (sx, 0, 0, sy, 0, 0)
        elif fn == "rotate" and nums:
            rad = math.radians(nums[0])
            c, s2 = math.cos(rad), math.sin(rad)
            r = (c, s2, -s2, c, 0.0, 0.0)
            if len(nums) >= 3:
                cx, cy = nums[1], nums[2]
                r = _mat_mul(_mat_mul((1, 0, 0, 1, cx, cy), r), (1, 0, 0, 1, -cx, -cy))
            t = r
        elif fn == "skewX" and nums:
            t = (1, 0, math.tan(math.radians(nums[0])), 1, 0, 0)
        elif fn == "skewY" and nums:
            t = (1, math.tan(math.radians(nums[0])), 0, 1, 0, 0)
        elif fn == "matrix" and len(nums) == 6:
            t = tuple(nums)
        mat = _mat_mul(mat, t)
    return mat


def _apply_mat(mat, x: float, y: float) -> tuple[float, float]:
    a, b, c, d, e, f = mat
    return (a * x + c * y + e, b * x + d * y + f)


# ---------------- SVG path flattening ----------------

def _flatten(d: str) -> list[list[tuple[float, float]]]:
    """Convert an SVG path 'd' attribute into closed/open polylines."""
    tokens = _TOKEN_RE.findall(d)
    subpaths: list[list[tuple[float, float]]] = []
    cur: list[tuple[float, float]] = []
    x = y = sx = sy = 0.0
    last_ctrl = None
    cmd = ""
    i = 0

    def num():
        nonlocal i
        v = float(tokens[i]); i += 1
        return v

    def push(px, py):
        cur.append((px, py))

    def new_subpath(px, py):
        nonlocal cur, sx, sy, x, y, last_ctrl
        if cur:
            subpaths.append(cur)
        cur = []
        x = sx = px
        y = sy = py
        last_ctrl = None
        push(px, py)

    def cubic(x1, y1, x2, y2, x3, y3, steps=10):
        nonlocal x, y, last_ctrl
        x0, y0 = x, y
        for k in range(1, steps + 1):
            t = k / steps; u = 1 - t
            push(u**3 * x0 + 3 * u*u*t * x1 + 3 * u*t*t * x2 + t**3 * x3,
                 u**3 * y0 + 3 * u*u*t * y1 + 3 * u*t*t * y2 + t**3 * y3)
        last_ctrl = (x2, y2)
        x, y = x3, y3

    def quad(x1, y1, x2, y2, steps=8):
        nonlocal x, y, last_ctrl
        x0, y0 = x, y
        for k in range(1, steps + 1):
            t = k / steps; u = 1 - t
            push(u*u * x0 + 2 * u*t * x1 + t*t * x2,
                 u*u * y0 + 2 * u*t * y1 + t*t * y2)
        last_ctrl = (x1, y1)
        x, y = x2, y2

    def arc(rx, ry, rot, large, sweep, x3, y3):
        """SVG endpoint-to-center arc, flattened into cubic segments."""
        nonlocal x, y, last_ctrl
        x0, y0 = x, y
        rx, ry = abs(rx), abs(ry)
        if rx < 1e-6 or ry < 1e-6 or (x3 == x0 and y3 == y0):
            x, y = x3, y3; last_ctrl = None; push(x3, y3); return
        phi = math.radians(rot)
        cp, sp = math.cos(phi), math.sin(phi)
        dx2, dy2 = (x0 - x3) / 2, (y0 - y3) / 2
        x1p, y1p = cp * dx2 + sp * dy2, -sp * dx2 + cp * dy2
        lam = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry)
        if lam > 1:
            s = math.sqrt(lam); rx *= s; ry *= s
        num = max(0.0, rx*rx*ry*ry - rx*rx*y1p*y1p - ry*ry*x1p*x1p)
        den = rx*rx*y1p*y1p + ry*ry*x1p*x1p
        coef = (1 if large == sweep else -1) * math.sqrt(num / den) if den else 0.0
        cxp, cyp = coef * rx * y1p / ry, -coef * ry * x1p / rx
        cx = cp * cxp - sp * cyp + (x0 + x3) / 2
        cy = sp * cxp + cp * cyp + (y0 + y3) / 2

        def ang(ux, uy, vx, vy):
            dot = ux*vx + uy*vy
            n = math.sqrt((ux*ux + uy*uy) * (vx*vx + vy*vy))
            a = math.acos(max(-1, min(1, dot / n))) if n else 0.0
            return -a if ux*vy - uy*vx < 0 else a

        t0 = ang(1, 0, (x1p - cxp) / rx, (y1p - cyp) / ry)
        dt = ang((x1p - cxp) / rx, (y1p - cyp) / ry,
                 (-x1p - cxp) / rx, (-y1p - cyp) / ry)
        if not sweep and dt > 0:
            dt -= 2 * math.pi
        elif sweep and dt < 0:
            dt += 2 * math.pi
        segs = max(1, int(abs(dt) / (math.pi / 2)) + 1)
        step = dt / segs
        alpha = 4 / 3 * math.tan(step / 4)

        def pt(a):
            return (cx + cp*rx*math.cos(a) - sp*ry*math.sin(a),
                    cy + sp*rx*math.cos(a) + cp*ry*math.sin(a))

        for k in range(segs):
            a0, a1 = t0 + k*step, t0 + (k+1)*step
            p0, p3 = pt(a0), pt(a1)
            d0 = (-cp*rx*math.sin(a0) - sp*ry*math.cos(a0),
                  -sp*rx*math.sin(a0) + cp*ry*math.cos(a0))
            d1 = (-cp*rx*math.sin(a1) - sp*ry*math.cos(a1),
                  -sp*rx*math.sin(a1) + cp*ry*math.cos(a1))
            c1 = (p0[0] + alpha*d0[0], p0[1] + alpha*d0[1])
            c2 = (p3[0] - alpha*d1[0], p3[1] - alpha*d1[1])
            cubic(c1[0], c1[1], c2[0], c2[1], p3[0], p3[1], steps=6)
        last_ctrl = None

    while i < len(tokens):
        if tokens[i].isalpha():
            cmd = tokens[i]; i += 1
            if cmd in "Zz":
                if cur:
                    push(sx, sy)
                    subpaths.append(cur); cur = []
                x, y = sx, sy
                last_ctrl = None
                continue
        rel = cmd.islower()
        c = cmd.upper()
        if c == "M":
            px, py = num(), num()
            new_subpath(x + px if rel else px, y + py if rel else py)
            cmd = "l" if rel else "L"
        elif c == "L":
            px, py = num(), num()
            nx, ny = x + px if rel else px, y + py if rel else py
            push(nx, ny); x, y = nx, ny; last_ctrl = None
        elif c == "H":
            px = num()
            nx = x + px if rel else px
            push(nx, y); x = nx; last_ctrl = None
        elif c == "V":
            py = num()
            ny = y + py if rel else py
            push(x, ny); y = ny; last_ctrl = None
        elif c == "C":
            a, b, cc, d, e, f = (num() for _ in range(6))
            ox, oy = (x, y) if rel else (0, 0)
            cubic(ox+a, oy+b, ox+cc, oy+d, ox+e, oy+f)
        elif c == "S":
            a, b, e, f = (num() for _ in range(4))
            c1 = (2*x - last_ctrl[0], 2*y - last_ctrl[1]) if last_ctrl else (x, y)
            ox, oy = (x, y) if rel else (0, 0)
            cubic(c1[0], c1[1], ox+a, oy+b, ox+e, oy+f)
        elif c == "Q":
            a, b, e, f = (num() for _ in range(4))
            ox, oy = (x, y) if rel else (0, 0)
            quad(ox+a, oy+b, ox+e, oy+f)
        elif c == "T":
            e, f = num(), num()
            c1 = (2*x - last_ctrl[0], 2*y - last_ctrl[1]) if last_ctrl else (x, y)
            ox, oy = (x, y) if rel else (0, 0)
            quad(c1[0], c1[1], ox+e, oy+f)
        elif c == "A":
            rx, ry, rot, large, sweep, e, f = (num() for _ in range(7))
            ox, oy = (x, y) if rel else (0, 0)
            arc(rx, ry, rot, int(large), int(sweep), ox+e, oy+f)
        else:
            i += 1
    if cur:
        subpaths.append(cur)
    return [sp for sp in subpaths if len(sp) >= 3]


# ---------------- SVG tree parsing (handles <use>, transforms, masks) ----------------

_SKIP_TAGS = {"defs", "mask", "clippath", "lineargradient", "radialgradient", "pattern", "title", "desc"}


def _local(tag: str) -> str:
    return tag.rsplit("}", 1)[-1].lower()


def _attr(el, name: str, default: str = "") -> str:
    if name in el.attrib:
        return el.attrib[name]
    for k, v in el.attrib.items():
        if k.endswith("}" + name):
            return v
    return default


def _parse_svg(path: Path) -> tuple[tuple[float, float, float, float], list[list[list[tuple[float, float]]]]]:
    """Return (viewBox, groups) where each group is one <path>'s polylines in SVG coords.

    Skips <mask>/<defs> bodies (referenced <use> are expanded explicitly) and applies
    element + ancestor transforms so icons render whole and at their intended offset.
    """
    key = str(path)
    if key in _PARSED:
        return _PARSED[key]
    text = path.read_text(encoding="utf-8", errors="ignore")
    vb = (0.0, 0.0, 24.0, 24.0)
    m = _VIEWBOX_RE.search(text)
    if m:
        vals = [float(v) for v in re.split(r"[,\s]+", m.group(1).strip()) if v]
        if len(vals) == 4:
            vb = tuple(vals)
    try:
        root = ET.fromstring(text)
    except ET.ParseError:
        polys = []
        for attrs in _PATH_RE.findall(text):
            dm = _D_RE.search(attrs)
            if dm:
                polys.append(_flatten(dm.group(1)))
        return vb, polys

    by_id = {}
    for el in root.iter():
        eid = el.attrib.get("id")
        if eid:
            by_id[eid] = el

    groups: list[list[list[tuple[float, float]]]] = []
    fills = [(_attr(el, "fill") or "").lower() for el in root.iter() if _local(el.tag) == "path"]
    non_white = any(f and f not in ("none", "#fff", "#ffffff", "white") for f in fills)

    def walk(el, mat, depth=0):
        if depth > 24:
            return
        tag = _local(el.tag)
        if tag in _SKIP_TAGS or _attr(el, "display") == "none":
            return
        m2 = _mat_mul(mat, _parse_transform(_attr(el, "transform")))
        if tag == "use":
            href = _attr(el, "href")
            target = by_id.get(href[1:]) if href.startswith("#") else None
            if target is not None:
                tx = float(_attr(el, "x", "0") or 0)
                ty = float(_attr(el, "y", "0") or 0)
                m3 = _mat_mul(m2, (1, 0, 0, 1, tx, ty))
                walk(target, m3, depth + 1)
            return
        if tag == "path":
            fill = (_attr(el, "fill") or "").lower()
            if non_white and fill in ("#fff", "#ffffff", "white"):
                return
            d = _attr(el, "d")
            if d.strip():
                flat = _flatten(d)
                xf = [[_apply_mat(m2, x, y) for x, y in poly] for poly in flat]
                if xf:
                    groups.append(xf)
            return
        for ch in list(el):
            walk(ch, m2, depth + 1)

    walk(root, (1.0, 0.0, 0.0, 1.0, 0.0, 0.0))
    _PARSED[key] = (vb, groups)
    return vb, groups


def _scaled_groups(path: Path, size: int) -> list[list[list[tuple[float, float]]]]:
    vb, groups = _parse_svg(path)
    vx, vy, vw, vh = vb
    scale = min(size / max(vw, 1e-6), size / max(vh, 1e-6))
    ox = (size - vw * scale) / 2 - vx * scale
    oy = (size - vh * scale) / 2 - vy * scale
    return [[[(ox + x * scale, oy + y * scale) for x, y in poly] for poly in group]
            for group in groups]


def _tint(hex_color: str) -> tuple[int, int, int]:
    h = hex_color.lstrip("#")
    return tuple(int(h[i:i + 2], 16) for i in (0, 2, 4))


def _mask_polygons(groups, dim: int, ss: int):
    """Union of per-path even-odd alpha masks (holes preserved, shapes union)."""
    from PIL import Image, ImageChops, ImageDraw
    total = Image.new("L", (dim * ss, dim * ss), 0)
    for group in groups:
        sub = Image.new("L", total.size, 0)
        for poly in group:
            layer = Image.new("L", total.size, 0)
            ImageDraw.Draw(layer).polygon([(x * ss, y * ss) for x, y in poly], fill=255)
            sub = ImageChops.difference(sub, layer)
        total = ImageChops.lighter(total, sub)
    return total


def _point_in(pt, poly) -> bool:
    x, y = pt
    inside = False
    n = len(poly)
    for k in range(n):
        x1, y1 = poly[k]
        x2, y2 = poly[(k + 1) % n]
        if (y1 > y) != (y2 > y):
            cross = (x2 - x1) * (y - y1) / (y2 - y1) + x1
            if x < cross:
                inside = not inside
    return inside


def _point_in_group(pt, group) -> bool:
    return sum(1 for poly in group if _point_in(pt, poly)) % 2 == 1


def _pure_photo(path: Path, size: int, color: str, bg: str):
    """Pure-stdlib even-odd rasterizer (2x supersampled point-in-polygon)."""
    groups = _scaled_groups(path, size)
    img = tk.PhotoImage(width=size, height=size)
    ss = 2
    rows = []
    for py in range(size):
        row = []
        for px in range(size):
            hits = 0
            for sy in range(ss):
                for sx in range(ss):
                    pt = (px + (sx + 0.5) / ss, py + (sy + 0.5) / ss)
                    if any(_point_in_group(pt, g) for g in groups):
                        hits += 1
            row.append(color if hits % 2 else bg)
        rows.append("{" + " ".join(row) + "}")
    img.put(" ".join(rows))
    return img


def photo_image(path: Path, size: int, color: str, bg: str = "#FFFFFF"):
    """Return a Tk PhotoImage of the SVG, tinted; RGBA with Pillow so background stays transparent."""
    key = (str(path), int(size), color, bg)
    if key in _CACHE:
        return _CACHE[key]
    try:
        from PIL import Image, ImageTk
        groups = _scaled_groups(path, size)
        mask = _mask_polygons(groups, size, 3).resize((size, size), Image.Resampling.LANCZOS)
        img = Image.new("RGBA", mask.size, (*_tint(color), 255))
        img.putalpha(mask)
        tkimg = ImageTk.PhotoImage(img)
    except Exception:
        tkimg = _pure_photo(path, size, color, bg)
    _CACHE[key] = tkimg
    return tkimg


def icon_photo(title: str, size: int, color: str, bg: str = "#FFFFFF"):
    """Convenience wrapper by HarmonyOS icon title; None when missing."""
    p = find_icon(title)
    return photo_image(p, int(size), color, bg) if p is not None else None


def canvas_icon(canvas: tk.Canvas, path: Path, size: int, color: str, bg: str = "#FFFFFF") -> None:
    canvas.delete("all")
    img = photo_image(path, size, color, bg)
    canvas.create_image(size / 2, size / 2, anchor="center", image=img)
    canvas.image = img


def icon_label(parent: tk.Misc, title: str, size: int = 20, color: str = "#007DFF",
               bg: str = "#FFFFFF") -> tk.Label | None:
    """A label showing a titled HarmonyOS icon; returns None if asset missing.

    Image is centered in an exact-size label so pack/grid placement never clips half of it.
    """
    p = find_icon(title)
    if p is None:
        return None
    img = photo_image(p, int(size), color, bg)
    if img is None:
        return None
    lbl = tk.Label(parent, image=img, bg=bg, bd=0, highlightthickness=0,
                   width=int(size), height=int(size), padx=0, pady=0)
    lbl.image = img  # keep reference
    return lbl


def logo_label(parent: tk.Misc, size: int = 40, bg: str = "#F3F6FC",
               white: bool = False) -> tk.Label | None:
    """Optional project/HarmonyOS logo from design/svg."""
    p = LOGO_WHITE if white else LOGO_RED
    if not p.is_file():
        return None
    img = photo_image(p, size, "#FFFFFF" if white else "#CE0E2D", bg)
    if img is None:
        return None
    lbl = tk.Label(parent, image=img, bg=bg, bd=0, highlightthickness=0)
    lbl.image = img
    return lbl
