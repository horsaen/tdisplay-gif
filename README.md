# TDisplay GIF

Display animated GIFs on the **LILYGO TTGO T-Display** (ESP32, ST7789
240x135) — plus a Python helper that preps images/GIFs/videos, generates the
C header, and tells you *before flashing* whether the GIF fits your flash.

## What's in the box

| File | Purpose |
| --- | --- |
| `tdisplay-gif.ino` | Arduino sketch — renders `output.h` in a loop; S1 button puts the board to deep sleep |
| `ttgo_helper.py` | Conversion pipeline + CLI + tkinter fallback GUI |
| `ttgo_gui_gtk.py` | GTK 4 GUI (picked automatically when PyGObject is installed) |
| `output.h` | Generated GIF header — **gitignored**, create it with the helper |

## Requirements

- Arduino IDE (or `arduino-cli`) with the **ESP32** core, plus the
  **TFT_eSPI** and **AnimatedGIF** libraries. TFT_eSPI needs the standard
  ST7789 240x135 T-Display setup.
- Python 3 with **Pillow** (`pip install pillow`). **ffmpeg** is optional
  (only for video → GIF conversion).
- GTK GUI (optional): `python3-gi` + GTK 4 typelibs, e.g.
  `sudo apt install python3-gi gir1.2-gtk-4.0`.

## Quick start

1. Prep your GIF and write the header next to the sketch:

   ```bash
   python3 ttgo_helper.py convert your.gif --autofit
   ```

   `--autofit` compresses until the GIF fits the selected flash budget;
   without it the GIF is written as-is. The header lands in `output.h` in
   this folder — the sketch includes it from here, so nothing else to wire
   up.

2. Open `tdisplay-gif.ino` in the Arduino IDE, pick your board, upload.

### Partition scheme

The sketch **and** the GIF live in the app partition, not the whole 4 MB
flash:

| Scheme | App size | GIF budget (after ~340 KB code) |
| --- | --- | --- |
| Default | 1.25 MB | ~940 KB |
| Huge App | 3 MB | ~2.66 MB |

Use **Huge App** (Tools → Partition Scheme) for big/long GIFs — the first
upload after changing the scheme erases flash. Otherwise stick with Default
and let `--autofit` keep you inside the budget.

## Helper GUI

```bash
python3 ttgo_helper.py            # or: python3 ttgo_helper.py gui
```

The GUI is **GTK 4** (`ttgo_gui_gtk.py`) when PyGObject is installed —
native look on Linux desktops. Without PyGObject it falls back to the
tkinter GUI; `TTGO_FORCE_TK=1` forces tkinter. Both share the same
processing core, so results are byte-identical.

1. **Browse** a GIF / PNG / JPG / BMP / WEBP / TIFF, or a video (mp4/mov/mkv/...).
2. Pick screen orientation, fit mode (letterbox / crop / stretch), rotate/flip.
3. Reduce size: fewer colors, FPS cap, max frame count, dithering off,
   global palette.
4. **Process** → animated preview, scaled to fill the preview pane (re-fits
   when you resize the window) + exact flash usage bar
   (partition size − code reserve = GIF budget).
   On tiling WMs (i3) the window opens in a narrow slot — float it
   (Mod+Shift+Space) for a bigger preview.
5. **Auto-fit to budget** walks a compression ladder (128 colors → 64 → lower
   fps → fewer frames → 50% scale...) until it fits; winning settings are shown
   in the UI.
6. **Write .h** → drop-in header, default `output.h` next to the sketch
   (same folder as this README).

The GIF is embedded byte-for-byte, so **"GIF size" == "flash usage"**.

## CLI

```bash
# size report only (no files written)
python3 ttgo_helper.py info my.gif

# convert + write header
python3 ttgo_helper.py convert my.gif -o out.h --name output

# video -> GIF, auto-compress until it fits the budget
python3 ttgo_helper.py convert clip.mp4 -o out.h --autofit \
    --video-fps 10 --video-start 1:30 --video-duration 4

# keep a preview GIF next to the header
python3 ttgo_helper.py convert my.gif -o out.h --preview-gif preview.gif
```

Useful flags: `--colors 64`, `--fps 8`, `--max-frames 48`, `--rotate 90`,
`--flip-h`, `--fit "crop (fill)"`, `--dither`, `--budget <bytes>`,
`--reserve <bytes>`.

## Flash budget

The budget model mirrors reality:

```
GIF budget = app partition size − sketch code/static data
```

- Code reserve default: **340 KB**, measured from real builds of this sketch.
- Update the reserve after each compile:
  `reserve_bytes = reported "Sketch uses X bytes" − gif_array_bytes`.

If linking fails with "region ... overflowed", lower the reserve or switch to
a bigger partition scheme (`--budget 0x300000` for Huge App).

## Power management

`tdisplay-gif.ino` uses the S1 button (GPIO35) for **deep sleep**:

- Press S1 → backlight off, LCD controller sleep, UART off →
  `esp_deep_sleep_start()` (~10 µA chip; a few mA total board, dominated by
  the power LED + regulator, which cannot be switched off in software).
- Press S1 again → wake (full reset), GIF restarts from frame 0.
- Optional periodic wake: `#define WAKE_EVERY_MINUTES 5` — useful if your
  power bank auto-shuts-off at low current draw.
- Holding S1 while it sleeps would re-wake instantly, so the sketch blanks
  the screen on press and waits for release before sleeping; the wake press
  is likewise not counted as a new press.

---
Header format compatible with [image_to_c](https://github.com/bitbank2/image_to_c), thanks to bitbank2.