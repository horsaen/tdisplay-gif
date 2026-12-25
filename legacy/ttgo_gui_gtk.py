#!/usr/bin/env python3
"""GTK 4 GUI for ttgo_helper.py — native look on GNOME/Linux desktops.

Launched automatically by `ttgo_helper.py` when PyGObject + GTK 4 are
installed; otherwise ttgo_helper falls back to its tkinter GUI.

Self-test hook (regression testing / CI):
    TTGO_SELFTEST=/path/to/image.gif python3 ttgo_gui_gtk.py
    (or: TTGO_SELFTEST=... python3 ttgo_helper.py gui)

Deps: python3-gi (PyGObject) + GTK 4 typelibs.
"""

import os
import sys
import tempfile
import threading
import warnings

# GTK 4.22 still ships a few deprecated bridges (pixbuf -> image); the tool
# relies on them, so keep their warnings out of the user's terminal.
warnings.filterwarnings("ignore", category=DeprecationWarning)

_HERE = os.path.dirname(os.path.abspath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

try:
    import gi
    gi.require_version("Gtk", "4.0")
    from gi.repository import Gtk, Gdk, GdkPixbuf, GLib, Gio
except (ImportError, ValueError, RuntimeError) as e:
    sys.exit(f"GTK 4 / PyGObject not available: {e}")

from ttgo_helper import (
    human, load_source, video_to_source, probe_source, run_pipeline, autofit,
    write_header, SCREEN_PRESETS, BUDGET_PRESETS, CODE_RESERVE_DEFAULT_KB,
    COLOR_CHOICES, FPS_CHOICES, FRAMES_CHOICES, FIT_CHOICES,
    VIDEO_EXTS, DEFAULT_ARRAY_NAME, DEFAULT_H_PATH,
)

MEDIA_PATTERNS = (
    "*.gif", "*.png", "*.jpg", "*.jpeg", "*.bmp", "*.webp", "*.tif", "*.tiff", "*.ppm",
    "*.mp4", "*.mov", "*.mkv", "*.webm", "*.avi", "*.m4v",
)


# ----------------------------------------------------------------------------
# Small helpers
# ----------------------------------------------------------------------------

def hbox(spacing=6):
    return Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=spacing)


def vbox(spacing=6):
    return Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=spacing)


def make_combo(values, active=0):
    c = Gtk.ComboBoxText.new()
    for v in values:
        c.append_text(v)
    c.set_active(active)
    return c


def frame_to_pixbuf(frame):
    """RGB PIL frame -> GdkPixbuf (+ keep the raw bytes alive for the pixbuf)."""
    w, h = frame.size
    data = frame.tobytes("raw", "RGB")
    pb = GdkPixbuf.Pixbuf.new_from_data(
        data, GdkPixbuf.Colorspace.RGB, False, 8, w, h, w * 3)
    return pb, data


def _install_css():
    """Cosmetic: dark background behind the preview / log (best-effort)."""
    try:
        provider = Gtk.CssProvider.new()
        provider.load_from_data(
            b".ttgo-preview { background-color: #1e1e1e; }"
            b".ttgo-log { background-color: #1e1e1e; }")
        prio = getattr(Gtk, "STYLE_PROVIDER_PRIORITY_APPLICATION", 600)
        Gtk.StyleContext.add_provider_for_display(
            Gdk.Display.get_default(), provider, prio)
    except Exception:
        pass


# ----------------------------------------------------------------------------
# Application window
# ----------------------------------------------------------------------------

