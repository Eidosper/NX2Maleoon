"""HarmonyOS Sketch-style GUI for the release installer.

Flow: Game library (open folder -> auto-import -> auto icon extraction from game files) -> click card -> per-game install flow.
- Capsule buttons with official HarmonyOS_Icons glyphs, vertical-centered
- 入库 / 出库 buttons with official icons; scrollbar hidden (mousewheel preserved)
- Real actions on worker threads: device detection, phone-state probe with unfinished orange highlight,
  Huawei web login debug profile application / manual .p12+.cer+.p7b import, HAP rename+sign+install,
  game body & DLC push with skip-identical and cancel. Save folders are never touched.
"""
from __future__ import annotations

import time
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, simpledialog

from . import __version__, agc, artwork, deploy, icons, local_build, signing, theme as T
from .config import DEFAULT_BUNDLE, DEFAULT_CONFIG, INSTALL_DIR, InstallerConfig, randomize_bundle
from .games import BY_SLUG, SUPPORTED_GAMES, GameSpec
from .hdc import detect_device, find_hdc, get_model, get_udid, probe_device, run_hdc, shell
from .library import Library, LibraryEntry
from .prodkeys import find_prod_keys, remember_prod_keys, resolve_prod_keys
from .scan import scan_source

CARD_W = 352
CARD_H = 196

GAME_BADGE_ICON = {
    "botw": "Public/ic_public_navigation",
    "totk": "Public/ic_public_highlight",
    "za": "Public/ic_public_themes",
    "oot": "Public/ic_public_play",
}

GAME_BADGE_PAIR = {
    "botw": ("#5BB8FF", "#0A59F7"),
    "totk": ("#9B8CFF", "#5B47D6"),
    "za": ("#45D6C5", "#0A9E8E"),
    "oot": ("#6C9BFF", "#2F54D6"),
}


class ScrollArea(tk.Canvas):
    """Vertical scrollable frame with NO visible scrollbar (mousewheel preserved)."""

    def __init__(self, parent: tk.Misc, bg: str = T.BG, on_configure=None):
        super().__init__(parent, bg=bg, highlightthickness=0, bd=0)
        self._on_configure = on_configure
        self.inner = tk.Frame(self, bg=bg)
        self._win = self.create_window((0, 0), window=self.inner, anchor="nw")
        self.bind("<Configure>", self._sync_width)
        self.inner.bind("<Configure>", lambda _e: self.configure(
            scrollregion=self.bbox("all")))

    def _sync_width(self, e=None):
        w = e.width if e else self.winfo_width()
        self.itemconfigure(self._win, width=max(1, w))
        self.configure(scrollregion=self.bbox("all"))
        if self._on_configure:
            self._on_configure(max(1, w))

    def scroll_wheel(self, e) -> None:
        if sys_platform_darwin():
            delta = -1 if e.delta > 0 else 1
        else:
            step = int(e.delta / 120) if abs(e.delta) >= 120 else (1 if e.delta > 0 else -1)
            delta = -step
        first, last = self.yview()
        if (delta < 0 and first <= 0.0) or (delta > 0 and last >= 1.0):
            return
        self.yview_scroll(delta, "units")


def sys_platform_darwin() -> bool:
    import sys
    return sys.platform == "darwin"


