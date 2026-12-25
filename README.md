# tdisplay-gif

An animated GIF player for the **LILYGO TTGO T-Display** (ESP32, 240×135 screen). Upload GIFs straight over WiFi from a browser, no reflashing needed.

---

## Features

- Smooth, seamless-looping GIF playback
- Upload GIFs over WiFi from a built-in web page (up to ~3 MB)
- Hidden WiFi access point with a scannable QR code on the screen
- Live upload progress bar on both the browser and the display
- Deep sleep support to save battery
- Helper app & CLI to convert and resize images, GIFs, and videos

---

## Controls

| Button | Action |
| --- | --- |
| **S1** | Deep sleep / wake |
| **S2 (BOOT)** — short press | Toggle the WiFi AP on or off |
| **S2 (BOOT)** — hold | Show or close the WiFi QR code |

---

## Helper Tools

Convert and resize images, GIFs, or videos to fit the screen and storage limit:

```bash
pip install pillow        # ffmpeg optional for video -> GIF
# GTK 4 GUI optional: python3-gi + GTK 4 typelibs

# Launch GUI (GTK 4 if available, otherwise tkinter)
python3 ttgo_helper.py

# CLI info / convert / auto-fit
python3 ttgo_helper.py info input.gif
python3 ttgo_helper.py convert input.gif -o out.gif --autofit
python3 ttgo_helper.py convert clip.mp4 -o out.gif --autofit --video-fps 10 --video-duration 4
```

---

## Build & Flash

Requires **ESP-IDF 6.1** (`source /opt/esp-idf/export.sh`).

```bash
idf.py build

# First time flashing (or after changing partitions.csv):
idf.py -p /dev/ttyACM0 erase-flash flash

# Subsequent flashes:
idf.py -p /dev/ttyACM0 flash
```

---

## Uploading a GIF

1. Short-press **S2 (BOOT)** to turn the AP **ON**.
2. Hold **S2** to scan the QR code, or join the hidden open network **`tdisplay-setup`**.
3. Open **`http://192.168.4.1`**, choose a `.gif` (≤ `3,145,712` bytes), and click **Upload GIF**.
4. Playback switches automatically when the upload finishes. Short-press **S2** to turn the AP back **OFF**.

## Flash Layout (4 MB)

Defined in [`partitions.csv`](partitions.csv):

| Partition | Offset | Size | Purpose |
| --- | --- | --- | --- |
| `nvs` | `0x9000` | `0x4000` (16 KB) | System / WiFi storage |
| `phy_init` | `0xd000` | `0x1000` (4 KB) | RF calibration |
| `factory` | `0x10000` | `0xF0000` (960 KB) | Firmware |
| `gifdata` | `0x100000` | `0x300000` (3.00 MiB) | Stored GIF (max `3,145,712` B after 16-byte header) |

---

## Notes

### ST7789 display fix (ESP-IDF vs `TFT_eSPI`)
During the port from `legacy/tdisplay-gif.ino`, the display initially showed slow refresh lines and then 4 panes sheared at a 45° angle. Host-side testing confirmed `AnimatedGIF` and `GIFDraw` were clean (`240×135`, `iX=0`, `iW=240`). The fixes were in `main/lcd_panel.c`:

1. Switched from `SPI2_HOST` (40 MHz) to **`SPI3_HOST` (VSPI, 26 MHz)** to match the T-Display's `SCK=18` / `CS=5` IOMUX pins and stay within the ESP32 GPIO-matrix limit for `MOSI=19`.
2. Raised `max_transfer_sz` from `16 KB` to `LCD_W * LCD_H * 2` (`64,800` B) so each frame transmits in a single DMA transfer instead of 4 chunks.
3. Added the `TFT_eSPI` `ST7789_Init.h` power/porch/timing registers (`PORCTRL`, `GCTRL`, `VCOMS`, `LCMCTRL`, `VDVVRHEN`, `VRHS`, `VDVS`, `FRCTRL2`, `PWCTRL1`, `NORON`) before `DISPON`.

### Regenerating the QR bitmap
If you change `WIFI_AP_SSID` in `main/wifi_ap.h`, regenerate `main/ap_qr.h` with `pip install qrcode`:

```bash
python3 -c '
import qrcode
payload = "WIFI:T:nopass;S:tdisplay-setup;H:true;;"
qr = qrcode.QRCode(error_correction=qrcode.constants.ERROR_CORRECT_L, box_size=1, border=0)
qr.add_data(payload); qr.make(fit=True)
mat = qr.get_matrix(); n = len(mat); rb = (n + 7) // 8
rows = [", ".join(f"0x{sum((1<<(7-b)) for b in range(8) if k*8+b<n and r[k*8+b]):02X}" for k in range(rb)) for r in mat]
open("main/ap_qr.h","w").write(f"// {payload}\n#pragma once\n#include <stdint.h>\n#define AP_QR_SIZE {n}\n#define AP_QR_ROW_BYTES {rb}\nstatic const uint8_t ap_qr_bits[AP_QR_SIZE*AP_QR_ROW_BYTES] = {{\n    " + ",\n    ".join(rows) + ",\n};\n")
'
```
