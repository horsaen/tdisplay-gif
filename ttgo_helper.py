#!/usr/bin/env python3
"""
ttgo_helper.py — image/GIF prep + C-header generator for the LILYGO TTGO T-Display
(ESP32, ST7789 240x135, TFT_eSPI + AnimatedGIF).

What it does
------------
*  Loads a GIF / PNG / JPG / ... or a VIDEO (via ffmpeg) and prepares it for the
   display: resize, fit/crop, rotate/flip, reduce colors, cap fps / frame count.
*  Shows an animated preview so you can check orientation & fit before flashing.
*  Reports the exact flash usage (the embedded GIF is stored byte-for-byte, so
   "GIF size" == "array size in flash") and compares it against your partition
   budget BEFORE you flash anything.
*  "Auto-fit" walks a compression ladder (fewer colors -> lower fps -> fewer
   frames -> smaller scale) until the GIF fits the budget.
*  Writes a drop-in .h file (const uint8_t NAME[] PROGMEM = {...};) that matches
   the format ttgo.ino already includes.

Usage
-----
GUI:   python3 ttgo_helper.py            (or: python3 ttgo_helper.py gui)
       Uses the native GTK 4 GUI (ttgo_gui_gtk.py) when PyGObject is
       installed, otherwise falls back to tkinter.  TTGO_FORCE_TK=1
       forces the tkinter GUI.
CLI:   python3 ttgo_helper.py convert in.gif                # size report only
       python3 ttgo_helper.py convert in.gif -o out.h --name output
       python3 ttgo_helper.py convert in.mp4 -o out.h --autofit --video-fps 10
       python3 ttgo_helper.py info in.gif

Deps:  Pillow (pip install pillow), ffmpeg (optional, only for video input).
"""

import argparse
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading

try:
    from PIL import Image
except ImportError:
    sys.exit("Pillow is required. Install it with:  pip install pillow")

# ----------------------------------------------------------------------------
# Constants / defaults
# ----------------------------------------------------------------------------

IMAGE_EXTS = {".gif", ".png", ".jpg", ".jpeg", ".bmp", ".webp", ".tif", ".tiff", ".ppm"}
VIDEO_EXTS = {".mp4", ".mov", ".mkv", ".webm", ".avi", ".m4v"}

DEFAULT_ARRAY_NAME = "output"
# tdisplay-gif.ino includes "output.h" from the sketch folder — write it there.
DEFAULT_H_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                              "output.h")

SCREEN_PRESETS = [
    ("240 x 135 landscape (T-Display, rotation 1)", (240, 135)),
    ("135 x 240 portrait", (135, 240)),
]

# App-partition sizes of the common ESP32 (4 MB flash) partition schemes.
# NOTE: the sketch + libraries also live in the app partition, so the real GIF
# budget is partition size minus the sketch's code/static data (see below).
BUDGET_PRESETS = [
    ("Default partition  (1.25 MB app)", 0x140000),
    ("Huge App           (3 MB)", 0x300000),
    ("Max app, 4 MB flash (3.87 MB)", 0x3E0000),
    ("Custom (MB)", None),
]

# Measured from real builds of ttgo.ino (default 1.25 MB partition scheme):
#   Aug 2026 build: .text = 222,867 B + .data minus GIF array ~= 336 KB overhead
#   Dec 2026 build (with deep-sleep code): sketch = 683,163 B total, of which
#     344,652 B was the GIF array -> ~330 KB overhead.
#   -> overhead ~= 340 KB, constant regardless of GIF size.
# Adjust after each compile using the Arduino IDE's (or arduino-cli's)
# "Sketch uses X bytes of program storage space" report:
#   reserve_bytes = reported_total - gif_array_bytes
CODE_RESERVE_DEFAULT_KB = 340

# Compression ladder used by auto-fit. Applied cumulatively, best-quality
# settings first.
LADDER = [
    ("colors 128", {"colors": 128}),
    ("colors 64", {"colors": 64}),
    ("fps <= 8", {"fps": 8}),
    ("colors 32", {"colors": 32}),
    ("fps <= 5", {"fps": 5}),
    ("max 64 frames", {"max_frames": 64}),
    ("colors 16", {"colors": 16}),
    ("fps <= 3", {"fps": 3}),
    ("max 40 frames", {"max_frames": 40}),
    ("scale 75%", {"scale": 0.75}),
    ("colors 8", {"colors": 8}),
    ("max 24 frames", {"max_frames": 24}),
    ("scale 50%", {"scale": 0.5}),
]

COLOR_CHOICES = ["source (as-is)", "256", "128", "64", "32", "16", "8"]
FPS_CHOICES = ["source", "20", "12.5", "10", "8", "6", "5", "4", "3", "2.5", "2"]
FRAMES_CHOICES = ["all", "256", "128", "96", "64", "48", "40", "32", "24", "16", "8"]
FIT_CHOICES = ["fit (letterbox)", "crop (fill)", "stretch"]

RESAMPLE = Image.Resampling.LANCZOS


def human(n):
    """Format a byte count nicely."""
    if n >= 1024 * 1024:
        return f"{n / (1024 * 1024):.2f} MB"
    if n >= 1024:
        return f"{n / 1024:.1f} KB"
    return f"{n} B"


# ----------------------------------------------------------------------------
# Source loading
# ----------------------------------------------------------------------------