class TtgoGtkApp:
    def __init__(self, window):
        self.win = window
        self.result = None
        self._tex_cache = {}        # frame index -> (texture, pixbuf, raw bytes)
        self._preview_job = 0
        self._busy = False
        self._alive = True
        self.bg_color = (0, 0, 0)
        self.last_dir = None

        self._build()
        self._update_budget_bar()
        self._set_status("Load an image/GIF/video to begin.")

    # -- layout ----------------------------------------------------------

    def _build(self):
        root = vbox(8)
        root.set_margin_top(10)
        root.set_margin_bottom(10)
        root.set_margin_start(10)
        root.set_margin_end(10)
        self.win.set_child(root)

        # source row
        top = hbox(6)
        top.append(Gtk.Label(label="Source:"))
        self.src_entry = Gtk.Entry()
        self.src_entry.set_placeholder_text("path to image / GIF / video")
        self.src_entry.set_hexpand(True)
        top.append(self.src_entry)
        browse_btn = Gtk.Button(label="Browse…")
        browse_btn.connect("clicked", self.browse)
        top.append(browse_btn)
        root.append(top)

        # video options row
        vrow = hbox(6)
        vrow.append(Gtk.Label(label="Video options:"))
        vrow.append(Gtk.Label(label="start"))
        self.video_start_entry = Gtk.Entry()
        self.video_start_entry.set_width_chars(7)
        self.video_start_entry.set_placeholder_text("1:30")
        vrow.append(self.video_start_entry)
        vrow.append(Gtk.Label(label="duration (s)"))
        self.video_dur_entry = Gtk.Entry()
        self.video_dur_entry.set_width_chars(7)
        vrow.append(self.video_dur_entry)
        vrow.append(Gtk.Label(label="fps"))
        self.video_fps_entry = Gtk.Entry()
        self.video_fps_entry.set_width_chars(5)
        self.video_fps_entry.set_text("10")
        vrow.append(self.video_fps_entry)
        hint = Gtk.Label(label="(only used when the source is a video)")
        hint.add_css_class("dim-label")
        vrow.append(hint)
        root.append(vrow)

        # main area: controls left, preview right
        main = hbox(12)
        main.set_vexpand(True)
        root.append(main)

        left_scroll = Gtk.ScrolledWindow.new()
        left_scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        left_scroll.set_size_request(400, -1)
        main.append(left_scroll)
        left = vbox(10)
        left_scroll.set_child(left)

        # -- Screen / orientation
        f_screen = Gtk.Frame(label="Screen / orientation")
        left.append(f_screen)
        fs_box = self._frame_box()
        f_screen.set_child(fs_box)

        self.screen_cb = make_combo([p[0] for p in SCREEN_PRESETS], 0)
        fs_box.append(self.screen_cb)

        row1 = hbox(6)
        row1.append(Gtk.Label(label="Fit:"))
        self.fit_cb = make_combo(FIT_CHOICES, 0)
        row1.append(self.fit_cb)
        row1.append(Gtk.Label(label="Rotate:"))
        self.rotate_cb = make_combo(["0", "90", "180", "270"], 0)
        row1.append(self.rotate_cb)
        fs_box.append(row1)

        row2 = hbox(10)
        self.flip_h_chk = Gtk.CheckButton(label="flip H")
        self.flip_v_chk = Gtk.CheckButton(label="flip V")
        row2.append(self.flip_h_chk)
        row2.append(self.flip_v_chk)
        fs_box.append(row2)

        row3 = hbox(6)
        row3.append(Gtk.Label(label="Background:"))
        self.bg_btn = Gtk.ColorButton.new()
        rgba = Gdk.RGBA()
        rgba.parse("#000000")
        self.bg_btn.set_rgba(rgba)
        self.bg_btn.connect("color-set", self.on_bg_color)
        row3.append(self.bg_btn)
        self.bg_hex_lbl = Gtk.Label(label="#000000")
        row3.append(self.bg_hex_lbl)
        fs_box.append(row3)

        # -- Color / size reduction
        f_color = Gtk.Frame(label="Color / size reduction")
        left.append(f_color)
        fc_box = self._frame_box()
        f_color.set_child(fc_box)

        c_row1 = hbox(6)
        c_row1.append(Gtk.Label(label="Colors:"))
        self.colors_cb = make_combo(COLOR_CHOICES, 1)  # default 256
        c_row1.append(self.colors_cb)
        self.dither_chk = Gtk.CheckButton(label="dither")
        c_row1.append(self.dither_chk)
        self.gpal_chk = Gtk.CheckButton(label="global palette")
        self.gpal_chk.set_active(True)
        c_row1.append(self.gpal_chk)
        fc_box.append(c_row1)

        c_row2 = hbox(6)
        c_row2.append(Gtk.Label(label="FPS cap:"))
        self.fps_cb = make_combo(FPS_CHOICES, 0)
        c_row2.append(self.fps_cb)
        c_row2.append(Gtk.Label(label="Max frames:"))
        self.frames_cb = make_combo(FRAMES_CHOICES, 0)
        c_row2.append(self.frames_cb)
        fc_box.append(c_row2)

        self.optimize_chk = Gtk.CheckButton(
            label="optimize encoding (smaller, slower)")
        self.optimize_chk.set_active(True)
        fc_box.append(self.optimize_chk)

        # -- Flash budget
        f_budget = Gtk.Frame(label="Flash budget (app partition)")
        left.append(f_budget)
        fb_box = self._frame_box()
        f_budget.set_child(fb_box)

        self.budget_cb = make_combo([p[0] for p in BUDGET_PRESETS], 0)
        self.budget_cb.connect("changed", lambda *_: self._update_budget_bar())
        fb_box.append(self.budget_cb)

        b_row = hbox(6)
        b_row.append(Gtk.Label(label="Custom MB:"))
        self.custom_mb_entry = Gtk.Entry()
        self.custom_mb_entry.set_width_chars(8)
        self.custom_mb_entry.set_text("1.25")
        b_row.append(self.custom_mb_entry)
        b_row.append(Gtk.Label(label="Code reserve (KB):"))
        self.reserve_entry = Gtk.Entry()
        self.reserve_entry.set_width_chars(8)
        self.reserve_entry.set_text(str(CODE_RESERVE_DEFAULT_KB))
        b_row.append(self.reserve_entry)
        fb_box.append(b_row)

        self.progress = Gtk.ProgressBar.new()
        self.progress.set_fraction(0.0)
        fb_box.append(self.progress)

        self.budget_lbl = Gtk.Label()
        self.budget_lbl.set_xalign(0)
        self.budget_lbl.set_wrap(True)
        fb_box.append(self.budget_lbl)

        hint2 = Gtk.Label(
            label="Reserve = your sketch's code + static data, measured from "
                  "your last build (~340 KB). Update it from the Arduino IDE "
                  "compile report.")
        hint2.set_xalign(0)
        hint2.set_wrap(True)
        hint2.add_css_class("dim-label")
        fb_box.append(hint2)

        # -- right column: preview + status + actions + log
        right = vbox(8)
        right.set_hexpand(True)
        main.append(right)

        prev_frame = Gtk.Frame(label="Preview")
        prev_frame.add_css_class("ttgo-preview")
        prev_frame.set_vexpand(True)
        right.append(prev_frame)
        # Gtk.Picture paints pixbufs correctly in this GTK build; the legacy
        # Gtk.Image.set_from_pixbuf is deprecated here and renders a speck.
        self.preview_pic = Gtk.Picture.new()
        self.preview_pic.set_content_fit(Gtk.ContentFit.CONTAIN)
        self.preview_pic.set_size_request(160, 90)  # don't collapse to sliver
        prev_frame.set_child(self.preview_pic)

        self.status_lbl = Gtk.Label()
        self.status_lbl.set_xalign(0)
        self.status_lbl.set_wrap(True)
        right.append(self.status_lbl)

        btn_row = hbox(6)
        self.btn_process = Gtk.Button(label="Process")
        self.btn_process.connect("clicked", self.do_process)
        btn_row.append(self.btn_process)
        self.btn_autofit = Gtk.Button(label="Auto-fit to budget")
        self.btn_autofit.connect("clicked", self.do_autofit)
        btn_row.append(self.btn_autofit)
        self.btn_write = Gtk.Button(label="Write .h")
        self.btn_write.connect("clicked", self.do_write)
        btn_row.append(self.btn_write)
        self.btn_savegif = Gtk.Button(label="Save .gif")
        self.btn_savegif.connect("clicked", self.save_gif)
        btn_row.append(self.btn_savegif)
        right.append(btn_row)

        out_row = hbox(6)
        out_row.append(Gtk.Label(label="Array name:"))
        self.name_entry = Gtk.Entry()
        self.name_entry.set_width_chars(12)
        self.name_entry.set_text(DEFAULT_ARRAY_NAME)
        out_row.append(self.name_entry)
        out_row.append(Gtk.Label(label="Output .h:"))
        self.hpath_entry = Gtk.Entry()
        self.hpath_entry.set_hexpand(True)
        self.hpath_entry.set_text(DEFAULT_H_PATH)
        out_row.append(self.hpath_entry)
        hp_browse = Gtk.Button(label="…")
        hp_browse.connect("clicked", self.browse_h)
        out_row.append(hp_browse)
        right.append(out_row)

        log_scroll = Gtk.ScrolledWindow.new()
        log_scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        log_scroll.set_size_request(-1, 140)
        log_scroll.set_hexpand(True)
        right.append(log_scroll)
        self.log_tv = Gtk.TextView.new()
        self.log_tv.set_monospace(True)
        self.log_tv.set_editable(False)
        self.log_tv.set_cursor_visible(False)
        self.log_tv.set_wrap_mode(Gtk.WrapMode.WORD)
        self.log_tv.add_css_class("ttgo-log")
        self.log_buf = self.log_tv.get_buffer()
        log_scroll.set_child(self.log_tv)

    def _frame_box(self):
        """Inner padded box for a labeled Frame (GTK4 frames hug their child)."""
        b = vbox(6)
        b.set_margin_top(8)
        b.set_margin_bottom(8)
        b.set_margin_start(8)
        b.set_margin_end(8)
        return b

    # -- widget state helpers ---------------------------------------------

    def log(self, msg):
        it = self.log_buf.get_end_iter()
        self.log_buf.insert(it, msg + "\n", -1)
        adj = self.log_tv.get_vadjustment()
        if adj is not None:
            adj.set_value(adj.get_upper())

    def _set_status(self, msg):
        self.status_lbl.set_text(msg)

    def _set_busy(self, busy):
        self._busy = busy
        state = not busy
        for b in (self.btn_process, self.btn_autofit,
                  self.btn_write, self.btn_savegif):
            b.set_sensitive(state)

    def on_bg_color(self, btn):
        rgba = btn.get_rgba()
        r, g, b = (int(round(rgba.red * 255)),
                   int(round(rgba.green * 255)),
                   int(round(rgba.blue * 255)))
        self.bg_color = (r, g, b)
        self.bg_hex_lbl.set_text(f"#{r:02x}{g:02x}{b:02x}")

    def budget_parts(self):
        """Return (partition_bytes, reserve_bytes, gif_budget_bytes)."""
        base = None
        btxt = self.budget_cb.get_active_text() or ""
        for label, val in BUDGET_PRESETS:
            if btxt == label:
                base = val
        if base is None:
            try:
                base = int(float(self.custom_mb_entry.get_text()) * 1000 * 1000)
            except ValueError:
                base = 0x140000
        try:
            reserve = int(float(self.reserve_entry.get_text()) * 1024)
        except ValueError:
            reserve = CODE_RESERVE_DEFAULT_KB * 1024
        return base, reserve, max(65536, base - reserve)

    def current_budget(self):
        return self.budget_parts()[2]

    def _update_budget_bar(self, used=None):
        if not hasattr(self, "progress"):  # fired during _build
            return
        base, reserve, eff = self.budget_parts()
        if used is None:
            self.progress.set_fraction(0.0)
            self.budget_lbl.set_text(
                f"Partition {human(base)} - reserve {human(reserve)} "
                f"= {human(eff)} for the GIF")
            return
        pct = 100.0 * used / eff if eff else 0
        self.progress.set_fraction(min(1.0, pct / 100.0))
        txt = (f"GIF {human(used)} = {pct:.0f}% of {human(eff)} GIF budget "
               f"({human(base)} partition - {human(reserve)} reserve)")
        if used > eff:
            txt += "  — TOO BIG, use Auto-fit"
        elif pct > 90:
            txt += "  — very tight"
        self.budget_lbl.set_text(txt)

    def current_opts(self):
        w, h = SCREEN_PRESETS[0][1]
        screen = self.screen_cb.get_active_text() or ""
        for label, dims in SCREEN_PRESETS:
            if screen == label:
                w, h = dims
        colors_txt = self.colors_cb.get_active_text() or ""
        colors = 0 if colors_txt == COLOR_CHOICES[0] else int(colors_txt)
        fps_txt = self.fps_cb.get_active_text() or ""
        fps = 0.0 if fps_txt == FPS_CHOICES[0] else float(fps_txt)
        frames_txt = self.frames_cb.get_active_text() or ""
        max_frames = 0 if frames_txt == FRAMES_CHOICES[0] else int(frames_txt)
        fit_map = {"fit (letterbox)": "fit", "crop (fill)": "crop",
                   "stretch": "stretch"}
        fit_txt = self.fit_cb.get_active_text() or FIT_CHOICES[0]
        return {
            "width": w, "height": h,
            "fit": fit_map.get(fit_txt, "fit"),
            "rotate": int(self.rotate_cb.get_active_text() or 0),
            "flip_h": self.flip_h_chk.get_active(),
            "flip_v": self.flip_v_chk.get_active(),
            "bg": self.bg_color,
            "colors": colors,
            "dither": self.dither_chk.get_active(),
            "global_palette": self.gpal_chk.get_active(),
            "fps": fps,
            "max_frames": max_frames,
            "optimize": self.optimize_chk.get_active(),
            "scale": 1.0,
        }

    def _apply_opts_to_ui(self, opts):
        """Reflect auto-fit's winning settings back into the widgets."""
        colors = opts.get("colors")
        if colors:
            txt = str(colors)
            if txt in COLOR_CHOICES:
                self.colors_cb.set_active(COLOR_CHOICES.index(txt))
        fps = opts.get("fps")
        if fps:
            for i, c in enumerate(FPS_CHOICES):
                if c != FPS_CHOICES[0] and float(c) == float(fps):
                    self.fps_cb.set_active(i)
                    break
        mf = opts.get("max_frames")
        if mf:
            txt = str(mf)
            if txt in FRAMES_CHOICES:
                self.frames_cb.set_active(FRAMES_CHOICES.index(txt))
        if opts.get("scale", 1.0) < 1.0:
            self.log(f"note: content scaled to {int(opts['scale'] * 100)}% "
                     "and padded")

    def log_load(self, path):
        ext = os.path.splitext(path)[1].lower()
        try:
            if ext in VIDEO_EXTS:
                self.log(f"Video detected — will convert with ffmpeg on "
                         f"Process (fps={self.video_fps_entry.get_text() or '10'}).")
            else:
                self.log(f"Loaded {probe_source(path)}")
        except Exception as e:
            self.log(f"Load error: {e}")

    # -- preview -----------------------------------------------------------

    def stop_preview(self):
        if self._preview_job:
            GLib.source_remove(self._preview_job)
            self._preview_job = 0

    def _frame_texture(self, i):
        hit = self._tex_cache.get(i)
        if hit is not None:
            return hit[0]
        pb, data = frame_to_pixbuf(self.result.frames[i])
        tex = Gdk.Texture.new_for_pixbuf(pb)
        self._tex_cache[i] = (tex, pb, data)  # keep all refs alive
        return tex

    def _start_anim(self):
        if self.result is None or not len(self.result.frames):
            return

        # Preview shows up to 64 frames (processing uses all of them)
        n = min(len(self.result.frames), 64)
        durs = [max(50, min(1500, d)) for d in self.result.durations[:n]] or [200]
        idx = {"i": 0}

        def tick():
            if not self._alive:
                return False
            i = idx["i"]
            # Gtk.Picture scales the texture to the pane natively (CONTAIN).
            self.preview_pic.set_paintable(self._frame_texture(i))
            idx["i"] = (i + 1) % n
            self._preview_job = GLib.timeout_add(durs[i], tick)
            return False  # re-scheduled manually each tick

        tick()

    def show_preview(self, result):
        self.stop_preview()
        self._tex_cache = {}  # new result -> new frames -> new textures
        self._start_anim()

    # -- actions -----------------------------------------------------------

    def do_process(self, *_):
        self._start_processing(want_autofit=False)

    def do_autofit(self, *_):
        self._start_processing(want_autofit=True)

    def _start_processing(self, want_autofit):
        # NOTE: parameter must NOT be named `autofit` — that would shadow the
        # imported autofit() function inside the job() closure below.
        if self._busy:
            return
        # Collect all widget state HERE (main thread), then run pure code in
        # a worker thread — GTK widgets must not be touched off the main loop.
        path = self.src_entry.get_text().strip()
        if not path:
            self.log("No source file selected.")
            return
        if not os.path.exists(path):
            self.log(f"File not found: {path}")
            return
        opts = self.current_opts()
        budget = self.current_budget()
        bg = self.bg_color
        ext = os.path.splitext(path)[1].lower()
        vopts = {
            "width": opts["width"],
            "height": opts["height"],
            "fps": float(self.video_fps_entry.get_text() or 10),
            "start": self.video_start_entry.get_text().strip() or None,
            "duration": self.video_dur_entry.get_text().strip() or None,
            "dither": self.dither_chk.get_active(),
        }

        self._set_busy(True)
        self._set_status("Processing...")

        def job():
            msgs = []
            if ext in VIDEO_EXTS:
                src = video_to_source(path, vopts, bg=bg)
                msgs.append(f"ffmpeg -> {src.describe()}")
            else:
                src = load_source(path, bg=bg)
            msgs.append(f"Loaded {src.describe()}")

            if want_autofit:
                opts2, res, history, ok = autofit(src, opts, budget)
                for label, size in history:
                    msgs.append(f"  ladder: {label:<16} -> {human(size)}")
                msgs.append(f"Auto-fit: {'OK' if ok else 'FAILED — even smallest settings do not fit'}")
            else:
                opts2, res = opts, run_pipeline(src, opts)
            msgs.append(f"Result: {res.describe()}")
            return res, msgs, opts2

        def runner():
            try:
                res, msgs, opts2 = job()
                GLib.idle_add(self._done, res, msgs, opts2, None)
            except Exception as e:
                GLib.idle_add(self._done, None, [], {}, e)

        threading.Thread(target=runner, daemon=True).start()

    def _done(self, res, msgs, opts, err):
        if not self._alive:  # window closed while processing
            return False
        self._set_busy(False)
        for m in msgs:
            self.log(m)
        if err:
            self._set_status(f"Error: {err}")
            self.log(f"ERROR: {err}")
            return False
        if opts.get("colors") or opts.get("fps") or opts.get("max_frames"):
            self._apply_opts_to_ui(opts)
        self.result = res
        self.show_preview(res)
        self._update_budget_bar(res.size)
        self._set_status(f"{res.describe()}   |   budget: "
                         f"{'FITS' if res.size <= self.current_budget() else 'TOO BIG'}")
        return False

    def do_write(self, *_):
        if self.result is None:
            self.log("Nothing processed yet — click Process first.")
            return
        path = self.hpath_entry.get_text().strip()
        if not path:
            self.log("No output path set.")
            return
        try:
            d = os.path.dirname(path)
            if d:
                os.makedirs(d, exist_ok=True)
            name = self.name_entry.get_text().strip() or DEFAULT_ARRAY_NAME
            hsize = write_header(self.result.gif_bytes, name, self.result, path)
            self.log(f"Wrote {path}  (array '{name}' = "
                     f"{human(self.result.size)} flash, file {human(hsize)})")
            self.log("Flash it — the .h is a drop-in replacement for the "
                     "current include.")
        except Exception as e:
            self.log(f"Write error: {e}")

    # -- file dialogs ------------------------------------------------------

    def _filter_store(self, filters):
        store = Gio.ListStore.new(Gtk.FileFilter)
        for name, patterns in filters:
            f = Gtk.FileFilter.new()
            f.set_name(name)
            for pat in patterns:
                f.add_pattern(pat)
            store.append(f)
        return store

    def browse(self, *_):
        dlg = Gtk.FileDialog.new()
        dlg.set_title("Select image / GIF / video")
        dlg.set_filters(self._filter_store([
            ("Images & videos", MEDIA_PATTERNS),
            ("All files", ("*",)),
        ]))
        if self.last_dir and os.path.isdir(self.last_dir):
            dlg.set_initial_folder(Gio.File.new_for_path(self.last_dir))
        dlg.open(self.win, None, self._open_cb, None)

    def _open_cb(self, dlg, result, user_data=None):
        try:
            f = dlg.open_finish(result)
        except Exception:
            return  # cancelled
        if f is None:
            return
        path = f.get_path()
        if not path:
            return
        self.src_entry.set_text(path)
        self.last_dir = os.path.dirname(path)
        self.log_load(path)

    def browse_h(self, *_):
        dlg = Gtk.FileDialog.new()
        dlg.set_title("Output .h file")
        dlg.set_filters(self._filter_store([("C header", ("*.h",))]))
        cur = self.hpath_entry.get_text().strip()
        if cur:
            d = os.path.dirname(cur)
            if d and os.path.isdir(d):
                dlg.set_initial_folder(Gio.File.new_for_path(d))
            dlg.set_initial_name(os.path.basename(cur))
        dlg.save(self.win, None, self._save_h_cb, None)

    def _save_h_cb(self, dlg, result, user_data=None):
        try:
            f = dlg.save_finish(result)
        except Exception:
            return  # cancelled
        if f is None:
            return
        path = f.get_path()
        if path:
            self.hpath_entry.set_text(path)
            self.last_dir = os.path.dirname(path)

    def save_gif(self, *_):
        if self.result is None:
            self.log("Nothing processed yet — click Process first.")
            return
        dlg = Gtk.FileDialog.new()
        dlg.set_title("Save processed GIF")
        dlg.set_filters(self._filter_store([("GIF", ("*.gif",))]))
        dlg.set_initial_name("preview.gif")
        if self.last_dir and os.path.isdir(self.last_dir):
            dlg.set_initial_folder(Gio.File.new_for_path(self.last_dir))
        dlg.save(self.win, None, self._save_gif_cb, None)

    def _save_gif_cb(self, dlg, result, user_data=None):
        try:
            f = dlg.save_finish(result)
        except Exception:
            return  # cancelled
        if f is None:
            return
        path = f.get_path()
        if not path:
            return
        try:
            with open(path, "wb") as fh:
                fh.write(self.result.gif_bytes)
            self.log(f"Saved {path} ({human(self.result.size)})")
            self.last_dir = os.path.dirname(path)
        except Exception as e:
            self.log(f"Save error: {e}")

    # -- lifecycle -----------------------------------------------------------

    def on_window_destroy(self, *_):
        self._alive = False
        self.stop_preview()