class InstallerApp:
    def __init__(self, root: tk.Tk, cfg: InstallerConfig, config_path: Path = DEFAULT_CONFIG):
        self.root = root
        self.cfg = cfg
        self.config_path = Path(config_path)
        self.lib = Library()
        self.view = "library"
        self.selected_slug: str = next(iter(self.lib.entries), "")
        self.active_entry: LibraryEntry | None = None
        self.active_game: GameSpec | None = None
        self._bundle_before = cfg.bundle
        self._card_outers: dict[str, tk.Canvas] = {}
        self._cols = -1
        self.step_ui: dict[str, dict] = {}
        self.step_state: dict[str, bool | None] = {"hap": None, "game": None, "dlc": None}
        self._probe_extra: dict = {}
        self._busy = False
        self._cancel_event = __import__("threading").Event()
        self._work_buttons: list[T.HmButton] = []
        self._scroll: ScrollArea | None = None
        self._build_shell()
        self._log(f"安装目录: {INSTALL_DIR}")
        self._log(f"字体: {T.FONT_STATUS}（{__import__('tkinter.font', fromlist=['x']).Font(font=T.font(10)).actual().get('family')}）")
        self._auto_discover_prod_keys(self.cfg.library_dir)
        self.show_library()
        self.root.after(600, self._auto_scan_library)

    # ---------------- Shell ----------------

    def _build_shell(self) -> None:
        r = self.root
        r.title(f"NX2Maleoon · Release 安装器 v{__version__}")
        sw, sh = r.winfo_screenwidth() / max(T.SCALE, 0.5), r.winfo_screenheight() / max(T.SCALE, 0.5)
        w_log, h_log = min(1160, sw - 60), min(800, sh - 70)
        r.geometry(f"{T.px(w_log)}x{T.px(h_log)}+{T.px(40)}+{T.px(30)}")
        r.minsize(T.px(min(1000, w_log)), T.px(min(700, h_log)))
        r.configure(bg=T.BG)
        r.columnconfigure(0, weight=1)
        r.rowconfigure(1, weight=1)

        banner = T.glow_banner(r, "NX2Maleoon", "Release 安装器 · 游戏库与一键部署", "", height=92)
        banner.grid(row=0, column=0, sticky="ew")
        self.banner = banner
        self.banner_dev_chip = T.chip(banner, "设备未检测", "neutral", bg="#FFFFFF")
        banner.bind("<Configure>", lambda _e: self._toggle_banner_widgets_keep(), add="+")

        self.body_host = tk.Frame(r, bg=T.BG)
        self.body_host.grid(row=1, column=0, sticky="nsew")
        self.body_host.columnconfigure(0, weight=1)
        self.body_host.rowconfigure(0, weight=1)

        # Persistent log panel (toggled via top-right developer log button)
        self.log_card_outer, log_c = T.card(r, padx=14, pady=10, radius=14, bg=T.BG)
        log_c.columnconfigure(0, weight=1)
        hdr = tk.Frame(log_c, bg=T.CARD)
        hdr.pack(fill="x")
        T.icon_tile(hdr, "Public/ic_public_code", size=26, icon_size=14, radius=8).pack(side="left", padx=(0, T.px(8)))
        tk.Label(hdr, text="运行日志", font=T.font(10, True), bg=T.CARD, fg=T.TEXT).pack(side="left")
        T.button(hdr, "清空", self._clear_log, "ghost", size="sm").pack(side="right")
        txt_frame = tk.Frame(log_c, bg=T.FIELD_BG)
        txt_frame.pack(fill="both", expand=True, pady=(T.px(8), 0))
        self.txt = tk.Text(txt_frame, height=5, wrap="word", state="disabled",
                           relief="flat", bd=0, bg=T.FIELD_BG, fg=T.MUTED,
                           font=T.mono(8), padx=T.px(10), pady=T.px(6))
        self.txt.pack(fill="both", expand=True)
        if self.cfg.dev_log_visible:
            self.log_card_outer.grid(row=2, column=0, sticky="ew", padx=T.px(22), pady=(0, T.px(12)))
        self.log_visible = bool(self.cfg.dev_log_visible)

        self.log_toggle_btn = T.button(banner, "开发者日志" if not self.log_visible else "隐藏日志",
                                       self.toggle_log, "normal" if not self.log_visible else "soft",
                                       icon="Public/ic_public_code", size="sm")
        # placed inside the frosted white action card drawn on the right of the glow banner
        self.log_toggle_btn.configure(bg="#FFFFFF")
        banner.after(60, self._toggle_banner_widgets_keep)

    def _toggle_banner_widgets_keep(self) -> None:
        fb = getattr(self.banner, "_frost_box", None)
        if not fb or not self.banner_dev_chip.winfo_exists():
            return
        fx0, fy0, fx1, fy1 = fb
        cy = (fy0 + fy1) / 2.0
        wc = int(self.banner_dev_chip.cget("width"))
        wl = int(self.log_toggle_btn.cget("width"))
        gap = T.px(10)
        total = wc + wl + gap
        x = fx0 + max(T.px(14), (fx1 - fx0 - total) / 2.0)
        self.banner_dev_chip.place(x=int(x), y=int(cy), anchor="w")
        self.log_toggle_btn.place(x=int(x + wc + gap), y=int(cy), anchor="w")

    def toggle_log(self) -> None:
        self.log_visible = not self.log_visible
        self.cfg.dev_log_visible = self.log_visible
        self.cfg.save(self.config_path)
        if self.log_visible:
            self.log_card_outer.grid(row=2, column=0, sticky="ew", padx=T.px(22), pady=(0, T.px(12)))
        else:
            self.log_card_outer.grid_remove()
        self.log_toggle_btn.set_variant("soft" if self.log_visible else "normal")
        self.log_toggle_btn.set_text("隐藏日志" if self.log_visible else "开发者日志")
        self.log_toggle_btn.set_icon("Public/ic_public_close" if self.log_visible else "Public/ic_public_code")

    def _clear_log(self) -> None:
        self.txt.configure(state="normal")
        self.txt.delete("1.0", "end")
        self.txt.configure(state="disabled")

    def _log(self, msg: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        try:
            self.txt.configure(state="normal")
            self.txt.insert("end", f"[{stamp}] {msg}\n")
            self.txt.see("end")
            self.txt.configure(state="disabled")
        except tk.TclError:
            pass

    def _ui_log(self, msg: str) -> None:
        self.root.after(0, lambda m=msg: self._log(m))

    def _sync_banner_chip(self, text: str, tone: str) -> None:
        T.set_chip(self.banner_dev_chip, text, tone)
        self.banner_dev_chip.configure(bg="#FFFFFF")
        self._toggle_banner_widgets_keep()

    # ---------------- Scrollable body helpers ----------------

    def _make_scroll_body(self) -> tk.Frame:
        for w in self.body_host.winfo_children():
            w.destroy()
        area = ScrollArea(self.body_host, bg=T.BG, on_configure=self._on_cards_configure)
        area.grid(row=0, column=0, sticky="nsew")
        self._scroll = area
        self.root.bind_all("<MouseWheel>", area.scroll_wheel)
        self.root.bind_all("<Button-4>", lambda _e: area.scroll_wheel(type("E", (), {"delta": 120})()))
        self.root.bind_all("<Button-5>", lambda _e: area.scroll_wheel(type("E", (), {"delta": -120})()))
        return area.inner

    # ---------------- View 1: Game Library ----------------

    def show_library(self) -> None:
        if self._busy:
            messagebox.showinfo("请稍候", "当前有安装/推送任务正在执行，请等待完成或先取消。")
            return
        self._sync_cfg()
        self.view = "library"
        if self.active_entry and not self.active_entry.slug:
            self.selected_slug = self.active_entry.slug
        body = self._make_scroll_body()
        self.step_ui.clear()
        self._card_outers.clear()
        self._cols = -1

        # Header row (title left, action buttons right)
        hdr = tk.Frame(body, bg=T.BG)
        hdr.pack(fill="x", padx=T.px(24), pady=(T.px(4), T.px(10)))
        left = tk.Frame(hdr, bg=T.BG)
        left.pack(side="left", anchor="w")
        T.step_header(left, "", "游戏库", "打开文件夹自动扫描入库（含暂未适配的游戏）· 点击卡片进入对应安装流程",
                      icon="Public/ic_public_folder", size=44).pack(anchor="w")

        bar = tk.Frame(hdr, bg=T.BG)
        bar.pack(side="right", anchor="e", pady=(T.px(4), 0))
        self.btn_keys = T.button(bar, "prod.keys" + (" ✓" if resolve_prod_keys(self.cfg) else ""),
                                 self.on_pick_keys,
                                 "normal", icon="Public/ic_public_lock")
        self.btn_keys.pack(side="left", padx=(0, T.px(8)))
        T.button(bar, "支持列表", self.on_show_supported, "normal",
                 icon="Public/ic_public_cards").pack(side="left", padx=(0, T.px(8)))
        self.btn_outlib = T.button(bar, "移出（出库）", self.on_remove_selected,
                                   "normal", icon="Public/ic_public_delete")
        self.btn_outlib.pack(side="left", padx=(0, T.px(8)))
        T.button(bar, "打开文件夹（入库）", self.on_open_folder,
                 "accent", icon="Public/ic_public_folder").pack(side="left")

        # Path strip (rounded soft info banner)
        self.lbl_dirs = T.notice_box(body, self._paths_banner_text(), kind="info")
        self.lbl_dirs.pack(fill="x", padx=T.px(24), pady=(0, T.px(14)))

        # Grid container
        self.cards_wrap = tk.Frame(body, bg=T.BG)
        self.cards_wrap.pack(fill="both", expand=True, padx=T.px(24), pady=(0, T.px(12)))
        self._cols = -1
        self.lib.sync_cached_icons()
        self._render_cards(force=True)
        self.root.after(120, lambda: self._render_cards(force=True))
        self._kick_icon_extraction()

    @staticmethod
    def _library_cols(width: int) -> int:
        return max(1, min(3, max(width - T.px(48), 300) // T.px(CARD_W + 14)))

    def _on_cards_configure(self, w: int) -> None:
        if self.view != "library":
            return
        cols = self._library_cols(w)
        count = len(self.lib.entries)
        sig = (cols, count)
        if getattr(self, "_grid_sig", None) != sig:
            self._grid_sig = sig
            self._render_cards(force=True)

    def _render_cards(self, force: bool = False) -> None:
        if self.view != "library" or not hasattr(self, "cards_wrap"):
            return
        try:
            if not self.cards_wrap.winfo_exists():
                return
        except tk.TclError:
            return
        w = self._scroll.winfo_width() if self._scroll else T.px(1100)
        if w <= 1:
            rw = self.root.winfo_width()
            w = rw if rw > 1 else T.px(1160)
        cols = self._library_cols(w)
        self._cols = cols
        self._card_outers.clear()
        for widget in self.cards_wrap.winfo_children():
            widget.destroy()

        entries = self.lib.ordered()
        self._grid_sig = (cols, len(entries))
        if hasattr(self, "btn_outlib"):
            self.btn_outlib.configure(state="normal" if entries else "disabled")
        if self.selected_slug not in self.lib.entries:
            self.selected_slug = entries[0].slug if entries else ""

        if not entries:
            self._empty_library_state(cols)
            return

        for i, e in enumerate(entries):
            card_w = self._library_card(e)
            card_w.grid(row=i // cols, column=i % cols, sticky="nw",
                        padx=(0, T.px(14)), pady=(0, T.px(14)))
        for col in range(4):
            self.cards_wrap.columnconfigure(col, weight=0)

    def _empty_library_state(self, cols: int) -> None:
        outer, c = T.card(self.cards_wrap, padx=32, pady=32, radius=20, bg=T.BG)
        outer.grid(row=0, column=0, columnspan=cols, sticky="ew")
        c.columnconfigure(0, weight=1)
        badge = T.gradient_icon_badge(c, "Public/ic_public_folder", pair=("#6CC2FF", "#007DFF"),
                                      size=68, icon_size=32, radius=20, bg=T.CARD)
        badge.grid(row=0, column=0, pady=(0, T.px(14)))
        tk.Label(c, text="游戏库还是空的", font=T.font(16, True), bg=T.CARD, fg=T.TEXT).grid(row=1, column=0)
        tk.Label(
            c,
            text="点击右上角「打开文件夹（入库）」选择存放游戏的文件夹，自动扫描已解压目录（exefs/ + romfs/）\n"
                 "以及 NSP / NSZ / XCI / XCZ / NUP 文件：支持列表内的游戏可直接安装，\n"
                 "暂不支持的游戏也会自动入库并标记「暂不支持」。",
            font=T.font(9), bg=T.CARD, fg=T.MUTED, justify="center", wraplength=T.px(760)).grid(
            row=2, column=0, pady=(T.px(10), T.px(20)))
        T.button(c, "打开文件夹（入库）", self.on_open_folder, "accent",
                 icon="Public/ic_public_folder", size="lg").grid(row=3, column=0)

    def _library_card(self, e: LibraryEntry) -> tk.Canvas:
        selected = (e.slug == self.selected_slug)
        line = T.ACCENT if selected else T.BORDER
        outer, c = T.card(self.cards_wrap, padx=18, pady=16, radius=18, bg=T.BG, line=line, width=CARD_W)
        self._card_outers[e.slug] = outer
        c.columnconfigure(0, weight=1)

        # Top: gradient badge + name/titleID + status chip
        top = tk.Frame(c, bg=T.CARD)
        top.grid(row=0, column=0, sticky="ew")
        top.columnconfigure(1, weight=1)
        icon_name = GAME_BADGE_ICON.get(e.slug, "Public/ic_public_app")
        if e.icon and Path(e.icon).is_file():
            badge = T.app_icon_badge(top, e.icon, size=58, radius=16, bg=T.CARD)
        else:
            badge = T.gradient_icon_badge(top, icon_name, pair=GAME_BADGE_PAIR.get(e.slug),
                                          seed=e.title_id, size=58,
                                          icon_size=28, radius=16, bg=T.CARD)
        badge.grid(row=0, column=0, rowspan=2, sticky="nw", padx=(0, T.px(13)))
        title_lbl = tk.Label(top, text=e.name, font=T.font(12, True), bg=T.CARD, fg=T.TEXT,
                             anchor="w", wraplength=T.px(150), justify="left")
        title_lbl.grid(row=0, column=1, sticky="ew")
        tk.Label(top, text=e.title_id, font=T.mono(8), bg=T.CARD, fg=T.SUBTLE,
                 anchor="w").grid(row=1, column=1, sticky="w", pady=(T.px(5), 0))

        if e.status == "已验证":
            tone = "success"
        elif e.status == "优化中":
            tone = "accent"
        else:
            tone = "neutral"
        T.chip(top, e.status or "未适配", tone).grid(row=0, column=2, sticky="ne", padx=(T.px(6), 0))

        # Source chips row
        src_row = tk.Frame(c, bg=T.CARD)
        src_row.grid(row=1, column=0, sticky="ew", pady=(T.px(12), 0))
        seen_labels = []
        for s in e.sources:
            lbl = s.get("label", "") or s.get("kind", "")
            if lbl and lbl not in seen_labels:
                seen_labels.append(lbl)
        for lbl in seen_labels[:3]:
            T.chip(src_row, lbl, "accent" if lbl in ("已解压目录",) else "neutral").pack(
                side="left", padx=(0, T.px(6)))
        if e.version_text:
            T.chip(src_row, e.version_text, "neutral").pack(side="left")

        # Hairline divider
        tk.Frame(c, bg="#EDF2FA", height=1).grid(row=2, column=0, sticky="ew", pady=(T.px(12), T.px(10)))

        # Bottom row: source count + actions
        bot = tk.Frame(c, bg=T.CARD)
        bot.grid(row=3, column=0, sticky="ew")
        tk.Label(bot, text=f"{len(e.sources)} 个来源已记录", font=T.font(8), bg=T.CARD, fg=T.SUBTLE).pack(side="left")

        T.button(bot, "进入安装" if e.supported else "查看详情",
                 lambda slug=e.slug: self.open_game(slug),
                 "soft", icon="Public/ic_public_arrow_right", size="sm").pack(side="right")
        T.button(bot, "出库", lambda slug=e.slug: self.on_remove_game(slug),
                 "ghost", icon="Public/ic_public_delete", size="sm").pack(
            side="right", padx=(0, T.px(6)))

        # Select / open on card click (except buttons which handle their own clicks)
        self._bind_card_click(c, e.slug)
        return outer

    def _bind_card_click(self, widget: tk.Misc, slug: str) -> None:
        if isinstance(widget, T.HmButton):
            return

        def click(_e=None):
            self.selected_slug = slug
            self._refresh_card_selection()

        widget.bind("<Button-1>", click)
        widget.bind("<Double-Button-1>", lambda _e, s=slug: self.open_game(s))
        for child in widget.winfo_children():
            self._bind_card_click(child, slug)

    def _refresh_card_selection(self) -> None:
        for slug, outer in self._card_outers.items():
            try:
                outer._line = T.ACCENT if slug == self.selected_slug else T.BORDER
                outer.event_generate("<Configure>", width=outer.winfo_width(), height=outer.winfo_height())
            except tk.TclError:
                pass

    # ---------------- View 2: Install flow for one game ----------------

    def open_game(self, slug: str) -> None:
        if self._busy:
            return
        entry = self.lib.entries.get(slug)
        if entry is None:
            return
        self.selected_slug = slug
        self.active_entry = entry
        self.active_game = entry.spec
        self.cfg.active_slug = slug
        self.cfg.bundle = self.cfg.bundles.get(slug, entry.default_bundle)
        self._bundle_before = self.cfg.bundle
        self.view = "install"
        self.step_state = {"hap": None, "game": None, "dlc": None}
        self._probe_extra = {}
        body = self._make_scroll_body()
        self._build_install(body)
        self._log(f"进入安装流程: {entry.name}  包名={self.cfg.bundle}")

    @property
    def game_bundles(self) -> dict:
        return self.cfg.bundles

    def _build_install(self, body: tk.Frame) -> None:
        e = self.active_entry
        self.step_ui.clear()
        self._work_buttons.clear()

        # Top bar
        top = tk.Frame(body, bg=T.BG)
        top.pack(fill="x", padx=T.px(24), pady=(T.px(0), T.px(12)))
        T.button(top, "返回游戏库", self.show_library, "outline",
                 icon="Public/ic_public_back", size="md").pack(side="left", anchor="center", padx=(0, T.px(14)))
        icon_name = GAME_BADGE_ICON.get(e.slug, "Public/ic_public_app")
        if e.icon and Path(e.icon).is_file():
            T.app_icon_badge(top, e.icon, size=48, radius=13, bg=T.BG).pack(
                side="left", anchor="center", padx=(0, T.px(12)))
        else:
            T.gradient_icon_badge(top, icon_name, pair=GAME_BADGE_PAIR.get(e.slug),
                                  seed=e.title_id, size=48,
                                  icon_size=24, radius=13, bg=T.BG).pack(side="left", anchor="center", padx=(0, T.px(12)))
        ttl = tk.Frame(top, bg=T.BG)
        ttl.pack(side="left", anchor="center")
        tk.Label(ttl, text=e.name, font=T.font(16, True), bg=T.BG, fg=T.TEXT, anchor="w").pack(anchor="w")
        tk.Label(ttl, text=f"{e.title_id} · {e.status} · {e.summary or '游戏来源'}",
                 font=T.font(8), bg=T.BG, fg=T.MUTED, anchor="w").pack(anchor="w", pady=(T.px(3), 0))

        self.btn_launch = T.button(top, "启动游戏", self.on_launch, "soft",
                                   icon="Public/ic_public_play")
        self.btn_launch.pack(side="right")
        if not e.supported:
            self.btn_launch.configure(state="disabled")
            self.btn_launch._locked = True
        T.button(top, "保存配置", self.on_save, "outline",
                 icon="Public/ic_public_save").pack(side="right", padx=(0, T.px(8)))
        btn_build = T.button(top, "本地构建 HAP", lambda: self.open_local_build("install"), "normal",
                             icon="Public/ic_public_code")
        btn_build.pack(side="right", padx=(0, T.px(8)))
        if not e.supported:
            btn_build.configure(state="disabled")
            btn_build._locked = True

        if not e.supported:
            nb = T.notice_box(
                body,
                f"暂不支持：「{e.name}」已由自动扫描入库并记录了来源文件，但 NX2Maleoon 尚未适配它的运行后端"
                "与设备安装路径，因此暂不能推送 HAP / 游戏本体 / DLC，也不能本地构建。"
                "后续版本支持后可直接沿用这条入库记录。",
                kind="warn")
            nb.pack(fill="x", padx=T.px(24), pady=(0, T.px(12)))

        # Two columns
        cols = tk.Frame(body, bg=T.BG)
        cols.pack(fill="x", padx=T.px(24), pady=(0, T.px(12)))
        cols.columnconfigure(0, weight=54, uniform="col")
        cols.columnconfigure(1, weight=46, uniform="col")

        left = tk.Frame(cols, bg=T.BG)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, T.px(8)))
        left.columnconfigure(0, weight=1)
        right = tk.Frame(cols, bg=T.BG)
        right.grid(row=0, column=1, sticky="nsew", padx=(T.px(8), 0))
        right.columnconfigure(0, weight=1)

        self._build_device(left)
        self._build_bundle(left)
        self._build_sign(left)
        self._build_steps(right)
        self._build_summary(right)
        self.refresh_summary()
        self._refresh_sign_state()
        if self.cfg.device:
            T.set_chip(self.chip_dev, self.cfg.device, "success")
            self.dev_tiles["sn"].set_value(self.cfg.device, T.SUCCESS)
            self._sync_banner_chip(f"设备 {self.cfg.device}", "success")

    # ---- install cards ----

    def _build_device(self, parent) -> None:
        outer, c = T.card(parent, padx=18, pady=14, radius=18, bg=T.BG)
        outer.pack(fill="x", pady=(0, T.px(12)))
        c.columnconfigure(0, weight=1)
        hdr = tk.Frame(c, bg=T.CARD)
        hdr.grid(row=0, column=0, sticky="ew")
        hdr.columnconfigure(0, weight=1)
        T.step_header(hdr, "", "设备连接", "检测设备型号、序列号与沙箱空间",
                      icon="Public/ic_public_devices_phone", size=38).grid(row=0, column=0, sticky="w")
        self.chip_dev = T.chip(hdr, "未检测", "neutral")
        self.chip_dev.grid(row=0, column=1, sticky="e", padx=(T.px(8), 0))

        row_t = tk.Frame(c, bg=T.CARD)
        row_t.grid(row=1, column=0, sticky="ew", pady=(T.px(12), 0))
        for i in range(3):
            row_t.columnconfigure(i, weight=1, uniform="dt")
        self.dev_tiles = {
            "model": T.info_tile(row_t, "设备型号", self._probe_extra.get("model", "-")),
            "sn": T.info_tile(row_t, "设备序列号", self.cfg.device or "未检测"),
            "free": T.info_tile(row_t, "可用空间", "-"),
        }
        self.dev_tiles["model"].grid(row=0, column=0, sticky="ew", padx=(0, T.px(8)))
        self.dev_tiles["sn"].grid(row=0, column=1, sticky="ew", padx=(0, T.px(8)))
        self.dev_tiles["free"].grid(row=0, column=2, sticky="ew")

        bot = tk.Frame(c, bg=T.CARD)
        bot.grid(row=2, column=0, sticky="ew", pady=(T.px(10), 0))
        b = T.button(bot, "检测设备", self.on_detect, "soft",
                     icon="Public/ic_public_refresh", size="sm")
        b.pack(side="left")
        self._work_buttons.append(b)
        hdc_path = find_hdc(self.cfg.hdc_path) or "未找到 hdc"
        short = hdc_path if len(hdc_path) <= 46 else "…" + hdc_path[-44:]
        tk.Label(bot, text=f"hdc: {short}", font=T.font(8), bg=T.CARD, fg=T.SUBTLE,
                 anchor="w").pack(side="left", padx=(T.px(10), 0))

    def _build_bundle(self, parent) -> None:
        outer, c = T.card(parent, padx=18, pady=14, radius=18, bg=T.BG)
        outer.pack(fill="x", pady=(0, T.px(12)))
        c.columnconfigure(0, weight=1)
        T.step_header(c, "", "应用命名", "包名即应用沙箱标识 · 默认按游戏后缀生成",
                      icon="Public/ic_public_app", size=38).grid(row=0, column=0, sticky="w")

        row = tk.Frame(c, bg=T.CARD)
        row.grid(row=1, column=0, sticky="ew", pady=(T.px(12), 0))
        row.columnconfigure(0, weight=1)
        self.var_bundle = tk.StringVar(value=self.cfg.bundle)
        f = T.entry(row, self.var_bundle, width=28, mono_font=True)
        f.grid(row=0, column=0, sticky="ew", padx=(0, T.px(10)))
        T.button(row, "随机名称", self.on_random_bundle, "soft",
                 icon="Public/ic_public_random").grid(row=0, column=1, padx=(0, T.px(6)))
        T.button(row, "说明", self.on_bundle_help, "ghost",
                 icon="Public/ic_public_help").grid(row=0, column=2)

        nb = T.notice_box(c, "改名即新建沙箱：必须按新包名重新申请签名材料并重签 HAP，游戏本体与 DLC 需重推，"
                             "旧存档（files/save）不会自动迁移（建议先备份）。",
                          kind="warn", bg_parent=T.CARD)
        nb.grid(row=2, column=0, sticky="ew", pady=(T.px(10), 0))

    def _build_sign(self, parent) -> None:
        outer, c = T.card(parent, padx=18, pady=14, radius=18, bg=T.BG)
        outer.pack(fill="x", pady=(0, T.px(4)))
        c.columnconfigure(0, weight=1)
        hdr = tk.Frame(c, bg=T.CARD)
        hdr.grid(row=0, column=0, sticky="ew")
        hdr.columnconfigure(0, weight=1)
        T.step_header(hdr, "", "签名材料", "华为调试 Profile 与包名、设备 UDID 绑定",
                      icon="Public/ic_public_security", size=38).grid(row=0, column=0, sticky="w")
        self.chip_sign = T.chip(hdr, "待获取", "neutral")
        self.chip_sign.grid(row=0, column=1, sticky="e", padx=(T.px(8), 0))

        row = tk.Frame(c, bg=T.CARD)
        row.grid(row=1, column=0, sticky="ew", pady=(T.px(12), 0))
        b1 = T.button(row, "登录华为网页获取签名材料", self.on_sign, "accent",
                      icon="Public/ic_public_security")
        b1.pack(side="left", padx=(0, T.px(8)))
        b2 = T.button(row, "导入本地签名", self.on_import_sign, "outline",
                      icon="Public/ic_public_lock")
        b2.pack(side="left")
        self._work_buttons.extend([b1, b2])

        self.lbl_sign_info = tk.Label(c, text="正在检查本机签名材料…", font=T.font(8), bg=T.CARD,
                                      fg=T.SUBTLE, anchor="w", justify="left",
                                      wraplength=T.px(500))
        self.lbl_sign_info.grid(row=2, column=0, sticky="ew", pady=(T.px(10), 0))

    def _build_steps(self, parent) -> None:
        outer, c = T.card(parent, padx=18, pady=14, radius=18, bg=T.BG)
        outer.pack(fill="x", pady=(0, T.px(12)))
        c.columnconfigure(0, weight=1)
        hdr = tk.Frame(c, bg=T.CARD)
        hdr.grid(row=0, column=0, sticky="ew")
        hdr.columnconfigure(0, weight=1)
        T.step_header(hdr, "", "安装部署", "检测后橙色高亮未完成步骤",
                      icon="Public/ic_public_download", size=38).grid(row=0, column=0, sticky="w")
        bp = T.button(hdr, "检测手机状态", self.on_probe, "accent",
                      icon="Public/ic_public_search", size="sm")
        bp.grid(row=0, column=1, sticky="e")
        if self.active_entry is not None and not self.active_entry.supported:
            bp.configure(state="disabled")
            bp._locked = True
        self._work_buttons.append(bp)

        for i, key in enumerate(("hap", "game", "dlc")):
            outer_s, inner_s = self._make_step_panel(c, key)
            outer_s.grid(row=i + 1, column=0, sticky="ew", pady=(T.px(10), 0))
            self.step_ui[key] = {"outer": outer_s, "frame": inner_s}
            self._render_step_inner(key)

        # Progress + cancel area
        prog = tk.Frame(c, bg=T.CARD)
        prog.grid(row=4, column=0, sticky="ew", pady=(T.px(12), 0))
        prog.columnconfigure(0, weight=1)
        self.lbl_prog = tk.Label(prog, text="就绪（可点击右上角「检测手机状态」开始）",
                                 font=T.font(8), bg=T.CARD, fg=T.SUBTLE, anchor="w")
        self.lbl_prog.grid(row=0, column=0, sticky="w")
        self.lbl_pct = tk.Label(prog, text="", font=T.font(8, True), bg=T.CARD, fg=T.ACCENT)
        self.lbl_pct.grid(row=0, column=1, sticky="e")
        self.pbar = T.ProgressBar(c, height=6, bg=T.CARD)
        self.pbar.grid(row=5, column=0, sticky="ew", pady=(T.px(6), 0))
        self.btn_cancel = T.button(c, "取消当前任务", self.on_cancel_task, "danger",
                                   icon="Public/ic_public_close", size="sm")
        # shown via grid only while busy

        # Clear guidance: release bundles prebuilt HAP; local build is optional
        tip = tk.Frame(c, bg=T.CARD)
        tip.grid(row=7, column=0, sticky="ew", pady=(T.px(10), 0))
        tip.columnconfigure(0, weight=1)
        tk.Label(tip, text="Release 已内置预编译 HAP，一般直接推送即可，无需本地构建",
                 font=T.font(8), bg=T.CARD, fg=T.SUBTLE, anchor="w",
                 wraplength=T.px(235), justify="left").grid(row=0, column=0, sticky="w")
        T.button(tip, "本地构建 HAP", lambda: self.open_local_build("install"), "ghost",
                 icon="Public/ic_public_code", size="sm").grid(row=0, column=1, sticky="e",
                                                               padx=(T.px(6), 0))

    def _make_step_panel(self, parent, key: str):
        outer = tk.Canvas(parent, bg=T.CARD, highlightthickness=0, bd=0)
        inner = tk.Frame(outer, bg="#F6F9FE", padx=T.px(13), pady=T.px(11))
        outer._inner = inner
        outer.create_window(0, 0, anchor="nw", window=inner, tags="win")
        guard = {"fit": False}

        def ins() -> int:
            return max(T.px(5), int(T.px(13) * 0.34) + 2)

        def paint(_e=None):
            w, h = outer.winfo_width(), outer.winfo_height()
            if w < 10 or h < 10:
                return
            fill, line = self._step_colors(key)
            outer.delete("bg")
            T.round_rect(outer, 0, 0, w, h, T.px(13),
                         fill=fill, outline=line, width=max(1.0, T.SCALE), tags="bg")
            outer.tag_lower("bg")
            k = ins()
            outer.coords("win", k, k)
            outer.itemconfigure("win", width=max(1, w - 2 * k))

        def fit(_e=None):
            if guard["fit"]:
                return
            guard["fit"] = True
            try:
                nh = inner.winfo_reqheight() + 2 * ins() + T.px(4)
                if abs(int(float(outer.cget("height"))) - nh) > 2:
                    outer.configure(height=nh)
            finally:
                guard["fit"] = False

        outer.bind("<Configure>", paint)
        inner.bind("<Configure>", fit)
        outer.after_idle(fit)
        return outer, inner

    def _step_colors(self, key: str) -> tuple[str, str]:
        st = self.step_state.get(key)
        if st is True:
            return "#F0FBF6", "#B5E6CF"
        if st is False:
            return "#FFF9EC", "#F4C979"
        return "#F5F8FE", "#E0EAF8"

    def _render_step_inner(self, key: str) -> None:
        ui = self.step_ui.get(key)
        if not ui or not ui["frame"].winfo_exists():
            return
        for w in ui["frame"].winfo_children():
            w.destroy()
        fill, _line = self._step_colors(key)
        f = ui["frame"]
        f.configure(bg=fill)
        f.columnconfigure(1, weight=1)

        g = self.active_game
        supported = g is not None
        meta = {
            "hap": ("HAP 应用", "hdc install -r · 按当前包名自动改名重签",
                    "Public/ic_public_app", "推送 HAP", self.on_push_hap, True),
            "game": ("游戏本体", (f"{g.data_dir}/romfs.bin · 同文件自动跳过" if (g and g.data_dir)
                                  else "ROMFS 镜像 + exefs · 同文件自动跳过"),
                     "Public/ic_public_storage", "推送游戏本体", self.on_push_game, bool(g and (g.data_dir or g.slug == "botw"))),
            "dlc": ("DLC 追加内容", (f"{(g.dlc_file if g and g.dlc_file else 'dlc/aoc.bin')} · 不触碰存档"),
                    "Public/ic_public_download", "推送 DLC", self.on_push_dlc, bool(g and g.dlc_file)),
        }
        title, detail, ic_name, btn_label, cmd, enabled = meta[key]
        if not supported:
            enabled = False
            detail = "该游戏暂不支持：尚未适配运行后端与安装路径"
            if key == "hap":
                detail = "该游戏暂不支持：尚未适配该游戏的安装与运行"
        st = self.step_state.get(key)
        tile = T.icon_tile(f, ic_name, size=40, icon_size=20, bg="#FFFFFF", fg=T.ACCENT, radius=12)
        tile.configure(bg=fill)
        tile._parent_bg = fill
        tile.grid(row=0, column=0, rowspan=2, sticky="ns", padx=(0, T.px(12)))

        top = tk.Frame(f, bg=fill)
        top.grid(row=0, column=1, sticky="w", pady=(T.px(1), 0))
        tk.Label(top, text=title, font=T.font(11, True), bg=fill, fg=T.TEXT).pack(side="left")
        if not supported:
            st_label, st_tone = "暂不支持", "neutral"
        elif not enabled:
            st_label, st_tone = "路径待定", "neutral"
        elif st is True:
            st_label, st_tone = "已完成", "done_chip"
        elif st is False:
            st_label, st_tone = "未完成", "warn_chip"
        else:
            st_label, st_tone = "未检测", "info_chip"
        T.chip(top, st_label, st_tone).pack(side="left", padx=(T.px(9), 0))

        tk.Label(f, text=detail, font=T.font(8), bg=fill, fg=T.MUTED, anchor="w",
                 justify="left").grid(row=1, column=1, sticky="w", pady=(T.px(4), 0))

        btns = tk.Frame(f, bg=fill)
        btns.grid(row=0, column=2, rowspan=2, sticky="e", padx=(T.px(12), 0))
        bstyle = "accent" if (st is False or st is None) else "normal"
        if not enabled:
            bstyle = "normal"
        if key == "hap":
            T.button(btns, "选 HAP", self.on_pick_hap, "normal", size="sm").pack(side="left", padx=(0, T.px(8)))
        b = T.button(btns, btn_label, cmd, bstyle, size="sm")
        b.pack(side="left")
        b._locked = not enabled
        if not enabled:
            b.configure(state="disabled")
        self._work_buttons.append(b)
        ui["btn"] = b

        for w in f.winfo_children():
            self._recolor_canvases(w, fill)
        f.event_generate("<Configure>")

    def _recolor_canvases(self, w: tk.Misc, color: str) -> None:
        try:
            if isinstance(w, T.PillChip):
                w.configure(bg=color)
                w._redraw()
            elif isinstance(w, T.HmButton):
                w._parent_bg = color
                w.configure(bg=color)
                w._draw()
            elif isinstance(w, tk.Canvas):
                w.configure(bg=color)
        except Exception:
            pass
        for ch in w.winfo_children():
            self._recolor_canvases(ch, color)

    def _build_summary(self, parent) -> None:
        outer, c = T.card(parent, padx=18, pady=14, radius=18, bg=T.BG)
        outer.pack(fill="x", pady=(0, T.px(4)))
        c.columnconfigure(1, weight=1)
        tk.Label(c, text="安装摘要", font=T.font(11, True), bg=T.CARD, fg=T.TEXT).grid(
            row=0, column=0, columnspan=2, sticky="w")
        self.sum_vals = {}
        for i, (k, label) in enumerate([
            ("game", "当前游戏"), ("bundle", "包名"), ("device", "设备"),
            ("sign", "签名材料"), ("source", "来源格式"),
        ], start=1):
            tk.Label(c, text=label, font=T.font(9), bg=T.CARD, fg=T.SUBTLE, anchor="w").grid(
                row=i, column=0, sticky="w", pady=(T.px(8), 0))
            v = tk.Label(c, text="-", font=T.font(9, True), bg=T.CARD, fg=T.TEXT,
                         anchor="w", wraplength=T.px(230), justify="left")
            v.grid(row=i, column=1, sticky="ew", padx=(T.px(10), 0), pady=(T.px(8), 0))
            self.sum_vals[k] = v
        tk.Label(c, text="提示：同包名覆盖安装与数据推送均不会删除 files/save 存档。",
                 font=T.font(8), bg=T.CARD, fg=T.SUBTLE, anchor="w",
                 wraplength=T.px(380), justify="left").grid(
            row=6, column=0, columnspan=2, sticky="ew", pady=(T.px(10), 0))

    # ---------------- Sync & summary ----------------

    def _sync_cfg(self) -> None:
        if self.active_entry and hasattr(self, "var_bundle"):
            b = self.var_bundle.get().strip()
            if b:
                self.cfg.bundle = b
                self.game_bundles[self.active_entry.slug] = b
                self.active_entry.bundle = b
        self.cfg.bundles = dict(self.game_bundles)
        self.lib.save()

    def refresh_summary(self) -> None:
        if not hasattr(self, "sum_vals"):
            return
        e = self.active_entry
        mat, info = (None, {})
        if e and hasattr(self, "var_bundle"):
            b = self.var_bundle.get().strip() or self.cfg.bundle
            mat, info = signing.material_for(self.cfg, b, self._probe_extra.get("udid", ""))
        vals = {
            "game": f"{e.name}" if e else "-",
            "bundle": self.var_bundle.get().strip() if hasattr(self, "var_bundle") else self.cfg.bundle,
            "device": self.cfg.device or "未检测",
            "sign": ("已就绪 · " + info.get("expires", "")) if (mat and info.get("valid")) else "未就绪",
            "source": e.summary if e else "-",
        }
        for k, text in vals.items():
            self.sum_vals[k].configure(text=text)

    def _refresh_sign_state(self) -> None:
        if self.view != "install" or not hasattr(self, "chip_sign"):
            return
        self._sync_cfg()
        b = self.cfg.bundle
        udid = self._probe_extra.get("udid") or (get_udid(self.cfg) if self.cfg.device else "")
        if udid:
            self._probe_extra["udid"] = udid
        mat, info = signing.material_for(self.cfg, b, udid)
        if mat and info.get("valid"):
            T.set_chip(self.chip_sign, "签名已就绪", "success")
            self.lbl_sign_info.configure(
                text=f"来源：{info.get('source')}  ·  Profile 有效期至 {info.get('expires')}  ·  覆盖 {info.get('devices')} 台设备"
                     + (f"  ·  当前手机 UDID 已授权" if udid else ""),
                fg=T.SUCCESS)
        elif mat:
            T.set_chip(self.chip_sign, "需更新", "warn")
            probs = "；".join(info.get("problems", [])) or "材料需重新申请"
            self.lbl_sign_info.configure(text=f"当前材料不完全匹配：{probs}（可点击左侧按钮自动申请）", fg=T.WARN_TEXT)
        else:
            T.set_chip(self.chip_sign, "待获取", "neutral")
            self.lbl_sign_info.configure(
                text="本机暂无该包名的调试 Profile。点击「登录华为网页获取签名材料」自动申请（含设备 UDID 登记），或「导入本地签名」。",
                fg=T.SUBTLE)
        self.refresh_summary()
        if self.view == "install":
            self._render_step_inner("hap")

    def set_step_state(self, key: str, state: bool | None) -> None:
        self.step_state[key] = state
        self._render_step_inner(key)
        ui = self.step_ui.get(key)
        if ui and ui["outer"].winfo_exists():
            ui["outer"].event_generate("<Configure>", width=ui["outer"].winfo_width(),
                                       height=ui["outer"].winfo_height())

    # ---------------- Background worker infrastructure ----------------

    def _set_busy(self, busy: bool) -> None:
        self._busy = busy
        for b in self._work_buttons:
            try:
                if b.winfo_exists():
                    locked = getattr(b, "_locked", False)
                    b.configure(state="disabled" if (busy or locked) else "normal")
            except tk.TclError:
                pass
        if busy:
            self.btn_cancel.grid(row=6, column=0, sticky="w", pady=(T.px(8), 0))
            self.pbar.start_indeterminate()
            self.lbl_pct.configure(text="进行中")
        else:
            try:
                self.btn_cancel.grid_remove()
                self.pbar.stop()
            except tk.TclError:
                pass

    def on_cancel_task(self) -> None:
        if self._busy:
            self._cancel_event.set()
            self._log("已请求取消当前任务（正在结束子进程）…")
            self.lbl_prog.configure(text="正在取消…")

    def _run_bg(self, title: str, worker, on_done=None) -> None:
        if self._busy:
            messagebox.showinfo("任务进行中", "已有任务正在后台执行，请先完成或取消当前任务。")
            return
        import threading
        self._sync_cfg()
        self._set_busy(True)
        self._cancel_event = threading.Event()
        self._log(f"=== {title} ===")

        def progress(done: int, total: int, label: str):
            def apply():
                if total > 0:
                    frac = max(0.0, min(1.0, done / total))
                    self.pbar.set(frac)
                    self.lbl_pct.configure(text=f"{frac * 100:.0f}%  ·  {done / (1 << 20):.0f}/{total / (1 << 20):.0f} MB")
                self.lbl_prog.configure(text=label)
            self.root.after(0, apply)

        def finish(res=None, err=None):
            def apply():
                self._set_busy(False)
                if err is not None:
                    from .deploy import DeployCancelled
                    if isinstance(err, DeployCancelled):
                        self._log("任务已取消。")
                        self.lbl_prog.configure(text="已取消")
                    else:
                        self._log(f"{title}失败：{err}")
                        self.lbl_prog.configure(text=f"失败：{str(err).splitlines()[0][:60]}")
                        messagebox.showwarning(title, str(err))
                else:
                    self.lbl_prog.configure(text=f"{title}完成")
                    self.lbl_pct.configure(text="100%")
                    self.pbar.set(1.0)
                    self.refresh_summary()
                if on_done:
                    on_done(res, err)
            self.root.after(0, apply)

        def run():
            try:
                res = worker(progress, self._ui_log, self._cancel_event)
                finish(res=res)
            except Exception as e:  # noqa: BLE001 - surface to UI
                finish(err=e)

        threading.Thread(target=run, daemon=True).start()

    # ---------------- Actions: Library ----------------

    def _paths_banner_text(self) -> str:
        lib_dir = self.cfg.library_dir or "未选择（点右上角「打开文件夹（入库）」导入游戏）"
        kp = resolve_prod_keys(self.cfg)
        keys_txt = str(kp) if kp else "未设置（选目录会自动遍历子目录查找）"
        return f"游戏目录：{lib_dir}      |      prod.keys：{keys_txt}"

    def _refresh_prod_keys_ui(self) -> None:
        has_keys = resolve_prod_keys(self.cfg) is not None
        if hasattr(self, "btn_keys") and self.btn_keys.winfo_exists():
            self.btn_keys.configure(text="prod.keys ✓" if has_keys else "prod.keys")
        if hasattr(self, "lbl_dirs") and self.lbl_dirs.winfo_exists():
            if hasattr(self.lbl_dirs, "set"):
                self.lbl_dirs.set(self._paths_banner_text())

    def _auto_discover_prod_keys(self, folder: str, max_depth: int = 6) -> Path | None:
        if resolve_prod_keys(self.cfg) is not None or not folder:
            return resolve_prod_keys(self.cfg)
        hits = find_prod_keys(folder, max_depth=max_depth)
        if hits:
            remember_prod_keys(self.cfg, hits[0])
            self._log(f"在目录子目录中自动找到 prod.keys：{hits[0]}"
                      + (f"（共 {len(hits)} 个，已取最浅层）" if len(hits) > 1 else ""))
        return resolve_prod_keys(self.cfg)

    def _icon_extra_dirs(self) -> list[str]:
        """Dirs near configured paths (prod.keys etc.) searched for companion containers when an extracted folder lacks its own icon."""
        out: list[str] = []
        raw = (self.cfg.keys_dir or "").strip()
        if not raw:
            return out
        p = Path(raw)
        base = p if p.is_dir() else p.parent
        for q in (base, base.parent, base.parent.parent):
            try:
                if q and q.is_dir():
                    s = str(q)
                    if s not in out:
                        out.append(s)
            except OSError:
                pass
        return out

    def _kick_icon_extraction(self, entries: list[LibraryEntry] | None = None) -> None:
        kp = resolve_prod_keys(self.cfg)
        queued = self.lib.queue_icon_extraction(
            keys_file=kp, on_icon=self._on_icon_done, log=self._ui_log, entries=entries,
            extra_dirs=self._icon_extra_dirs())
        if queued:
            self._log(f"后台自动从游戏文件提取封面图标（{queued} 款）…")

    def _on_icon_done(self, entry: LibraryEntry) -> None:
        def apply():
            try:
                if not self.root.winfo_exists():
                    return
                if entry.icon and Path(entry.icon).is_file():
                    self._log(f"已提取游戏封面：{entry.name} → installation/icons/{Path(entry.icon).name}")
                    self.lib.save()
                    if self.view == "library":
                        self._render_cards(force=True)
            except tk.TclError:
                pass
        try:
            self.root.after(0, apply)
        except tk.TclError:
            pass

    def _choose_from_list(self, title: str, subtitle: str, labels: list[str]) -> int | None:
        dlg = tk.Toplevel(self.root)
        dlg.title(title)
        dlg.configure(bg=T.BG)
        dlg.transient(self.root)
        dlg.resizable(False, False)
        tk.Label(dlg, text=title, font=T.font(12, True), bg=T.BG, fg=T.TEXT, anchor="w").pack(
            fill="x", padx=T.px(20), pady=(T.px(16), T.px(4)))
        tk.Label(dlg, text=subtitle, font=T.font(9), bg=T.BG, fg=T.MUTED, anchor="w",
                 wraplength=T.px(560), justify="left").pack(fill="x", padx=T.px(20), pady=(0, T.px(10)))
        lb = tk.Listbox(dlg, selectmode="browse", activestyle="none", font=T.font(9),
                        bg="#FFFFFF", fg=T.TEXT, relief="flat", bd=0, highlightthickness=1,
                        highlightbackground=T.BORDER, highlightcolor=T.ACCENT,
                        selectbackground=T.ACCENT_SOFT, selectforeground=T.EMPH_BLUE,
                        height=min(max(1, len(labels)), 8), width=76)
        for s in labels:
            lb.insert("end", s)
        lb.selection_set(0)
        lb.pack(fill="x", padx=T.px(20), pady=(0, T.px(14)))
        res: dict[str, int | None] = {"idx": None}
        bar = tk.Frame(dlg, bg=T.BG)
        bar.pack(fill="x", padx=T.px(20), pady=(0, T.px(16)))

        def ok(_e=None):
            sel = lb.curselection()
            res["idx"] = int(sel[0]) if sel else None
            dlg.destroy()

        T.button(bar, "取消", dlg.destroy, "normal").pack(side="right")
        T.button(bar, "确定", ok, "accent").pack(side="right", padx=(0, T.px(8)))
        lb.bind("<Double-Button-1>", ok)
        dlg.protocol("WM_DELETE_WINDOW", dlg.destroy)
        dlg.grab_set()
        self.root.wait_window(dlg)
        return res["idx"]

    def on_open_folder(self) -> None:
        p = filedialog.askdirectory(title="选择放游戏的文件夹（自动扫描并入库）",
                                    initialdir=self.cfg.library_dir or None)
        if not p:
            return
        self.cfg.library_dir = p
        self.cfg.source_dir = p
        kp = self._auto_discover_prod_keys(p)
        touched, stats = self.lib.add_folder(p, keys_file=kp, on_icon=self._on_icon_done,
                                             log=self._ui_log, extra_dirs=self._icon_extra_dirs())
        self._log(
            f"自动扫描入库：{p} -> 识别 {stats['items']} 个来源，本次新增 {stats['new']} 款"
            f"（其中暂不支持 {stats.get('unsupported_new', 0)} 款），累计入库 {len(self.lib.entries)} 款")
        for note in stats["notes"]:
            self._log(f"提示: {note}")
        if touched:
            self.selected_slug = touched[0].slug
        self._refresh_prod_keys_ui()
        self._grid_sig = None
        self._render_cards(force=True)
        self.cfg.save(self.config_path)
        if not touched:
            messagebox.showinfo("未发现可入库的游戏",
                                "该文件夹中没有识别到游戏。\n"
                                "支持：已解压目录（exefs/ + romfs/）与 NSP / NSZ / XCI / XCZ / NUP 文件。\n\n"
                                + "\n".join(stats["notes"][:3]))

    def _auto_scan_library(self, silent: bool = True) -> None:
        """Auto-scan the saved game directory in the background and merge anything new.

        Runs silently on startup; supported and unsupported games are both imported.
        """
        folder = (self.cfg.library_dir or "").strip()
        if not folder or not Path(folder).is_dir():
            return
        import threading

        def work():
            try:
                res = scan_source(folder)
            except Exception:
                return

            def apply():
                try:
                    if not self.root.winfo_exists():
                        return
                except tk.TclError:
                    return
                if self._busy:
                    # a task is running; retry shortly
                    self.root.after(1500, lambda: self._auto_scan_library(silent=True))
                    return
                before_entries = len(self.lib.entries)
                before_sources = sum(len(e.sources) for e in self.lib.entries.values())
                kp = self._auto_discover_prod_keys(folder)
                touched, stats = self.lib.merge_result(
                    res, keys_file=kp, on_icon=self._on_icon_done, log=self._ui_log,
                    extra_dirs=self._icon_extra_dirs())
                changed = (len(self.lib.entries) != before_entries
                           or sum(len(e.sources) for e in self.lib.entries.values()) != before_sources)
                if changed:
                    new_n = len(self.lib.entries) - before_entries
                    self._log(
                        f"自动扫描游戏目录：{folder} -> 新增 {new_n} 款"
                        f"（其中暂不支持 {stats.get('unsupported_new', 0)} 款），累计入库 {len(self.lib.entries)} 款")
                    for note in stats["notes"]:
                        self._log(f"提示: {note}")
                    if self.view == "library":
                        self._grid_sig = None
                        self._render_cards(force=True)
                else:
                    # still pick up any newly cached icons
                    self.lib.sync_cached_icons()

            try:
                self.root.after(0, apply)
            except tk.TclError:
                pass

        threading.Thread(target=work, name="nx2m-auto-scan", daemon=True).start()

    def on_remove_selected(self) -> None:
        if not self.selected_slug or self.selected_slug not in self.lib.entries:
            if self.lib.entries:
                self.selected_slug = self.lib.ordered()[0].slug
            else:
                return
        self.on_remove_game(self.selected_slug)

    def on_remove_game(self, slug: str) -> None:
        e = self.lib.entries.get(slug)
        if not e:
            return
        if not messagebox.askyesno("移出游戏库（出库）",
                                   f"确定把「{e.name}」移出游戏库吗？\n（只移出列表记录，不会删除电脑或手机上的游戏文件与存档）"):
            return
        self.lib.remove(slug)
        self._log(f"出库：{e.name} 已移出游戏库")
        if self.selected_slug == slug:
            self.selected_slug = next(iter(self.lib.entries), "")
        self._grid_sig = None
        self._render_cards(force=True)

    def _apply_prod_keys(self, kp: Path) -> None:
        kp = remember_prod_keys(self.cfg, kp)
        self.cfg.save(self.config_path)
        self._refresh_prod_keys_ui()
        self._log(f"已设置 prod.keys（原地引用，不复制）：{kp}")
        before = {e.slug: (e.icon and Path(e.icon).is_file()) for e in self.lib.entries.values()}
        self._kick_icon_extraction()
        if kp.is_file():
            # kick folder/imported entries that had no icon yet; report completion via _on_icon_done
            missing = [e for e in self.lib.entries.values() if not before.get(e.slug)]
            if not missing:
                self._log("库内游戏均已有本地封面图标。")

    # ---------------- View 3: Local HAP build ----------------

    def open_local_build(self, from_view: str = "install") -> None:
        if self._busy:
            messagebox.showinfo("请稍候", "当前有安装/推送任务正在执行，请等待完成或先取消。")
            return
        if not self.active_entry or self.active_entry.slug not in self.lib.entries:
            messagebox.showinfo("请先选择游戏", "本地构建需先进入某一款游戏的安装页，再为该游戏构建对应的 HAP。")
            return
        if not self.active_entry.supported:
            messagebox.showinfo("暂不支持", f"「{self.active_entry.name}」尚未适配 NX2Maleoon，暂不能本地构建 HAP。")
            return
        # Local build is always scoped to the game whose page the user is in.
        self._build_from = "install"
        self.build_game_slug = self.active_entry.slug
        self.build_mode = getattr(self, "build_mode", "pack") or "pack"
        self.build_sign_mode = getattr(self, "build_sign_mode", "later") or "later"
        self.build_proj_dirs = getattr(self, "build_proj_dirs", {}) or {}
        prof = local_build.profile_for(self.build_game_slug)
        self.build_proj_dirs.setdefault(self.build_game_slug, prof.project_dir)

        self.var_build_bundle = tk.StringVar(value=self.cfg.bundle or self._suggest_build_bundle(self.build_game_slug))
        self.var_build_exefs = tk.StringVar(value=local_build.exefs_for_entry(self.lib.entries.get(self.build_game_slug)))
        self.var_build_proj = tk.StringVar(value=self.build_proj_dirs[self.build_game_slug])
        self.var_deveco = tk.StringVar(value=local_build.find_deveco_root(self.cfg.deveco_root))
        self.var_build_push = tk.BooleanVar(value=bool(getattr(self.cfg, "build_and_push", True)))

        self.view = "build"
        body = self._make_scroll_body()
        self._build_local_build_page(body)
        self._log(f"进入 {self.active_entry.name} 的本地构建页（Release 已预置预编译 HAP，一般无需本地构建）")

    def _suggest_build_bundle(self, slug: str) -> str:
        spec = BY_SLUG.get(slug)
        return self.cfg.bundles.get(slug) or (spec.default_bundle if spec else DEFAULT_BUNDLE)

    def close_local_build(self) -> None:
        try:
            self.cfg.deveco_root = self.var_deveco.get().strip()
            self.cfg.save(self.config_path)
        except Exception:
            pass
        if self.active_entry and self.active_entry.slug in self.lib.entries:
            self.open_game(self.active_entry.slug)
        else:
            self.show_library()

    def _build_local_build_page(self, body: tk.Frame) -> None:
        e = self.active_entry
        prof = local_build.profile_for(self.build_game_slug)
        top = tk.Frame(body, bg=T.BG)
        top.pack(fill="x", padx=T.px(24), pady=(T.px(0), T.px(12)))
        T.button(top, "返回安装", self.close_local_build, "outline",
                 icon="Public/ic_public_back", size="md").pack(side="left", anchor="center", padx=(0, T.px(14)))
        # Build page logo reuses the game's extracted icon (fallback to game badge)
        if e and e.icon and Path(e.icon).is_file():
            T.app_icon_badge(top, e.icon, size=48, radius=13, bg=T.BG).pack(
                side="left", anchor="center", padx=(0, T.px(12)))
        else:
            T.gradient_icon_badge(top, GAME_BADGE_ICON.get(e.slug, "Public/ic_public_app") if e else "Public/ic_public_app",
                                  pair=GAME_BADGE_PAIR.get(e.slug) if e else None,
                                  seed=e.title_id if e else "",
                                  size=48, icon_size=24, radius=13, bg=T.BG).pack(
                side="left", anchor="center", padx=(0, T.px(12)))
        ttl = tk.Frame(top, bg=T.BG)
        ttl.pack(side="left", anchor="center")
        tk.Label(ttl, text=f"本地构建 HAP · {e.name if e else ''}", font=T.font(16, True),
                 bg=T.BG, fg=T.TEXT, anchor="w").pack(anchor="w")
        state_short = "档案已接入" if prof.integration_ready else "专属脚本后续填入"
        tk.Label(ttl, text=f"backend = {prof.backend_name} · {state_short} · Release 已内置预编译 HAP，一般无需本地构建",
                 font=T.font(8), bg=T.BG, fg=T.MUTED, anchor="w").pack(anchor="w", pady=(T.px(3), 0))
        T.button(top, "用预编译 HAP 去安装", self.close_local_build, "soft",
                 icon="Public/ic_public_download").pack(side="right")

        notice = T.notice_box(
            body,
            "一般玩家不需要本地构建：Release 发布时已附带编译好的 HAP，回到安装页直接「推送 HAP」即可。"
            "只有当你修改了运行时代码、想自行编译原生库，或手头没有预编译包时，才需要本地构建。",
            kind="info")
        notice.pack(fill="x", padx=T.px(24), pady=(0, T.px(12)))

        cols = tk.Frame(body, bg=T.BG)
        cols.pack(fill="x", padx=T.px(24), pady=(0, T.px(12)))
        cols.columnconfigure(0, weight=50, uniform="bcol")
        cols.columnconfigure(1, weight=50, uniform="bcol")
        left = tk.Frame(cols, bg=T.BG)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, T.px(8)))
        left.columnconfigure(0, weight=1)
        right = tk.Frame(cols, bg=T.BG)
        right.grid(row=0, column=1, sticky="nsew", padx=(T.px(8), 0))
        right.columnconfigure(0, weight=1)

        # ================= Left: 工具检查 -> 材料检查 -> 链路与产物 =================
        # ---- Left 1: build toolchain check ----
        o, c = T.card(left, padx=18, pady=14, radius=18, bg=T.BG)
        o.pack(fill="x", pady=(0, T.px(12)))
        c.columnconfigure(0, weight=1)
        hdr = tk.Frame(c, bg=T.CARD)
        hdr.grid(row=0, column=0, sticky="ew")
        hdr.columnconfigure(0, weight=1)
        T.step_header(hdr, "", "构建工具检查", "所有游戏共用的本地编译/打包工具逐项体检",
                      icon="Public/ic_public_ok", size=38).grid(row=0, column=0, sticky="w")
        T.button(hdr, "刷新", self.refresh_build_audit, "normal",
                 icon="Public/ic_public_refresh", size="sm").grid(row=0, column=1, sticky="e")

        drow = tk.Frame(c, bg=T.CARD)
        drow.grid(row=1, column=0, sticky="ew", pady=(T.px(12), 0))
        tk.Label(drow, text="DevEco", font=T.font(9), bg=T.CARD, fg=T.MUTED).pack(side="left", padx=(0, T.px(8)))
        drf = T.RoundedField(drow, self.var_deveco, width=28)
        drf.pack(side="left", fill="x", expand=True)
        drf.entry.bind("<FocusOut>", lambda _e: self.refresh_build_audit(), add="+")
        T.button(drow, "浏览", lambda: self._pick_dir_into(self.var_deveco, self.refresh_build_audit),
                 "normal", size="sm").pack(side="left", padx=(T.px(6), 0))

        self.build_tools_summary = T.notice_box(c, "正在检查本机构建工具…", kind="info", bg_parent=T.CARD)
        self.build_tools_summary.grid(row=2, column=0, sticky="ew", pady=(T.px(10), 0))
        self.build_tools_rows = tk.Frame(c, bg=T.CARD)
        self.build_tools_rows.grid(row=3, column=0, sticky="ew")

        # ---- Left 2: per-game project & material check ----
        o, c = T.card(left, padx=18, pady=14, radius=18, bg=T.BG)
        o.pack(fill="x", pady=(0, T.px(12)))
        c.columnconfigure(0, weight=1)
        T.step_header(c, "", "当前游戏的材料检查", "随当前游戏、构建模式、包名与签名方式联动更新",
                      icon="Public/ic_public_folder", size=38).grid(row=0, column=0, sticky="w")
        self.build_game_rows = tk.Frame(c, bg=T.CARD)
        self.build_game_rows.grid(row=1, column=0, sticky="ew", pady=(T.px(12), 0))

        # ---- Left 3: build pipeline & artifacts ----
        o, c = T.card(left, padx=18, pady=14, radius=18, bg=T.BG)
        o.pack(fill="x", pady=(0, T.px(4)))
        c.columnconfigure(0, weight=1)
        T.step_header(c, "", "构建链路与产物", "对应官方构建脚本的四个阶段（执行器后续接入）",
                      icon="Public/ic_public_cards", size=38).grid(row=0, column=0, sticky="w")
        steps = [
            ("1", "运行时编译（按模式）", "build_ohos_runtime.ps1 → libmain.so（输出 work/botwrecomp-ohos/）"),
            ("2", "游戏库重编（完整模式）", "build_gamelib_ohos.ps1 -Exefs … → botwgame.so 与 .id"),
            ("3", "组装 HAP 与签名", "汇总 libmain.so / botwgame.so / SDL3 / shaderc / libc++，ohpm install + hvigor assembleHap"),
            ("4", "包内容白名单审计", "仅允许运行库与 ArkTS 资源，绝不打入游戏数据或存档；产物在工程 artifacts/release/<Tag>/"),
        ]
        for i, (num, st, sd) in enumerate(steps, start=1):
            row = tk.Frame(c, bg=T.CARD)
            row.grid(row=i, column=0, sticky="ew", pady=(T.px(10), 0))
            T.chip(row, num, "accent").pack(side="left", anchor="n", padx=(0, T.px(10)))
            col = tk.Frame(row, bg=T.CARD)
            col.pack(side="left", fill="x", expand=True)
            tk.Label(col, text=st, font=T.font(9, True), bg=T.CARD, fg=T.TEXT, anchor="w").pack(fill="x")
            tk.Label(col, text=sd, font=T.font(8), bg=T.CARD, fg=T.MUTED, anchor="w",
                     wraplength=T.px(450), justify="left").pack(fill="x", pady=(T.px(2), 0))

        # ================= Right: 构建范围 -> 包名与签名 -> 执行 =================
        # ---- Right 1: build depth & project paths ----
        o, c = T.card(right, padx=18, pady=14, radius=18, bg=T.BG)
        o.pack(fill="x", pady=(0, T.px(12)))
        c.columnconfigure(0, weight=1)
        T.step_header(c, "", "构建范围与工程", "选择编译深度：仅打包最快，重编游戏库最慢",
                      icon="Public/ic_public_code", size=38).grid(row=0, column=0, sticky="w")
        mrow = tk.Frame(c, bg=T.CARD)
        mrow.grid(row=1, column=0, sticky="w", pady=(T.px(12), 0))
        self._build_mode_btns = {}
        for key, label in (("pack", "仅打包壳层（快）"), ("runtime", "重编运行时"), ("full", "完整重编")):
            b = T.button(mrow, label, lambda k=key: self._on_build_mode_switch(k),
                         "accent" if self.build_mode == key else "normal", size="sm")
            b.pack(side="left", padx=(0, T.px(8)))
            self._build_mode_btns[key] = b
        self.build_mode_desc = T.notice_box(c, local_build.MODE_DESCRIPTIONS[self.build_mode],
                                           kind="info", bg_parent=T.CARD)
        self.build_mode_desc.grid(row=2, column=0, sticky="ew", pady=(T.px(10), 0))

        prow = tk.Frame(c, bg=T.CARD)
        prow.grid(row=3, column=0, sticky="ew", pady=(T.px(10), 0))
        tk.Label(prow, text="工程目录", font=T.font(9), bg=T.CARD, fg=T.MUTED).pack(side="left", padx=(0, T.px(8)))
        prf = T.RoundedField(prow, self.var_build_proj, width=24)
        prf.pack(side="left", fill="x", expand=True)
        prf.entry.bind("<FocusOut>", lambda _e: self._sync_proj_and_audit(), add="+")
        T.button(prow, "浏览", lambda: self._pick_dir_into(self.var_build_proj, self._sync_proj_and_audit),
                 "normal", size="sm").pack(side="left", padx=(T.px(6), 0))

        self.build_exefs_wrap = tk.Frame(c, bg=T.CARD)
        self.build_exefs_wrap.grid(row=4, column=0, sticky="ew", pady=(T.px(8), 0))
        tk.Label(self.build_exefs_wrap, text="exefs", font=T.font(9), bg=T.CARD, fg=T.MUTED).pack(
            side="left", padx=(0, T.px(8)))
        erf = T.RoundedField(self.build_exefs_wrap, self.var_build_exefs, width=24)
        erf.pack(side="left", fill="x", expand=True)
        erf.entry.bind("<FocusOut>", lambda _e: self.refresh_build_audit(), add="+")
        T.button(self.build_exefs_wrap, "浏览",
                 lambda: self._pick_dir_into(self.var_build_exefs, self.refresh_build_audit),
                 "normal", size="sm").pack(side="left", padx=(T.px(6), 0))
        T.button(self.build_exefs_wrap, "自动", self._auto_build_exefs, "ghost", size="sm").pack(
            side="left", padx=(T.px(4), 0))
        self.lbl_build_prof_note = tk.Label(c, text="", font=T.font(8), bg=T.CARD, fg=T.SUBTLE,
                                            anchor="w", justify="left", wraplength=T.px(450))
        self.lbl_build_prof_note.grid(row=5, column=0, sticky="ew", pady=(T.px(8), 0))

        # ---- Right 2: bundle & signing ----
        o, c = T.card(right, padx=18, pady=14, radius=18, bg=T.BG)
        o.pack(fill="x", pady=(0, T.px(12)))
        c.columnconfigure(0, weight=1)
        T.step_header(c, "", "包名与签名", "决定本次构建产物的包名与是否内嵌调试签名",
                      icon="Public/ic_public_lock", size=38).grid(row=0, column=0, sticky="w")
        brow = tk.Frame(c, bg=T.CARD)
        brow.grid(row=1, column=0, sticky="ew", pady=(T.px(12), 0))
        brf = T.RoundedField(brow, self.var_build_bundle, width=24, mono_font=True)
        brf.pack(side="left", fill="x", expand=True)
        brf.entry.bind("<FocusOut>", lambda _e: self.refresh_build_audit(), add="+")
        T.button(brow, "随机", self._random_build_bundle, "normal", size="sm").pack(
            side="left", padx=(T.px(6), 0))
        T.button(brow, "当前", self._use_current_bundle_for_build, "ghost", size="sm").pack(
            side="left", padx=(T.px(4), 0))

        srow = tk.Frame(c, bg=T.CARD)
        srow.grid(row=2, column=0, sticky="w", pady=(T.px(10), 0))
        self._build_sign_btns = {}
        for key, label in (("sign", "内嵌调试签名"), ("later", "暂不签名（推送时重签）")):
            b = T.button(srow, label, lambda k=key: self._on_build_sign_switch(k),
                         "soft" if self.build_sign_mode == key else "normal", size="sm")
            b.pack(side="left", padx=(0, T.px(8)))
            self._build_sign_btns[key] = b
        self.lbl_build_sign_hint = tk.Label(c, text="", font=T.font(8), bg=T.CARD, fg=T.MUTED,
                                            anchor="w", justify="left", wraplength=T.px(450))
        self.lbl_build_sign_hint.grid(row=3, column=0, sticky="ew", pady=(T.px(8), 0))

        # ---- Right 3: execute & result (with 构建并推送 checkbox) ----
        o, c = T.card(right, padx=18, pady=14, radius=18, bg=T.BG)
        o.pack(fill="x", pady=(0, T.px(4)))
        c.columnconfigure(0, weight=1)
        T.step_header(c, "", "执行与使用构建产物", "支持构建完成后直接推送安装（执行器后续接入）",
                      icon="Public/ic_public_play", size=38).grid(row=0, column=0, sticky="w")
        self.lbl_build_status = tk.Label(
            c, text="尚未开始构建（当前版本提供构建配置、工具体检与已有 HAP 安装闭环）",
            font=T.font(8), bg=T.CARD, fg=T.SUBTLE, anchor="w", wraplength=T.px(450), justify="left")
        self.lbl_build_status.grid(row=1, column=0, sticky="ew", pady=(T.px(10), 0))
        self.build_pbar = T.ProgressBar(c, height=6, bg=T.CARD)
        self.build_pbar.grid(row=2, column=0, sticky="ew", pady=(T.px(8), T.px(10)))

        srow2 = tk.Frame(c, bg=T.CARD)
        srow2.grid(row=3, column=0, sticky="w")
        T.button(srow2, "开始本地构建", self.on_start_local_build, "accent",
                 icon="Public/ic_public_code", size="lg").pack(side="left")
        T.CheckBox(srow2, "构建并推送", self.var_build_push,
                   command=self._on_build_push_toggle, bg=T.CARD).pack(
            side="left", padx=(T.px(16), 0), anchor="center")
        self.lbl_build_push_hint = tk.Label(c, text="", font=T.font(8), bg=T.CARD, fg=T.MUTED,
                                            anchor="w", justify="left", wraplength=T.px(450))
        self.lbl_build_push_hint.grid(row=4, column=0, sticky="ew", pady=(T.px(6), 0))

        brow2 = tk.Frame(c, bg=T.CARD)
        brow2.grid(row=5, column=0, sticky="ew", pady=(T.px(8), 0))
        T.button(brow2, "选已有 HAP 去安装", self.on_pick_built_hap_to_install, "outline",
                 icon="Public/ic_public_folder", size="sm").pack(side="left", padx=(0, T.px(8)))
        haps = local_build.find_existing_built_haps()
        if haps:
            T.button(brow2, "用最近构建产物", self.on_use_latest_built_hap, "soft",
                     icon="Public/ic_public_arrow_right", size="sm").pack(side="left")

        self._sync_build_static_texts()
        self._on_build_push_toggle(save=False)
        self.refresh_build_audit()

    def _fill_audit_rows(self, container: tk.Frame, items: list[dict]) -> None:
        for w in container.winfo_children():
            w.destroy()
        tone_map = {
            "ok": ("就绪", "done_chip"), "miss": ("缺失", "warn_chip"),
            "todo": ("待接入", "neutral"), "info": ("说明", "info_chip"),
        }
        for it in items:
            row = tk.Frame(container, bg=T.CARD)
            row.pack(fill="x", pady=(0, T.px(7)))
            head = tk.Frame(row, bg=T.CARD)
            head.pack(fill="x")
            st_txt, st_tone = tone_map.get(it["status"], ("检查", "neutral"))
            ch = T.chip(head, st_txt, st_tone)
            ch.pack(side="right")
            ch.configure(bg=T.CARD)
            tk.Label(head, text=it["label"], font=T.font(9, True), bg=T.CARD, fg=T.TEXT,
                     anchor="w").pack(side="left")
            tk.Label(row, text=it["detail"], font=T.font(8), bg=T.CARD, fg=T.SUBTLE,
                     anchor="w", justify="left", wraplength=T.px(430)).pack(fill="x", pady=(T.px(2), 0))

    def _sync_build_static_texts(self) -> None:
        slug = self.build_game_slug
        prof = local_build.profile_for(slug)
        spec = BY_SLUG.get(slug)
        state_txt = "构建档案已接入（可检查工程与运行库）" if prof.integration_ready else "独立构建脚本/工程清单后续填入（当前可体检通用工具链）"
        if hasattr(self, "lbl_build_prof_note") and self.lbl_build_prof_note.winfo_exists():
            self.lbl_build_prof_note.configure(text=f"当前游戏档案：{prof.notes}")
        for k, b in self._build_mode_btns.items():
            b.configure(style="accent" if k == self.build_mode else "normal")
        for k, b in self._build_sign_btns.items():
            b.configure(style="soft" if k == self.build_sign_mode else "normal")
        if self.build_mode == "full":
            self.build_exefs_wrap.grid()
        else:
            self.build_exefs_wrap.grid_remove()
        if self.build_sign_mode == "later":
            self.lbl_build_sign_hint.configure(
                text="推荐：构建产物不带签名也能先编译验证；推送安装时安装器会按「安装页当前包名」自动改名重签。")
        else:
            self.lbl_build_sign_hint.configure(
                text="内嵌签名要求本机存在与上方包名完全一致的调试 Profile（且覆盖目标手机 UDID）；否则建议选右侧「暂不签名」。")

    def _on_build_mode_switch(self, mode: str) -> None:
        self.build_mode = mode
        self.build_mode_desc.set(local_build.MODE_DESCRIPTIONS[mode])
        self._sync_build_static_texts()
        self.refresh_build_audit()

    def _on_build_sign_switch(mode: str) -> None:
        self.build_sign_mode = mode
        self._sync_build_static_texts()
        self.refresh_build_audit()

    def _on_build_push_toggle(self, save: bool = True) -> None:
        on = bool(self.var_build_push.get())
        self.cfg.build_and_push = on
        if save:
            try:
                self.cfg.save(self.config_path)
            except Exception:
                pass
        if hasattr(self, "lbl_build_push_hint") and self.lbl_build_push_hint.winfo_exists():
            self.lbl_build_push_hint.configure(
                text=("已勾选「构建并推送」：构建成功后自动把产物 HAP 推送到当前手机安装"
                      "（若未内嵌签名或需匹配安装页包名，推送时自动改名重签）。" if on
                      else "未勾选「构建并推送」：仅生成 HAP 文件，之后可在安装页手动推送或选「选已有 HAP 去安装」。"),
                fg=T.MUTED)

    def _random_build_bundle(self) -> None:
        self.var_build_bundle.set(randomize_bundle(self.var_build_bundle.get().strip() or DEFAULT_BUNDLE))
        self.refresh_build_audit()

    def _use_current_bundle_for_build(self) -> None:
        self.var_build_bundle.set(self.cfg.bundle or DEFAULT_BUNDLE)
        self.refresh_build_audit()

    def _auto_build_exefs(self) -> None:
        p = local_build.exefs_for_entry(self.lib.entries.get(self.build_game_slug))
        self.var_build_exefs.set(p)
        if p:
            self._log(f"自动找到 {self.build_game_slug} 的 exefs：{p}")
        else:
            messagebox.showinfo("未自动找到 exefs", "库中该游戏暂无包含 main 的已解压 exefs 目录，请手动「浏览」选择。")
        self.refresh_build_audit()

    def _pick_dir_into(self, var: tk.StringVar, after_cb) -> None:
        p = filedialog.askdirectory(initialdir=var.get() or None)
        if p:
            var.set(p)
            after_cb()

    def _sync_proj_and_audit(self) -> None:
        self.build_proj_dirs[self.build_game_slug] = self.var_build_proj.get().strip()
        self.refresh_build_audit()

    def refresh_build_audit(self) -> None:
        if self.view != "build" or not hasattr(self, "build_tools_rows"):
            return
        try:
            if not self.build_tools_rows.winfo_exists():
                return
        except tk.TclError:
            return
        self.cfg.deveco_root = self.var_deveco.get().strip()
        self.build_proj_dirs[self.build_game_slug] = self.var_build_proj.get().strip()
        tools, ok_n, total = local_build.audit_build_tools(self.cfg.deveco_root)
        miss = [t["label"] for t in tools if t["status"] == "miss"]
        self.build_tools_summary.set(
            f"工具链检查通过 {ok_n} / {total} 项（全部就绪，可以本地编译打包）" if not miss
            else f"工具链检查通过 {ok_n} / {total} 项，缺 {len(miss)} 项：{'、'.join(miss)}（详见下方橙色项）")
        udid = self._probe_extra.get("udid", "") or ""
        gitems = local_build.audit_game_build(
            self.cfg, self.build_game_slug, self.var_build_proj.get().strip(), self.build_mode,
            self.var_build_exefs.get().strip(), self.var_build_bundle.get().strip(),
            self.build_sign_mode, udid=udid)
        self._fill_audit_rows(self.build_tools_rows, tools)
        self._fill_audit_rows(self.build_game_rows, gitems)

    def _go_install_with_hap(self, hap_path: Path) -> None:
        self.cfg.hap_path = str(hap_path)
        self.cfg.save(self.config_path)
        self._log(f"已指定本地 HAP 源文件：{hap_path}（安装页推送 HAP 时将按当前包名自动改名重签）")
        slug = self.active_entry.slug if self.active_entry else self.build_game_slug
        if slug not in self.lib.entries:
            self.show_library()
            return
        self.open_game(slug)
        self._log(f"已就绪：进入 {self.active_entry.name} 安装页，源 HAP = {Path(self.cfg.hap_path).name}，点击「推送 HAP」即可")

    def on_pick_built_hap_to_install(self) -> None:
        haps = local_build.find_existing_built_haps()
        init = str(haps[0].parent) if haps else str(local_build.BACKEND_DIR / "artifacts" / "release")
        p = filedialog.askopenfilename(
            title="选择本地已有 / 已构建的 HAP 文件", initialdir=init if Path(init).is_dir() else None,
            filetypes=[("HarmonyOS HAP 安装包", "*.hap"), ("所有文件", "*.*")])
        if p:
            self._go_install_with_hap(Path(p))

    def on_use_latest_built_hap(self) -> None:
        haps = local_build.find_existing_built_haps()
        if haps:
            self._go_install_with_hap(haps[0])

    def on_start_local_build(self) -> None:
        self.refresh_build_audit()
        self._on_build_push_toggle(save=False)
        tools, ok_n, total = local_build.audit_build_tools(self.var_deveco.get().strip())
        miss = [t for t in tools if t["status"] == "miss"]
        self.cfg.deveco_root = self.var_deveco.get().strip()
        self.cfg.build_and_push = bool(self.var_build_push.get())
        self.cfg.save(self.config_path)
        if miss:
            lines = [f"· {m['label']}" for m in miss]
            messagebox.showwarning(
                "构建工具尚未就绪",
                f"本次体检发现 {len(miss)} / {total} 项构建工具缺失：\n\n" + "\n".join(lines) +
                "\n\n请安装 DevEco Studio（含 Native SDK / CMake）或修正左侧「DevEco」根目录后点「刷新」体检。\n"
                "日常安装无需本地构建：Release 已内置预编译 HAP，返回后直接推送即可。")
            self.lbl_build_status.configure(text=f"工具体检未通过：缺 {len(miss)} 项工具，详见上方提示与左侧橙色项", fg=T.WARN_TEXT)
            return
        push_note = ("已勾选「构建并推送」：执行器接入后，构建成功将自动把产物推送到手机安装。\n\n"
                     if self.var_build_push.get() else
                     "未勾选「构建并推送」：执行器接入后将仅生成 HAP 文件。\n\n")
        messagebox.showinfo(
            "工具链已就绪",
            f"构建工具检查全部通过（{ok_n}/{total}）！\n\n" + push_note +
            "当前游戏的构建命令执行器将在后续版本接入。现在就可以：返回使用 Release 预编译 HAP 安装，"
            "或点下方「选已有 HAP 去安装」使用本机已有构建产物。")
        self.lbl_build_status.configure(
            text=f"工具体检全部通过（{ok_n}/{total}）；构建并推送={'开启' if self.var_build_push.get() else '关闭'}，命令执行器待接入",
            fg=T.SUCCESS)

    def on_pick_keys(self) -> None:
        choice = messagebox.askyesnocancel(
            "选择 prod.keys",
            "选择方式：\n\n"
            "· 「是」：选择一个目录，自动遍历它及所有子目录查找 prod.keys\n"
            "· 「否」：直接指定 prod.keys 文件\n\n"
            "（prod.keys 只在本机原地读取，不会复制或上传；压缩包解包与封面提取都会使用它）")
        if choice is None:
            return
        init_dir = self.cfg.keys_dir or self.cfg.library_dir or None
        if choice:
            d = filedialog.askdirectory(
                title="选择目录（自动递归遍历所有子目录查找 prod.keys）", initialdir=init_dir)
            if not d:
                return
            hits = find_prod_keys(d)
            self._log(f"遍历目录及子目录查找 prod.keys：{d} → 找到 {len(hits)} 个")
            if not hits:
                messagebox.showwarning(
                    "未找到 prod.keys",
                    f"在所选目录及其所有子目录（最多 8 层）内没有找到 prod.keys：\n{d}\n\n"
                    "也可以重新点「选择 prod.keys」后选「否」直接指定文件。")
                return
            if len(hits) == 1:
                kp = hits[0]
            else:
                root_p = Path(d).resolve()
                labels = []
                for h in hits:
                    try:
                        rel = str(h.relative_to(root_p))
                    except ValueError:
                        rel = h.name
                    labels.append(f"{rel}    （{h.parent}）")
                idx = self._choose_from_list(
                    "选择 prod.keys", f"在该目录及子目录下共找到 {len(hits)} 个 prod.keys，请选择：", labels)
                if idx is None:
                    return
                kp = hits[idx]
        else:
            f = filedialog.askopenfilename(
                title="选择 prod.keys 文件", initialdir=init_dir,
                filetypes=[("prod.keys 密钥文件", "prod.keys *.keys"), ("所有文件", "*.*")])
            if not f:
                return
            kp = Path(f)
        self._apply_prod_keys(kp)

    def on_show_supported(self) -> None:
        lines = [f"{g.name}  [{g.title_id}]  {g.backend}  · {g.status}  · {'/'.join(g.containers)}"
                 for g in SUPPORTED_GAMES]
        messagebox.showinfo("支持游戏列表",
                            "\n".join(lines) + "\n\n新增游戏请在 games.py 注册 titleID 与构建 ID。")

    # ---------------- Actions: Install ----------------

    def on_detect(self) -> None:
        self._sync_cfg()

        def work(progress, log, cancel):
            ok, info = detect_device(self.cfg)
            if not ok:
                raise RuntimeError(info)
            self.cfg.device = info
            model = get_model(self.cfg)
            udid = get_udid(self.cfg)
            from .hdc import get_free_space
            free = get_free_space(self.cfg)
            return {"device": info, "model": model, "udid": udid, "free": free}

        def done(res, err):
            if res and not err:
                self.cfg.device = res["device"]
                self._probe_extra.update(model=res["model"], udid=res["udid"])
                T.set_chip(self.chip_dev, res["device"], "success")
                self._sync_banner_chip(f"设备 {res['device']}", "success")
                self.dev_tiles["model"].set_value(res["model"] or "已连接")
                self.dev_tiles["sn"].set_value(res["device"], T.SUCCESS)
                if res.get("free"):
                    self.dev_tiles["free"].set_value(f"{res['free'] / (1 << 30):.1f} GB")
                self._refresh_sign_state()
                self._log(f"设备已连接：{res['device']} · {res['model']} · UDID {res['udid'][:12]}…")

        self._run_bg("检测设备", work, done)

    def on_probe(self) -> None:
        if self.active_entry is not None and not self.active_entry.supported:
            messagebox.showinfo("暂不支持",
                                f"「{self.active_entry.name}」尚未适配 NX2Maleoon，无法检测其手机构建状态。")
            return
        self._sync_cfg()
        bundle = self.cfg.bundle

        def work(progress, log, cancel):
            cfg_tmp = self.cfg
            cfg_tmp.bundle = bundle
            log(f"正在检测 {bundle} 在手机上的安装状态…")
            return probe_device(cfg_tmp, self.active_game)

        def done(res, err):
            if err or not res:
                return
            self._probe_extra.update({k: res.get(k) for k in ("model", "udid") if res.get(k)})
            if res.get("device"):
                self.cfg.device = res["device"]
            T.set_chip(self.chip_dev, res["device"] or "未连接", "success" if res["device"] else "neutral")
            if res.get("device"):
                self._sync_banner_chip(f"设备 {res['device']}", "success")
            if res.get("model"):
                self.dev_tiles["model"].set_value(res["model"])
            if res.get("device"):
                self.dev_tiles["sn"].set_value(res["device"], T.SUCCESS)
            if res.get("free"):
                self.dev_tiles["free"].set_value(f"{res['free'] / (1 << 30):.1f} GB")
            for k in ("hap", "game", "dlc"):
                self.set_step_state(k, res[k])
                self._log(f"  {k}: { {True: '已完成', False: '未完成（需推送）', None: '未判定'}.get(res[k]) }")
            for note in res.get("notes", []):
                self._log("  提示: " + note)
            self._refresh_sign_state()

        self._run_bg("检测手机状态", work, done)

    def on_random_bundle(self) -> None:
        old = self.var_bundle.get().strip() or DEFAULT_BUNDLE
        new = randomize_bundle(old)
        self.var_bundle.set(new)
        self._sync_cfg()
        self.set_step_state("hap", None)
        self._refresh_sign_state()
        self._log(f"随机名称：{old} -> {new}（新沙箱需重签 HAP 并重推本体）")

    def on_bundle_help(self) -> None:
        messagebox.showinfo(
            "包名说明",
            f"默认包名 {DEFAULT_BUNDLE}（每款游戏后缀不同，如 nx2m.000000.totk）。\n"
            "「随机名称」只替换中间 6 位数字，前后缀不变。\n\n"
            "改名 = 新沙箱：\n"
            "1) 需按新包名重新申请 Profile 并重签 HAP（安装器会自动处理重签）；\n"
            "2) 游戏本体与 DLC 需推送到新沙箱；\n"
            "3) 旧沙箱存档不会自动迁移。",
        )

    def on_pick_hap(self) -> None:
        p = filedialog.askopenfilename(title="选择要作为模板的源 HAP 文件",
                                       initialdir=self.cfg.hap_path and str(Path(self.cfg.hap_path).parent) or str(INSTALL_DIR / "hap"),
                                       filetypes=[("HarmonyOS HAP", "*.hap"), ("所有文件", "*.*")])
        if not p:
            return
        self.cfg.hap_path = p
        self.cfg.save(self.config_path)
        self._log(f"已选择源 HAP：{p}")
        self.set_step_state("hap", None)
        self._render_step_inner("hap")
        b = signing.read_hap_bundle(Path(p))
        self._log(f"该 HAP 内嵌包名为 {b or '未知'}；推送时会自动改写为 {self.var_bundle.get().strip() or self.cfg.bundle} 并签名")

    def on_sign(self) -> None:
        self._sync_cfg()
        bundle = self.cfg.bundle
        if not signing.valid_bundle(bundle):
            messagebox.showwarning("包名不合法", f"包名 {bundle} 不符合鸿蒙包名规则，请修改后再申请签名材料。")
            return

        def work(progress, log, cancel):
            from .deploy import DeployCancelled
            p7b = agc.ensure(self.cfg, bundle, say=log)
            # ensure profile covers current phone UDID (agc.ensure already registers it)
            return str(p7b)

        def done(res, err):
            self._refresh_sign_state()
            if res and not err:
                mat, info = signing.material_for(self.cfg, bundle, self._probe_extra.get("udid", ""))
                if mat and info.get("valid"):
                    messagebox.showinfo("签名材料就绪", f"已为包名 {bundle} 获取调试 Profile，且包含当前设备 UDID。\n现在可以推送 HAP。")

        self._run_bg("申请华为签名材料", work, done)

    def on_import_sign(self) -> None:
        self._sync_cfg()
        folder = filedialog.askdirectory(title="选择包含 .p12 / .cer / .p7b 的文件夹")
        p12 = cer = p7b = ""
        if folder:
            fdir = Path(folder)
            p12s, cers, p7bs = list(fdir.glob("*.p12")), list(fdir.glob("*.cer")), list(fdir.glob("*.p7b"))
            if len(p12s) == 1 and len(cers) == 1 and len(p7bs) == 1:
                p12, cer, p7b = str(p12s[0]), str(cers[0]), str(p7bs[0])
        if not p12:
            p12 = filedialog.askopenfilename(title="第 1 步：选择 .p12 密钥库文件", filetypes=[("PKCS12 密钥库", "*.p12")])
            if not p12:
                return
            cer = filedialog.askopenfilename(title="第 2 步：选择 .cer 证书文件", filetypes=[("证书", "*.cer")])
            if not cer:
                return
            p7b = filedialog.askopenfilename(title="第 3 步：选择 .p7b Profile 文件", filetypes=[("Profile", "*.p7b")])
            if not p7b:
                return
        pwd = simpledialog.askstring("密钥库密码", "请输入 .p12 密钥库密码（仅本机加密保存，不上传、不打印）：",
                                     show="*", parent=self.root)
        if not pwd:
            return
        udid = self._probe_extra.get("udid") or (get_udid(self.cfg) if self.cfg.device else "")
        ok, msg, info = signing.import_manual_material(self.cfg, p12, cer, p7b, pwd, udid=udid)
        self._log(f"导入本地签名：{msg}")
        self._refresh_sign_state()
        if not ok:
            # material may have been imported for its profile's bundle which differs from current bundle
            if info and info.get("bundle") and info["bundle"] != self.cfg.bundle:
                messagebox.showinfo("材料已导入（对应其他包名）",
                                    f"{msg}\n\n该 Profile 对应的包名是 {info['bundle']}，当前安装包名是 {self.cfg.bundle}。\n"
                                    "如需使用它，请把包名改为一致，或为当前包名单独申请签名材料。")
            else:
                messagebox.showwarning("导入签名材料", msg)
        else:
            messagebox.showinfo("导入成功", msg)

    def _confirm_bundle_change(self) -> bool:
        b = self.var_bundle.get().strip() or DEFAULT_BUNDLE
        if b == self._bundle_before:
            return True
        if not signing.valid_bundle(b):
            messagebox.showwarning("包名不合法", f"{b} 不是有效的鸿蒙包名（7–127 字节，首段以字母开头）。")
            return False
        ok = messagebox.askyesno(
            "确认使用新包名",
            f"包名已从 {self._bundle_before} 改为 {b}。\n\n"
            "这相当于一个新应用沙箱：安装器将按新包名重签 HAP，游戏本体和 DLC 需推送到新沙箱。\n"
            "确认继续？",
        )
        if ok:
            self._bundle_before = b
        return ok

    def on_push_hap(self) -> None:
        self._sync_cfg()
        if not self._confirm_bundle_change():
            return
        bundle = self.cfg.bundle
        src_hap = self.cfg.hap_path or None

        def work(progress, log, cancel):
            deploy.push_hap(self.cfg, bundle, src_hap=src_hap, progress=progress, log=log, cancel=cancel)
            return probe_device(self.cfg, self.active_game)

        def done(res, err):
            if res:
                self.set_step_state("hap", res.get("hap"))

        self._run_bg("推送 HAP", work, done)

    def on_push_game(self) -> None:
        self._sync_cfg()
        e = self.active_entry
        if not e:
            return
        # Pre-check whether phone already has ROMFS so we can ask for local romfs-packed if missing
        romfs_dir = self.cfg.romfs_dir or None
        should_ask_romfs = False
        try:
            if self.step_state.get("game") is False:
                src_dir = e.primary_dir()
                rb, ib = deploy.find_local_romfs_packed(self.cfg, src_dir)
                if rb is None and romfs_dir is None:
                    should_ask_romfs = True
        except Exception:
            pass
        if should_ask_romfs:
            p = filedialog.askdirectory(
                title="选择 romfs-packed 目录（含 romfs.bin 与 runtime-index.bin；点取消则跳过 ROMFS 大镜像，仅推 exefs 等）")
            if p:
                romfs_dir = p
            else:
                romfs_dir = "__SKIP_ROMFS__"

        bundle = self.cfg.bundle

        def work(progress, log, cancel):
            if romfs_dir == "__SKIP_ROMFS__":
                src_dir = deploy.resolve_extracted_dir(self.cfg, e, log=log)
                pairs = [(f, f"extracted/exefs/{f.name}") for f in sorted((src_dir / "exefs").iterdir()) if f.is_file()]
                gamelib = INSTALL_DIR.parent / "work" / "botwrecomp-recomp" / "gamelib-build"
                for nm in ("botwgame.so", "botwgame.so.id"):
                    f = gamelib / nm
                    if f.is_file():
                        pairs.append((f, f"extracted/{nm}"))
                log("未指定 ROMFS 目录：本次只推送 exefs 与游戏代码库小文件（ROMFS 镜像稍后补齐后才能启动游戏）。")
                deploy.push_many(self.cfg, pairs, progress=progress, log=log, cancel=cancel)
            else:
                deploy.push_game_body(self.cfg, e, romfs_packed_dir=romfs_dir,
                                      progress=progress, log=log, cancel=cancel)
            return probe_device(self.cfg, self.active_game)

        self._run_bg("推送游戏本体", work,
                     lambda res, err: self.set_step_state("game", res.get("game")) if (res and not err) else None)

    def on_push_dlc(self) -> None:
        self._sync_cfg()
        e = self.active_entry
        if not e:
            return
        local_dlc = None
        if deploy.find_local_dlc(e, e.primary_dir()) is None:
            p = filedialog.askopenfilename(title="选择 DLC 文件 aoc.bin",
                                           filetypes=[("aoc.bin", "aoc.bin"), ("所有文件", "*.*")])
            if not p:
                return
            local_dlc = p

        def work(progress, log, cancel):
            deploy.push_dlc(self.cfg, e, local_dlc=local_dlc, progress=progress, log=log, cancel=cancel)
            return probe_device(self.cfg, self.active_game)

        self._run_bg("推送 DLC", work,
                     lambda res, err: self.set_step_state("dlc", res.get("dlc")) if (res and not err) else None)

    def on_launch(self) -> None:
        if self.active_entry is not None and not self.active_entry.supported:
            messagebox.showinfo("暂不支持", f"「{self.active_entry.name}」尚未适配 NX2Maleoon，暂不能启动。")
            return
        self._sync_cfg()
        b = self.cfg.bundle
        out = shell(f"aa start -b {b} -a EntryAbility", self.cfg, timeout=20)
        self._log(f"启动 {b}: {out[:200]}")
        if "fail" in out.lower() or "error" in out.lower():
            messagebox.showwarning("启动游戏", f"启动失败（请确认 HAP 已安装到包名 {b}）：\n{out.strip()[-250:]}")
        else:
            self._log("已下发启动指令，请到手机查看画面。")

    def on_save(self) -> None:
        self._sync_cfg()
        self.cfg.save(self.config_path)
        self._log(f"配置已保存：{self.config_path}")
        messagebox.showinfo("保存配置", "配置已保存。")


def px_safe(v: float) -> int:
    return T.px(v)


def launch(config_path: str | Path = DEFAULT_CONFIG, selftest: bool = False) -> int:
    """Entry point for external shells: launch(config_path) -> exit code."""
    T.enable_dpi_awareness()
    cfg = InstallerConfig.load(config_path)
    root = tk.Tk()
    try:
        root.tk.call("tk", "scaling", 96.0 * T.SCALE / 72.0)
    except Exception:
        pass
    app = InstallerApp(root, cfg, config_path)
    if selftest:
        def run_selftest():
            # Exercise install view too without persisting a fake library entry
            slug = app.selected_slug or "selftest_botw"
            if slug not in app.lib.entries:
                spec = SUPPORTED_GAMES[0]
                app.lib.entries[slug] = LibraryEntry(
                    slug=slug, title_id=spec.title_id, name=spec.name, status=spec.status,
                    backend=spec.backend, sources=[{"kind": "dir", "label": "已解压目录", "path": "C:/demo"}],
                    added_at="selftest", bundle=spec.default_bundle)
                app.open_game(slug)
                # don't persist the synthetic entry
            else:
                app.open_game(slug)
            root.after(300, root.destroy)
        root.after(250, run_selftest)
    root.mainloop()
    return 0