class Source:
    """Decoded source: fully composited RGB frames + per-frame durations (ms)."""

    def __init__(self, path, frames, durations, loop, width, height, nbytes):
        self.path = path
        self.frames = frames          # list[Image.Image] in RGB
        self.durations = durations    # list[int] milliseconds
        self.loop = loop
        self.width = width
        self.height = height
        self.nbytes = nbytes

    @property
    def nframes(self):
        return len(self.frames)

    @property
    def total_ms(self):
        return sum(self.durations)

    def describe(self):
        fps = self.nframes / (self.total_ms / 1000.0) if self.total_ms else 0
        return (f"{os.path.basename(self.path)}: {self.width}x{self.height}, "
                f"{self.nframes} frame(s), {human(self.nbytes)}, "
                f"~{fps:.1f} fps, {self.total_ms / 1000.0:.1f}s")


def load_source(path, bg=(0, 0, 0)):
    """Load any image (animated or not) into composited RGB frames."""
    im = Image.open(path)
    n = getattr(im, "n_frames", 1)
    frames, durs = [], []
    bg_rgba = (bg[0], bg[1], bg[2], 255)

    for i in range(n):
        im.seek(i)
        fr = im.convert("RGBA")
        canvas = Image.new("RGBA", fr.size, bg_rgba)  # flatten transparency
        canvas.alpha_composite(fr)
        frames.append(canvas.convert("RGB"))
        d = im.info.get("duration", 100)
        durs.append(max(10, int(d)) if d else 100)

    loop = int(im.info.get("loop", 0) or 0)
    w, h = im.size
    nbytes = os.path.getsize(path)
    im.close()
    return Source(path, frames, durs, loop, w, h, nbytes)