# ----------------------------------------------------------------------------
# Entry point
# ----------------------------------------------------------------------------

def gtk_main():
    selftest = os.environ.get("TTGO_SELFTEST")
    _install_css()

    if selftest:
        # Headless regression test: build the UI, run BOTH processing paths
        # (plain + auto-fit — the auto-fit button used to crash because a
        # bool parameter shadowed the autofit() function), verify preview
        # scaling + header output, then exit.
        win = Gtk.Window(title="ttgo_helper (self-test)")
        win.set_default_size(900, 640)
        gui = TtgoGtkApp(win)
        win.connect("destroy", gui.on_window_destroy)
        win.present()
        gui.src_entry.set_text(selftest)

        def wait_done():
            # Pump a GLib main loop until the worker thread + idle callback
            # (_done) have finished. (Gtk 4.22 removed Gtk.main_iteration_do.)
            loop = GLib.MainLoop.new(None, False)

            def pump():
                if not gui._busy:
                    loop.quit()
                    return False
                return True

            GLib.timeout_add(25, pump)
            loop.run()

        def pump_ms(ms):
            loop = GLib.MainLoop.new(None, False)
            GLib.timeout_add(ms, loop.quit)
            loop.run()

        def log_text():
            return gui.log_buf.get_text(
                gui.log_buf.get_start_iter(), gui.log_buf.get_end_iter())

        # -- phase 1: plain processing
        gui._start_processing(want_autofit=False)
        wait_done()
        if gui.result is None:
            print("SELF-TEST FAILED (plain) — log:")
            print(log_text())
            win.destroy()
            return 1
        pump_ms(600)  # let animation ticks cache preview textures
        gui.stop_preview()
        first = next(iter(gui._tex_cache.values()), None)
        dims = f"{first[1].get_width()}x{first[1].get_height()}" if first else "none"
        print(f"plain: {gui.result.describe()}")
        print(f"preview: cached {len(gui._tex_cache)} frame(s), "
              f"first pixbuf {dims}, paintable: "
              f"{'set' if gui.preview_pic.get_paintable() else 'none'}")

        # -- phase 2: auto-fit (regression for the shadowed-name crash)
        gui._start_processing(want_autofit=True)
        wait_done()
        if gui.result is None or "ladder:" not in log_text():
            print("SELF-TEST FAILED (auto-fit) — log:")
            print(log_text())
            win.destroy()
            return 1
        pump_ms(300)
        gui.stop_preview()
        print(f"autofit: {gui.result.describe()}")
        print("budget label:", gui.budget_lbl.get_text())

        tmp = os.path.join(tempfile.gettempdir(), "ttgo_selftest_gtk.h")
        write_header(gui.result.gif_bytes, "output", gui.result, tmp)
        print("header written:", tmp, os.path.getsize(tmp), "bytes")
        os.unlink(tmp)
        win.destroy()
        return 0

    application = Gtk.Application()

    def on_activate(app):
        win = Gtk.ApplicationWindow(application=app)
        win.set_title("ttgo_helper — T-Display image prep")
        win.set_default_size(1140, 800)
        gui = TtgoGtkApp(win)
        win.connect("destroy", gui.on_window_destroy)
        win.present()

    application.connect("activate", on_activate)
    return application.run(None)


if __name__ == "__main__":
    sys.exit(gtk_main())