def video_to_source(path, vopts, bg=(0, 0, 0)):
    """Convert a video to a GIF with ffmpeg, then load it. vopts: start, duration, fps, width, height, dither."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg not found — needed to convert video. Install ffmpeg or pre-convert to GIF.")

    w = vopts.get("width", 240)
    h = vopts.get("height", 135)
    fps = vopts.get("fps", 10) or 10
    dither = "floyd_steinberg" if vopts.get("dither") else "none"

    # Scale to fit inside WxH, pad with background, generate an optimal palette,
    # then use that palette for the actual encoding (high quality, small size).
    vf = (
        f"fps={fps},"
        f"scale={w}:{h}:force_original_aspect_ratio=decrease:flags=lanczos,"
        f"pad={w}:{h}:(ow-iw)/2:(oh-ih)/2:color=black,"
        f"split[a][b];[a]palettegen=stats_mode=diff[p];[b][p]paletteuse=dither={dither}"
    )

    tmp = tempfile.NamedTemporaryFile(suffix=".gif", delete=False)
    tmp.close()
    cmd = [ffmpeg, "-hide_banner", "-loglevel", "error", "-y", "-i", path]
    if vopts.get("start"):
        cmd += ["-ss", str(vopts["start"])]
    if vopts.get("duration"):
        cmd += ["-t", str(vopts["duration"])]
    cmd += ["-an", "-filter_complex", vf, "-loop", "0", tmp.name]

    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
        if proc.returncode != 0:
            raise RuntimeError(f"ffmpeg failed:\n{proc.stderr.strip()[-800:]}")
        return load_source(tmp.name, bg=bg)
    finally:
        try:
            os.unlink(tmp.name)
        except OSError:
            pass


# ----------------------------------------------------------------------------
# Geometry: rotate / flip / fit
# ----------------------------------------------------------------------------

def fit_to_box(img, w, h, mode, bg, scale=1.0):
    tw, th = max(1, round(w * scale)), max(1, round(h * scale))
    iw, ih = img.size

    if mode == "stretch":
        out = img.resize((tw, th), RESAMPLE)
    else:
        s = min(tw / iw, th / ih) if mode == "fit" else max(tw / iw, th / ih)
        nw, nh = max(1, round(iw * s)), max(1, round(ih * s))
        r = img.resize((nw, nh), RESAMPLE)
        if mode == "crop":
            l, t = (nw - tw) // 2, (nh - th) // 2
            out = r.crop((l, t, l + tw, t + th))
        else:  # fit / letterbox
            canvas = Image.new("RGB", (tw, th), bg)
            canvas.paste(r, ((tw - nw) // 2, (th - nh) // 2))
            out = canvas

    if scale < 1.0 and (tw, th) != (w, h):
        # shrink content, pad back to full canvas (padding compresses to ~nothing)
        canvas = Image.new("RGB", (w, h), bg)
        canvas.paste(out, ((w - tw) // 2, (h - th) // 2))
        out = canvas
    return out


def apply_geometry(frames, opts):
    rotate = opts.get("rotate", 0)
    flip_h = opts.get("flip_h", False)
    flip_v = opts.get("flip_v", False)
    w, h = opts["width"], opts["height"]
    mode = opts.get("fit", "fit")
    bg = opts.get("bg", (0, 0, 0))
    scale = opts.get("scale", 1.0)

    out = []
    for fr in frames:
        if rotate:
            fr = fr.rotate(-rotate, expand=True, resample=RESAMPLE)  # clockwise
        if flip_h:
            fr = fr.transpose(Image.Transpose.FLIP_LEFT_RIGHT)
        if flip_v:
            fr = fr.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
        out.append(fit_to_box(fr, w, h, mode, bg, scale))
    return out


# ----------------------------------------------------------------------------
# Frame sampling: fps cap + max frames (durations are summed, timing preserved)
# ----------------------------------------------------------------------------

def decimate_time(frames, durs, fps):
    """Keep frames so that the effective rate is <= fps; sums skipped durations."""
    if not fps or fps <= 0 or len(frames) <= 1:
        return frames, durs
    total_ms = sum(durs)
    src_fps = len(frames) / (total_ms / 1000.0)
    if src_fps <= fps:
        return frames, durs

    interval = 1000.0 / fps
    out_f, out_d = [], []
    t = 0.0        # time before current frame
    acc = 0.0      # duration accumulated for the current output frame
    bucket = -1
    for f, d in zip(frames, durs):
        b = int(t // interval)
        if b != bucket:
            out_f.append(f)
            out_d.append(max(10, round(acc + d)))
            acc = 0.0
            bucket = b
        else:
            acc += d
        t += d
    if out_f and acc > 0:  # keep total duration if tail frames were merged
        out_d[-1] = max(10, out_d[-1] + round(acc))
    return out_f, out_d


def cap_frames(frames, durs, max_frames):
    """Uniformly keep at most max_frames frames; sums skipped durations."""
    n = len(frames)
    if not max_frames or max_frames <= 0 or n <= max_frames:
        return frames, durs
    idxs = sorted({min(n - 1, round(j * n / max_frames)) for j in range(max_frames)})
    out_f, out_d = [], []
    prev = 0
    for ix in idxs:
        out_f.append(frames[ix])
        out_d.append(max(10, round(sum(durs[prev:ix + 1]))))
        prev = ix + 1
    return out_f, out_d


# ----------------------------------------------------------------------------
# Color reduction + GIF encoding
# ----------------------------------------------------------------------------

def build_global_palette(frames, colors):
    """One palette shared by all frames (smaller + no per-frame palette flicker)."""
    sample = frames if len(frames) <= 10 else [
        frames[round(i * (len(frames) - 1) / 9)] for i in range(10)
    ]
    sample = [f.convert("RGB") for f in sample]
    cols = max(1, int(len(sample) ** 0.5))
    rows = (len(sample) + cols - 1) // cols
    cw = max(f.size[0] for f in sample)
    ch = max(f.size[1] for f in sample)
    grid = Image.new("RGB", (cols * cw, rows * ch), (0, 0, 0))
    for i, f in enumerate(sample):
        grid.paste(f, ((i % cols) * cw, (i // cols) * ch))
    return grid.quantize(colors=colors, method=Image.Quantize.MEDIANCUT)


def quantize_frames(frames, opts):
    colors = opts.get("colors", 0) or 0
    dither = Image.Dither.FLOYDSTEINBERG if opts.get("dither") else Image.Dither.NONE

    if not colors or colors >= 256:
        # "source": pass RGB through; Pillow quantizes per-frame on save
        return frames

    if opts.get("global_palette", True):
        pal = build_global_palette(frames, colors)
        return [f.quantize(palette=pal, dither=dither) for f in frames]
    return [f.quantize(colors=colors, method=Image.Quantize.MEDIANCUT, dither=dither)
            for f in frames]


def encode_gif(frames, durs, loop, opts):
    qframes = quantize_frames(frames, opts)
    buf = io.BytesIO()
    qframes[0].save(
        buf,
        format="GIF",
        save_all=True,
        append_images=qframes[1:],
        duration=durs,
        loop=loop,
        optimize=bool(opts.get("optimize", True)),
    )
    return buf.getvalue()


# ----------------------------------------------------------------------------
# Full pipeline
# ----------------------------------------------------------------------------

class Result:
    def __init__(self, src, frames, durs, loop, gif_bytes, opts):
        self.src = src
        self.frames = frames
        self.durations = durs
        self.loop = loop
        self.gif_bytes = gif_bytes
        self.opts = dict(opts)
        self.size = len(gif_bytes)
        self.width, self.height = frames[0].size
        self.nframes = len(frames)

    def describe(self):
        fps = self.nframes / (sum(self.durations) / 1000.0) if sum(self.durations) else 0
        return (f"{self.width}x{self.height}, {self.nframes} frame(s), "
                f"~{fps:.1f} fps, GIF = {human(self.size)} (flash usage)")


def run_pipeline(src, opts):
    frames, durs = apply_geometry(src.frames, opts), list(src.durations)
    frames, durs = decimate_time(frames, durs, opts.get("fps", 0))
    frames, durs = cap_frames(frames, durs, opts.get("max_frames", 0))
    gif = encode_gif(frames, durs, src.loop, opts)
    return Result(src, frames, durs, src.loop, gif, opts)


def autofit(src, opts, budget, log=None):
    """Walk the compression ladder until the GIF fits the budget."""
    cur = dict(opts)
    history = []
    res = run_pipeline(src, cur)
    history.append(("base", res.size))
    if res.size <= budget:
        return cur, res, history, True
    for label, patch in LADDER:
        cur.update(patch)
        res = run_pipeline(src, cur)
        history.append((label, res.size))
        if res.size <= budget:
            return cur, res, history, True
    return cur, res, history, False


# ----------------------------------------------------------------------------
# C header output
# ----------------------------------------------------------------------------

def write_header(gif_bytes, array_name, result, out_path):
    if not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", array_name):
        raise ValueError(f"'{array_name}' is not a valid C identifier")

    w, h = result.width, result.height
    lines = [
        "// Created with ttgo_helper.py",
        "//",
        f"// {array_name}",
        f"// Data size = {len(gif_bytes)} bytes",
        "//",
        f"// GIF, Size: {w} x {h}, {result.nframes} frames",
        "//",
        "#ifndef PROGMEM",
        "#define PROGMEM",
        "#endif",
        f"const uint8_t {array_name}[] PROGMEM = {{",
    ]
    for i in range(0, len(gif_bytes), 16):
        chunk = gif_bytes[i:i + 16]
        sep = "," if i + 16 < len(gif_bytes) else ""
        lines.append("\t" + ",".join(f"0x{b:02X}" for b in chunk) + sep)
    lines.append("};")

    with open(out_path, "w") as f:
        f.write("\n".join(lines) + "\n")
    return os.path.getsize(out_path)


def opts_from_args(args):
    fit_map = {"fit (letterbox)": "fit", "crop (fill)": "crop", "stretch": "stretch"}
    return {
        "width": args.width,
        "height": args.height,
        "fit": fit_map.get(args.fit, args.fit),
        "rotate": args.rotate,
        "flip_h": args.flip_h,
        "flip_v": args.flip_v,
        "bg": args.bg,
        "colors": args.colors,
        "dither": args.dither,
        "global_palette": not args.no_global_palette,
        "fps": args.fps,
        "max_frames": args.max_frames,
        "optimize": not args.no_optimize,
        "scale": 1.0,
    }


def parse_color(s):
    s = s.strip().lstrip("#")
    if len(s) == 3:
        s = "".join(c * 2 for c in s)
    if len(s) != 6:
        raise ValueError(f"bad color '{s}'")
    return tuple(int(s[i:i + 2], 16) for i in (0, 2, 4))


# ----------------------------------------------------------------------------
# CLI
# ----------------------------------------------------------------------------

def load_source_any(path, args, bg):
    ext = os.path.splitext(path)[1].lower()
    if ext in VIDEO_EXTS:
        return video_to_source(path, {
            "width": args.width, "height": args.height,
            "fps": args.video_fps, "start": args.video_start,
            "duration": args.video_duration, "dither": args.dither,
        }, bg=bg)
    return load_source(path, bg=bg)


def cli_info(args):
    bg = parse_color(args.bg)
    src = load_source_any(args.source, args, bg)
    print(f"Source : {src.describe()}")
    print(f"Loop   : {'infinite' if src.loop == 0 else src.loop}")
    print()
    eff = max(65536, args.budget - args.reserve)
    opts = opts_from_args(args)
    res = run_pipeline(src, opts)
    print(f"Result : {res.describe()}")
    print(f"Budget : {human(args.budget)} partition - {human(args.reserve)} reserve "
          f"= {human(eff)} for GIF  ->  "
          f"{'FITS' if res.size <= eff else 'TOO BIG'} "
          f"({100.0 * res.size / eff:.1f}%)")
    if res.size > eff:
        print("         Try:  ttgo_helper.py convert ... --autofit")


def cli_convert(args):
    bg = parse_color(args.bg)
    src = load_source_any(args.source, args, bg)
    print(f"Source : {src.describe()}")

    eff = max(65536, args.budget - args.reserve)
    opts = opts_from_args(args)
    if args.autofit:
        print(f"Auto-fitting to {human(eff)} GIF budget "
              f"({human(args.budget)} partition - {human(args.reserve)} reserve) ...")
        opts, res, history, ok = autofit(src, opts, eff)
        for label, size in history:
            print(f"  {label:<18} -> {human(size)}")
        print(f"Auto-fit: {'OK' if ok else 'FAILED (even the smallest settings do not fit)'}")
    else:
        res = run_pipeline(src, opts)

    print(f"Result : {res.describe()}")
    pct = 100.0 * res.size / eff
    print(f"Budget : {human(args.budget)} partition - {human(args.reserve)} reserve "
          f"= {human(eff)} for GIF  ->  "
          f"{'FITS' if res.size <= eff else 'TOO BIG'} ({pct:.1f}%)")

    if args.preview_gif:
        with open(args.preview_gif, "wb") as f:
            f.write(res.gif_bytes)
        print(f"Preview: {args.preview_gif}")

    if args.output:
        hsize = write_header(res.gif_bytes, args.name, res, args.output)
        print(f"Wrote  : {args.output}  (array {args.name}: {human(res.size)} flash, "
              f"file {human(hsize)})")
    return 0 if (res.size <= eff or not args.autofit) else 1


def build_cli_parser():
    ap = argparse.ArgumentParser(prog="ttgo_helper", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd")

    def common(p):
        p.add_argument("source", help="input image (gif/png/jpg/...) or video (mp4/mov/...)")
        p.add_argument("--width", type=int, default=240)
        p.add_argument("--height", type=int, default=135)
        p.add_argument("--fit", default="fit (letterbox)", choices=FIT_CHOICES)
        p.add_argument("--rotate", type=int, default=0, choices=[0, 90, 180, 270])
        p.add_argument("--flip-h", action="store_true")
        p.add_argument("--flip-v", action="store_true")
        p.add_argument("--bg", default="#000000", help="background color for letterbox/pad")
        p.add_argument("--colors", type=int, default=0, help="0 = keep source palette")
        p.add_argument("--dither", action="store_true", help="Floyd-Steinberg dithering (bigger)")
        p.add_argument("--no-global-palette", action="store_true")
        p.add_argument("--no-optimize", action="store_true")
        p.add_argument("--fps", type=float, default=0, help="0 = keep source timing")
        p.add_argument("--max-frames", type=int, default=0, help="0 = keep all frames")
        p.add_argument("--video-fps", type=float, default=10)
        p.add_argument("--video-start", default=None, help="start time, e.g. 12 or 1:30")
        p.add_argument("--video-duration", default=None, help="clip length in seconds")
        p.add_argument("--budget", type=int, default=0x140000, help="app partition size in bytes")
        p.add_argument("--reserve", type=int, default=CODE_RESERVE_DEFAULT_KB * 1024,
                       help="sketch code+data to subtract from the partition (default: measured 340 KB)")

    p_info = sub.add_parser("info", help="report sizes without writing anything")
    common(p_info)

    p_conv = sub.add_parser("convert", help="process and optionally write a .h")
    common(p_conv)
    p_conv.add_argument("-o", "--output", default=None, help="output .h path (omit = dry run)")
    p_conv.add_argument("--name", default=DEFAULT_ARRAY_NAME, help="C array name")
    p_conv.add_argument("--autofit", action="store_true", help="compress until it fits the budget")
    p_conv.add_argument("--preview-gif", default=None, help="also save the processed GIF here")

    sub.add_parser("gui", help="open the GUI (default)")
    return ap


def main_cli(argv=None):
    ap = build_cli_parser()
    args = ap.parse_args(argv)
    if args.cmd == "info":
        cli_info(args)
        return 0
    if args.cmd == "convert":
        return cli_convert(args)
    # default: GUI
    return gui_main()


# ----------------------------------------------------------------------------
# GUI
# ----------------------------------------------------------------------------

def frame_to_gif_bytes(frame):
    """Encode one RGB frame as minimal GIF bytes (for tkinter PhotoImage)."""
    buf = io.BytesIO()
    frame.convert("P", palette=Image.Palette.ADAPTIVE, colors=256).save(buf, format="GIF")
    return buf.getvalue()


def probe_source(path):
    """Cheap metadata read (no full frame decode) for status display."""
    im = Image.open(path)
    n = getattr(im, "n_frames", 1)
    w, h = im.size
    nbytes = os.path.getsize(path)
    d = im.info.get("duration", 100)
    im.close()
    dur_s = (max(10, int(d)) if d else 100) / 1000.0
    return (f"{os.path.basename(path)}: {w}x{h}, {n} frame(s), {human(nbytes)}, "
            f"first frame {dur_s * 1000:.0f} ms")


def gui_main():
    # Prefer the native GTK 4 GUI (ttgo_gui_gtk.py) when PyGObject is
    # installed; fall back to the tkinter GUI otherwise.
    # TTGO_FORCE_TK=1 forces the tkinter GUI.
    if not os.environ.get("TTGO_FORCE_TK"):
        try:
            here = os.path.dirname(os.path.abspath(__file__))
            if here not in sys.path:
                sys.path.insert(0, here)
            import ttgo_gui_gtk
        except (ImportError, ValueError, RuntimeError, SystemExit) as e:
            msg = getattr(e, "code", e)
            print(f"GTK GUI unavailable ({msg}); falling back to tkinter.",
                  file=sys.stderr)
        else:
            return ttgo_gui_gtk.gtk_main()

    try:
        import tkinter as tk
        from tkinter import ttk, filedialog, colorchooser
    except ImportError:
        sys.exit("tkinter is required for the GUI.")

    # Self-test hook (used for regression testing / CI):
    #   TTGO_SELFTEST=/path/to/image.gif python3 ttgo_helper.py gui
    selftest = os.environ.get("TTGO_SELFTEST")

    class App:
        PREVIEW_SCALE = 2

        def __init__(self, root):
            self.root = root
            root.title("ttgo_helper — T-Display image prep")
            root.resizable(True, True)

            self.result = None
            self.src = None
            self._photos = []
            self._preview_job = None
            self._busy = False

            self.src_var = tk.StringVar()
            self.name_var = tk.StringVar(value=DEFAULT_ARRAY_NAME)
            self.hpath_var = tk.StringVar(value=DEFAULT_H_PATH)
            self.screen_var = tk.StringVar(value=SCREEN_PRESETS[0][0])
            self.fit_var = tk.StringVar(value=FIT_CHOICES[0])
            self.rotate_var = tk.StringVar(value="0")
            self.flip_h_var = tk.BooleanVar(value=False)
            self.flip_v_var = tk.BooleanVar(value=False)
            self.bg_color = (0, 0, 0)
            self.colors_var = tk.StringVar(value=COLOR_CHOICES[1])  # 256
            self.dither_var = tk.BooleanVar(value=False)
            self.gpal_var = tk.BooleanVar(value=True)
            self.fps_var = tk.StringVar(value=FPS_CHOICES[0])
            self.frames_var = tk.StringVar(value=FRAMES_CHOICES[0])
            self.optimize_var = tk.BooleanVar(value=True)
            self.budget_var = tk.StringVar(value=BUDGET_PRESETS[0][0])
            self.custom_budget_var = tk.StringVar(value="1.25")
            self.reserve_var = tk.StringVar(value=str(CODE_RESERVE_DEFAULT_KB))
            self.video_start_var = tk.StringVar(value="")
            self.video_dur_var = tk.StringVar(value="")
            self.video_fps_var = tk.StringVar(value="10")

            self._build()
            self._update_budget_bar()
            self._set_status("Load an image/GIF/video to begin.")

        # -- layout ----------------------------------------------------------

        def _build(self):
            pad = {"padx": 6, "pady": 3}

            # source row
            top = tk.Frame(self.root)
            top.pack(fill=tk.X, **pad)
            tk.Label(top, text="Source:").pack(side=tk.LEFT)
            tk.Entry(top, textvariable=self.src_var).pack(side=tk.LEFT, fill=tk.X, expand=True, padx=4)
            tk.Button(top, text="Browse...", command=self.browse).pack(side=tk.LEFT)

            vopts = tk.Frame(self.root)
            vopts.pack(fill=tk.X, **pad)
            tk.Label(vopts, text="Video (if source is a video):  start").pack(side=tk.LEFT)
            tk.Entry(vopts, textvariable=self.video_start_var, width=7).pack(side=tk.LEFT, padx=(2, 8))
            tk.Label(vopts, text="duration (s)").pack(side=tk.LEFT)
            tk.Entry(vopts, textvariable=self.video_dur_var, width=7).pack(side=tk.LEFT, padx=(2, 8))
            tk.Label(vopts, text="fps").pack(side=tk.LEFT)
            tk.Entry(vopts, textvariable=self.video_fps_var, width=5).pack(side=tk.LEFT, padx=(2, 8))

            body = tk.Frame(self.root)
            body.pack(fill=tk.BOTH, expand=True, **pad)

            # left: controls
            left = tk.Frame(body)
            left.pack(side=tk.LEFT, fill=tk.Y, padx=(0, 6))

            g_screen = tk.LabelFrame(left, text="Screen / orientation")
            g_screen.pack(fill=tk.X, pady=4)
            ttk.Combobox(g_screen, textvariable=self.screen_var,
                         values=[p[0] for p in SCREEN_PRESETS],
                         state="readonly", width=34).pack(**pad)
            row = tk.Frame(g_screen); row.pack(fill=tk.X, **pad)
            tk.Label(row, text="Fit:").pack(side=tk.LEFT)
            ttk.Combobox(row, textvariable=self.fit_var, values=FIT_CHOICES,
                         state="readonly", width=14).pack(side=tk.LEFT, padx=4)
            tk.Label(row, text="Rotate:").pack(side=tk.LEFT)
            ttk.Combobox(row, textvariable=self.rotate_var, values=["0", "90", "180", "270"],
                         state="readonly", width=4).pack(side=tk.LEFT, padx=4)
            tk.Checkbutton(row, text="flipH", variable=self.flip_h_var).pack(side=tk.LEFT)
            tk.Checkbutton(row, text="flipV", variable=self.flip_v_var).pack(side=tk.LEFT)
            self.bg_btn = tk.Button(g_screen, text="Background: black", command=self.pick_bg)
            self.bg_btn.pack(fill=tk.X, **pad)

            g_color = tk.LabelFrame(left, text="Color / size reduction")
            g_color.pack(fill=tk.X, pady=4)
            row = tk.Frame(g_color); row.pack(fill=tk.X, **pad)
            tk.Label(row, text="Colors:").pack(side=tk.LEFT)
            ttk.Combobox(row, textvariable=self.colors_var, values=COLOR_CHOICES,
                         state="readonly", width=8).pack(side=tk.LEFT, padx=4)
            tk.Checkbutton(row, text="dither", variable=self.dither_var).pack(side=tk.LEFT, padx=4)
            tk.Checkbutton(row, text="global palette", variable=self.gpal_var).pack(side=tk.LEFT)
            row = tk.Frame(g_color); row.pack(fill=tk.X, **pad)
            tk.Label(row, text="FPS cap:").pack(side=tk.LEFT)
            ttk.Combobox(row, textvariable=self.fps_var, values=FPS_CHOICES,
                         state="readonly", width=7).pack(side=tk.LEFT, padx=4)
            tk.Label(row, text="Max frames:").pack(side=tk.LEFT)
            ttk.Combobox(row, textvariable=self.frames_var, values=FRAMES_CHOICES,
                         state="readonly", width=6).pack(side=tk.LEFT, padx=4)
            tk.Checkbutton(g_color, text="optimize encoding (smaller, slower)",
                           variable=self.optimize_var).pack(anchor=tk.W, **pad)

            g_budget = tk.LabelFrame(left, text="Flash budget (app partition)")
            g_budget.pack(fill=tk.X, pady=4)
            budget_cb = ttk.Combobox(g_budget, textvariable=self.budget_var,
                                     values=[p[0] for p in BUDGET_PRESETS],
                                     state="readonly", width=34)
            budget_cb.pack(**pad)
            budget_cb.bind("<<ComboboxSelected>>", lambda e: self._update_budget_bar())
            row = tk.Frame(g_budget); row.pack(fill=tk.X, **pad)
            tk.Label(row, text="Custom MB:").pack(side=tk.LEFT)
            tk.Entry(row, textvariable=self.custom_budget_var, width=8).pack(side=tk.LEFT, padx=4)
            row = tk.Frame(g_budget); row.pack(fill=tk.X, **pad)
            tk.Label(row, text="Code reserve (KB):").pack(side=tk.LEFT)
            tk.Entry(row, textvariable=self.reserve_var, width=8).pack(side=tk.LEFT, padx=4)
            self.budget_bar = ttk.Progressbar(g_budget, length=260, maximum=100)
            self.budget_bar.pack(**pad)
            self.budget_lbl = tk.Label(g_budget, text="", anchor=tk.W, justify=tk.LEFT)
            self.budget_lbl.pack(fill=tk.X, **pad)
            tk.Label(g_budget,
                     text="Reserve = your sketch's code + static data,\n"
                          "measured from your last build (~336 KB).\n"
                          "Update it from the Arduino IDE compile report.",
                     justify=tk.LEFT, foreground="#666").pack(anchor=tk.W, **pad)

            # right: preview
            right = tk.Frame(body)
            right.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
            self.preview = tk.Label(right, text="no preview", bg="#202020",
                                    width=480, height=270)
            self.preview.pack()
            self.status_lbl = tk.Label(right, text="", anchor=tk.W, justify=tk.LEFT,
                                       font=("TkDefaultFont", 9))
            self.status_lbl.pack(fill=tk.X, pady=4)

            # bottom: actions + output + log
            bottom = tk.Frame(self.root)
            bottom.pack(fill=tk.X, **pad)
            self.btn_process = tk.Button(bottom, text="Process", command=self.do_process, width=12)
            self.btn_process.pack(side=tk.LEFT, padx=3)
            self.btn_autofit = tk.Button(bottom, text="Auto-fit to budget", command=self.do_autofit)
            self.btn_autofit.pack(side=tk.LEFT, padx=3)
            self.btn_write = tk.Button(bottom, text="Write .h", command=self.do_write)
            self.btn_write.pack(side=tk.LEFT, padx=3)
            self.btn_savegif = tk.Button(bottom, text="Save .gif", command=self.do_save_gif)
            self.btn_savegif.pack(side=tk.LEFT, padx=3)

            outrow = tk.Frame(self.root)
            outrow.pack(fill=tk.X, **pad)
            tk.Label(outrow, text="Array name:").pack(side=tk.LEFT)
            tk.Entry(outrow, textvariable=self.name_var, width=12).pack(side=tk.LEFT, padx=4)
            tk.Label(outrow, text="Output .h:").pack(side=tk.LEFT)
            tk.Entry(outrow, textvariable=self.hpath_var).pack(side=tk.LEFT, fill=tk.X, expand=True, padx=4)
            tk.Button(outrow, text="...", command=self.browse_h).pack(side=tk.LEFT)

            self.log = tk.Text(self.root, height=7, state=tk.DISABLED,
                               background="#1e1e1e", foreground="#d4d4d4",
                               font=("Monospace", 9))
            self.log.pack(fill=tk.X, **pad)

        # -- helpers ---------------------------------------------------------

        def log(self, msg):
            self.log.configure(state=tk.NORMAL)
            self.log.insert(tk.END, msg + "\n")
            self.log.see(tk.END)
            self.log.configure(state=tk.DISABLED)

        def _set_status(self, msg):
            self.status_lbl.configure(text=msg)

        def _set_busy(self, busy):
            self._busy = busy
            state = tk.DISABLED if busy else tk.NORMAL
            for b in (self.btn_process, self.btn_autofit, self.btn_write, self.btn_savegif):
                b.configure(state=state)

        def pick_bg(self):
            color = colorchooser.askcolor(color=self.bg_color, title="Letterbox background")[1]
            if color:
                r, g, b = [int(c) for c in color]  # colorchooser returns 0-255 rgb str
                self.bg_color = (r, g, b)
                self.bg_btn.configure(text=f"Background: #{r:02x}{g:02x}{b:02x}")

        def browse(self):
            types = [("Images/videos", "*.gif *.png *.jpg *.jpeg *.bmp *.webp *.tif *.tiff *.mp4 *.mov *.mkv *.webm *.avi *.m4v"),
                     ("All files", "*.*")]
            path = filedialog.askopenfilename(title="Select image / GIF / video", filetypes=types)
            if path:
                self.src_var.set(path)
                self.log_load(path)

        def browse_h(self):
            path = filedialog.asksaveasfilename(
                title="Output .h file", defaultextension=".h",
                initialfile="ttgo_gif.h", initialvalue=self.hpath_var.get())
            if path:
                self.hpath_var.set(path)

        def log_load(self, path):
            ext = os.path.splitext(path)[1].lower()
            try:
                if ext in VIDEO_EXTS:
                    self.log(f"Video detected — will convert with ffmpeg on Process "
                             f"(fps={self.video_fps_var.get()}).")
                else:
                    self.log(f"Loaded {probe_source(path)}")
            except Exception as e:
                self.log(f"Load error: {e}")

        def current_opts(self):
            w, h = SCREEN_PRESETS[0][1]
            for label, dims in SCREEN_PRESETS:
                if self.screen_var.get() == label:
                    w, h = dims
            colors = 0
            if self.colors_var.get() != COLOR_CHOICES[0]:
                colors = int(self.colors_var.get())
            fps = 0.0
            if self.fps_var.get() != FPS_CHOICES[0]:
                fps = float(self.fps_var.get())
            max_frames = 0
            if self.frames_var.get() != FRAMES_CHOICES[0]:
                max_frames = int(self.frames_var.get())
            fit_map = {"fit (letterbox)": "fit", "crop (fill)": "crop", "stretch": "stretch"}
            return {
                "width": w, "height": h,
                "fit": fit_map[self.fit_var.get()],
                "rotate": int(self.rotate_var.get()),
                "flip_h": self.flip_h_var.get(),
                "flip_v": self.flip_v_var.get(),
                "bg": self.bg_color,
                "colors": colors,
                "dither": self.dither_var.get(),
                "global_palette": self.gpal_var.get(),
                "fps": fps,
                "max_frames": max_frames,
                "optimize": self.optimize_var.get(),
                "scale": 1.0,
            }

        def budget_parts(self):
            """Return (partition_bytes, reserve_bytes, gif_budget_bytes)."""
            base = None
            for label, val in BUDGET_PRESETS:
                if self.budget_var.get() == label:
                    base = val
            if base is None:
                try:
                    base = int(float(self.custom_budget_var.get()) * 1000 * 1000)
                except ValueError:
                    base = 0x140000
            try:
                reserve = int(float(self.reserve_var.get()) * 1024)
            except ValueError:
                reserve = CODE_RESERVE_DEFAULT_KB * 1024
            return base, reserve, max(65536, base - reserve)

        def current_budget(self):
            return self.budget_parts()[2]

        def _update_budget_bar(self, used=None, budget=None):
            base, reserve, eff = self.budget_parts()
            if used is None:
                self.budget_bar["value"] = 0
                self.budget_lbl.configure(
                    text=f"Partition {human(base)} - reserve {human(reserve)} "
                         f"= {human(eff)} for the GIF")
                return
            pct = 100.0 * used / eff if eff else 0
            self.budget_bar["value"] = min(100, pct)
            txt = (f"GIF {human(used)} = {pct:.0f}% of {human(eff)} GIF budget "
                   f"({human(base)} partition - {human(reserve)} reserve)")
            if used > eff:
                txt += "  — TOO BIG, use Auto-fit"
            elif pct > 90:
                txt += "  — very tight"
            self.budget_lbl.configure(text=txt)

        # -- preview ---------------------------------------------------------

        def show_preview(self, result):
            if self._preview_job:
                self.root.after_cancel(self._preview_job)
                self._preview_job = None
            self._photos = []

            scale = self.PREVIEW_SCALE
            w, h = result.width * scale, result.height * scale
            self.preview.configure(width=w, height=h)

            # Pre-render up to 64 frames (preview only; processing uses all frames)
            n = min(len(result.frames), 64)
            durs = [max(50, min(1500, d)) for d in result.durations[:n]] or [200]
            for i in range(n):
                fr = result.frames[i].resize((w, h), Image.Resampling.NEAREST)
                self._photos.append(tk.PhotoImage(data=frame_to_gif_bytes(fr)))
            if not self._photos:
                return

            idx = {"i": 0}

            def tick():
                i = idx["i"]
                self.preview.configure(image=self._photos[i])
                idx["i"] = (i + 1) % n
                self._preview_job = self.root.after(durs[i], tick)

            tick()

        # -- actions ---------------------------------------------------------

        def do_process(self):
            self._start_worker(self._process_job, autofit=False)

        def do_autofit(self):
            self._start_worker(self._process_job, autofit=True)

        def _process_job(self, autofit):
            msgs = []
            path = self.src_var.get().strip()
            if not path:
                raise RuntimeError("No source file selected.")
            if not os.path.exists(path):
                raise RuntimeError(f"File not found: {path}")
            ext = os.path.splitext(path)[1].lower()
            bg = self.bg_color
            opts = self.current_opts()
            budget = self.current_budget()

            if ext in VIDEO_EXTS:
                vopts = {
                    "width": opts["width"],
                    "height": opts["height"],
                    "fps": float(self.video_fps_var.get() or 10),
                    "start": self.video_start_var.get().strip() or None,
                    "duration": self.video_dur_var.get().strip() or None,
                    "dither": self.dither_var.get(),
                }
                src = video_to_source(path, vopts, bg=bg)
                msgs.append(f"ffmpeg -> {src.describe()}")
            else:
                src = load_source(path, bg=bg)
            msgs.append(f"Loaded {src.describe()}")

            if autofit:
                opts, res, history, ok = autofit(src, opts, budget)
                for label, size in history:
                    msgs.append(f"  ladder: {label:<16} -> {human(size)}")
                msgs.append(f"Auto-fit: {'OK' if ok else 'FAILED — even smallest settings do not fit'}")
            else:
                res = run_pipeline(src, opts)
            msgs.append(f"Result: {res.describe()}")
            return res, msgs, opts

        def _apply_opts_to_ui(self, opts):
            self.colors_var.set(str(opts.get("colors") or COLOR_CHOICES[0])
                                if opts.get("colors") else COLOR_CHOICES[0])
            if opts.get("fps"):
                self.fps_var.set(str(opts["fps"]))
            if opts.get("max_frames"):
                self.frames_var.set(str(opts["max_frames"]))
            if opts.get("scale", 1.0) < 1.0:
                self.log(f"note: content scaled to {int(opts['scale'] * 100)}% and padded")

        def _start_worker(self, job, **kw):
            if self._busy:
                return
            self._set_busy(True)
            self._set_status("Processing...")

            def runner():
                try:
                    res, msgs, opts = job(**kw)
                    self.root.after(0, lambda: self._done(res, msgs, opts, None))
                except Exception as e:
                    self.root.after(0, lambda: self._done(None, [], {}, e))

            threading.Thread(target=runner, daemon=True).start()

        def _done(self, res, msgs, opts, err):
            self._set_busy(False)
            for m in msgs:
                self.log(m)
            if err:
                self._set_status(f"Error: {err}")
                self.log(f"ERROR: {err}")
                return
            if opts.get("colors") or opts.get("fps") or opts.get("max_frames"):
                self._apply_opts_to_ui(opts)
            self.result = res
            self.show_preview(res)
            self._update_budget_bar(res.size, self.current_budget())
            self._set_status(f"{res.describe()}   |   budget: "
                             f"{'FITS' if res.size <= self.current_budget() else 'TOO BIG'}")

        def do_write(self):
            if self.result is None:
                self.log("Nothing processed yet — click Process first.")
                return
            path = self.hpath_var.get().strip()
            if not path:
                self.log("No output path set.")
                return
            try:
                d = os.path.dirname(path)
                if d:
                    os.makedirs(d, exist_ok=True)
                hsize = write_header(self.result.gif_bytes, self.name_var.get().strip(),
                                     self.result, path)
                self.log(f"Wrote {path}  (array '{self.name_var.get()}' = "
                         f"{human(self.result.size)} flash, file {human(hsize)})")
                self.log("Flash it — the .h is a drop-in replacement for the current include.")
            except Exception as e:
                self.log(f"Write error: {e}")

        def do_save_gif(self):
            if self.result is None:
                self.log("Nothing processed yet — click Process first.")
                return
            path = filedialog.asksaveasfilename(
                title="Save processed GIF", defaultextension=".gif",
                initialfile="preview.gif",
                initialvalue=os.path.join(tempfile.gettempdir(), "ttgo_preview.gif"))
            if not path:
                return
            with open(path, "wb") as f:
                f.write(self.result.gif_bytes)
            self.log(f"Saved {path} ({human(self.result.size)})")

    root = tk.Tk()
    try:
        root.tk.call("tk", "scaling", 1.2)
    except tk.TclError:
        pass
    app = App(root)

    if selftest:
        app.src_var.set(selftest)
        res, msgs, opts = app._process_job(autofit=False)
        for m in msgs:
            print(m)
        app.show_preview(res)
        print("preview frames rendered:", len(app._photos))
        print("budget label:", app.budget_lbl.cget("text"))
        tmp = os.path.join(tempfile.gettempdir(), "ttgo_selftest.h")
        write_header(res.gif_bytes, "output", res, tmp)
        print("header written:", tmp, os.path.getsize(tmp), "bytes")
        os.unlink(tmp)
        root.destroy()
        return 0

    root.mainloop()
    return 0


# ----------------------------------------------------------------------------

if __name__ == "__main__":
    sys.exit(main_cli())