#include <cstdio>
#include <cstring>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "AnimatedGIF.h"
#include "ap_qr.h"
#include "font5x7.h"
#include "gif_store.h"
#include "gif_task.h"
#include "lcd_panel.h"
#include "wifi_ap.h"

static const char *TAG = "gif";

#define GIF_PATH "gifdata"

static EventGroupHandle_t s_events;
static esp_lcd_panel_handle_t s_panel;
static uint32_t s_rows, s_trans_rows;

// Shared upload progress state written by web_server (core 0) and rendered
// by gif_task (core 1) so only one task ever touches the SPI bus.
static volatile bool s_upload_active;
static volatile uint32_t s_upload_done;
static volatile uint32_t s_upload_total;

// Transient status banner (e.g. "AP ON" / "AP OFF") rendered inside gif_task.
#define BANNER_X 56
#define BANNER_Y 52
#define BANNER_W 128
#define BANNER_H 31

static char s_banner_text[24];
static volatile uint16_t s_banner_color;
static volatile TickType_t s_banner_until;
static volatile bool s_banner_active;
static uint16_t s_banner_backup[BANNER_W * BANNER_H]; // preserves s_shadow underneath

static volatile bool s_qr_visible;

// Shadow of what the panel shows, wire-ready RGB565. GIFDraw composites each
// decoded row here (transparent pixels keep the old content); after every
// playFrame the whole canvas goes out in ONE draw_bitmap. The .ino pipelined
// ~4300 tiny per-run transactions per frame through TFT_eSPI's DMA ring, but
// esp_lcd drains the queue on every command, so small runs would serialize
// into a visibly slow sweep — one bulk flush is the esp_lcd equivalent.
static uint16_t s_shadow[LCD_W * LCD_H];

EventGroupHandle_t gif_event_group(void)
{
    return s_events;
}

void gif_set_upload_progress(bool active, uint32_t done, uint32_t total)
{
    s_upload_done = done;
    s_upload_total = total;
    s_upload_active = active;
    if (active && s_events)
        xEventGroupSetBits(s_events, GIF_BIT_UPLOAD);
}

void gif_show_banner(const char *text, uint16_t rgb565, uint32_t duration_ms)
{
    strncpy(s_banner_text, text ? text : "", sizeof(s_banner_text) - 1);
    s_banner_text[sizeof(s_banner_text) - 1] = '\0';
    s_banner_color = rgb565;
    s_banner_until = xTaskGetTickCount() + pdMS_TO_TICKS(duration_ms);
    s_banner_active = true;
    if (s_events)
        xEventGroupSetBits(s_events, GIF_BIT_BANNER);
}

void gif_set_qr_visible(bool visible)
{
    s_qr_visible = visible;
    if (visible && s_events)
        xEventGroupSetBits(s_events, GIF_BIT_QR);
}

bool gif_is_qr_visible(void)
{
    return s_qr_visible;
}

static inline uint16_t wire565(uint16_t rgb565)
{
    return __builtin_bswap16(rgb565);
}

static void shadow_rect(int x, int y, int w, int h, uint16_t wire_color)
{
    for (int row = y; row < y + h; row++) {
        if (row < 0 || row >= LCD_H) continue;
        for (int col = x; col < x + w; col++) {
            if (col < 0 || col >= LCD_W) continue;
            s_shadow[row * LCD_W + col] = wire_color;
        }
    }
}

static void shadow_text(int x, int y, uint16_t wire_fg, const char *s)
{
    for (; *s; s++, x += 6) {
        unsigned c = (unsigned char)*s;
        if (c < 32 || c > 126) continue;
        for (int row = 0; row < 7; row++) {
            int py = y + row;
            if (py < 0 || py >= LCD_H) continue;
            for (int col = 0; col < 5; col++) {
                int px = x + col;
                if (px < 0 || px >= LCD_W) continue;
                if ((font5x7[c - 32][col] >> row) & 1)
                    s_shadow[py * LCD_W + px] = wire_fg;
            }
        }
    }
}

static void draw_upload_overlay(uint32_t done, uint32_t total)
{
    const uint16_t bg     = wire565(0x0000);
    const uint16_t border = wire565(0xFFFF);
    const uint16_t text   = wire565(0xFFFF);
    const uint16_t track  = wire565(0x2104);
    const uint16_t fill   = wire565(0x07E0);

    const int bx = 20, by = 40, bw = 200, bh = 55;
    shadow_rect(bx, by, bw, bh, border);
    shadow_rect(bx + 1, by + 1, bw - 2, bh - 2, bg);

    uint32_t pct = (total > 0) ? (uint32_t)(((uint64_t)done * 100ULL) / total) : 0;
    if (pct > 100) pct = 100;

    char label[24];
    snprintf(label, sizeof(label), "GIF upload... %u%%", (unsigned)pct);
    int lw = (int)strlen(label) * 6 - 1;
    shadow_text(bx + (bw - lw) / 2, by + 12, text, label);

    const int px = 34, py = 68, pw = 172, ph = 14;
    shadow_rect(px, py, pw, ph, border);
    shadow_rect(px + 1, py + 1, pw - 2, ph - 2, track);
    int inner_w = pw - 4;
    int fill_w = (total > 0) ? (int)(((uint64_t)done * inner_w) / total) : 0;
    if (fill_w > inner_w) fill_w = inner_w;
    if (fill_w > 0)
        shadow_rect(px + 2, py + 2, fill_w, ph - 4, fill);

    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, s_shadow);
}

static bool draw_banner_into_shadow(void)
{
    if (!s_banner_active)
        return false;
    if ((int32_t)(xTaskGetTickCount() - s_banner_until) >= 0) {
        s_banner_active = false;
        return false;
    }
    // Save the underlying shadow pixels so transparent/diff frames aren't scarred.
    for (int r = 0; r < BANNER_H; r++) {
        memcpy(&s_banner_backup[r * BANNER_W],
               &s_shadow[(BANNER_Y + r) * LCD_W + BANNER_X],
               BANNER_W * sizeof(uint16_t));
    }
    const uint16_t bg     = wire565(0x0000);
    const uint16_t border = wire565(s_banner_color);
    const uint16_t fg     = wire565(s_banner_color);
    shadow_rect(BANNER_X, BANNER_Y, BANNER_W, BANNER_H, border);
    shadow_rect(BANNER_X + 2, BANNER_Y + 2, BANNER_W - 4, BANNER_H - 4, bg);
    int lw = (int)strlen(s_banner_text) * 6 - 1;
    shadow_text(BANNER_X + (BANNER_W - lw) / 2, BANNER_Y + (BANNER_H - 7) / 2, fg, s_banner_text);
    return true;
}

static void restore_banner_from_shadow(void)
{
    for (int r = 0; r < BANNER_H; r++) {
        memcpy(&s_shadow[(BANNER_Y + r) * LCD_W + BANNER_X],
               &s_banner_backup[r * BANNER_W],
               BANNER_W * sizeof(uint16_t));
    }
}

static bool service_qr_screen(bool restore_shadow_after)
{
    if (!s_qr_visible)
        return false;

    // Draw straight to the panel without touching s_shadow (no ghosting on close).
    lcd_fill(s_panel, 0x0000);
    const int scale = 4;
    const int qz = 4; // white quiet zone (px)
    const int box = AP_QR_SIZE * scale + qz * 2;
    const int ox = 6;
    const int oy = (LCD_H - box) / 2;

    static uint16_t qr_row[124];
    for (int py = 0; py < box; py++) {
        int my = (py - qz) / scale;
        bool in_y = (py >= qz && py < qz + AP_QR_SIZE * scale);
        for (int px = 0; px < box; px++) {
            bool black = false;
            if (in_y && px >= qz && px < qz + AP_QR_SIZE * scale) {
                int mx = (px - qz) / scale;
                uint8_t byte = ap_qr_bits[my * AP_QR_ROW_BYTES + (mx >> 3)];
                black = (byte >> (7 - (mx & 7))) & 1;
            }
            qr_row[px] = black ? 0x0000 : 0xFFFF;
        }
        lcd_sync();
        esp_lcd_panel_draw_bitmap(s_panel, ox, oy + py, ox + box, oy + py + 1, qr_row);
    }

    const int tx = ox + box + 8;
    bool ap_on = wifi_ap_is_enabled();
    lcd_draw_text(s_panel, tx, 20, 0x2EA7, "SCAN TO");
    lcd_draw_text(s_panel, tx, 32, 0x2EA7, "JOIN AP");
    lcd_draw_text(s_panel, tx, 56, 0xFFFF, "192.168.4.1");
    lcd_draw_text(s_panel, tx, 80, ap_on ? 0x07E0 : 0xF800, ap_on ? "AP: ON" : "AP: OFF");
    lcd_draw_text(s_panel, tx, 102, 0xAD55, "TAP BTN0");
    lcd_draw_text(s_panel, tx, 114, 0xAD55, "TO CLOSE");

    bool stop = false;
    while (s_qr_visible) {
        vTaskDelay(pdMS_TO_TICKS(50));
        EventBits_t b = xEventGroupGetBits(s_events);
        if (b & GIF_BIT_STOP) {
            stop = true;
            break;
        }
        if (b & (GIF_BIT_UPLOAD | GIF_BIT_RELOAD)) {
            s_qr_visible = false;
            break;
        }
    }
    xEventGroupClearBits(s_events, GIF_BIT_QR);
    if (!stop && restore_shadow_after) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, s_shadow);
    }
    return stop;
}

static bool service_upload_overlay(void)
{
    if (!s_upload_active)
        return false;
    while (s_upload_active) {
        draw_upload_overlay(s_upload_done, s_upload_total);
        vTaskDelay(pdMS_TO_TICKS(50));
        if (xEventGroupGetBits(s_events) & GIF_BIT_STOP)
            return true;
    }
    return false;
}

// -------------------------------------------------
// Raw-partition callbacks (the library calls these directly and
// expects them to maintain GIFFILE.iPos, like its own readFile does).
// -------------------------------------------------
static void *gif_open(const char *name, int32_t *pFileSize)
{
    (void)name;
    uint32_t sz = 0;
    if (!gif_store_get_size(&sz) || sz == 0)
        return NULL;
    *pFileSize = (int32_t)sz;
    return (void *)1; // non-NULL dummy handle; gif_store is a singleton
}

static void gif_close(void *handle)
{
    (void)handle;
}

static int32_t gif_read(GIFFILE *f, uint8_t *buf, int32_t len)
{
    if (f->iPos >= f->iSize || len <= 0)
        return 0;
    int32_t avail = f->iSize - f->iPos;
    if (len > avail)
        len = avail;
    if (gif_store_read((uint32_t)f->iPos, buf, (size_t)len) != ESP_OK)
        return 0;
    f->iPos += len;
    return len;
}

static int32_t gif_seek(GIFFILE *f, int32_t pos)
{
    if (pos < 0)
        pos = 0;
    else if (pos >= f->iSize)
        pos = f->iSize - 1;
    f->iPos = pos;
    return pos;
}

// -------------------------------------------------
// RAW-mode draw callback, ported from the .ino's GIFDraw.
// The palette is GIF_PALETTE_RGB565_BE, so its entries are already
// byte-swapped for the panel. Pixels are composited into s_shadow
// (no SPI here); the caller flushes the canvas once per frame.
// -------------------------------------------------
static void GIFDraw(GIFDRAW *pDraw)
{
    uint8_t *s = pDraw->pPixels;
    uint16_t *usPalette = pDraw->pPalette;
    int iWidth = pDraw->iWidth;

    // Crop to the glass.
    if (iWidth + pDraw->iX > LCD_W)
        iWidth = LCD_W - pDraw->iX;
    int y = pDraw->iY + pDraw->y;
    if (y >= LCD_H || pDraw->iX >= LCD_W || iWidth < 1)
        return;

    // Disposal method 2: paint background under the transparent pixels.
    if (pDraw->ucDisposalMethod == 2) {
        for (int x = 0; x < iWidth; x++)
            if (s[x] == pDraw->ucTransparent)
                s[x] = pDraw->ucBackground;
        pDraw->ucHasTransparency = 0;
    }

    uint16_t *dst = &s_shadow[y * LCD_W + pDraw->iX];
    s_rows++;

    if (pDraw->ucHasTransparency) {
        s_trans_rows++;
        uint8_t ucTransparent = pDraw->ucTransparent;
        uint8_t *pEnd = s + iWidth;
        int x = 0;
        while (x < iWidth) {
            int iCount = 0;
            while (s < pEnd) { // collect the run of opaque pixels
                uint8_t c = *s++;
                if (c == ucTransparent) {
                    s--;
                    break;
                }
                dst[x + iCount++] = usPalette[c];
            }
            x += iCount;
            while (s < pEnd && *s == ucTransparent) { // transparent gaps keep the shadow
                s++;
                x++;
            }
        }
    } else {
        for (int i = 0; i < iWidth; i++)
            dst[i] = usPalette[*s++];
    }
}

// -------------------------------------------------
static void show_message(const char *const *lines, int n)
{
    lcd_fill(s_panel, 0x0000);
    int y = (LCD_H - n * 12) / 2;
    for (int i = 0; i < n; i++) {
        int w = (int)strlen(lines[i]) * 6 - 1; // 5 px glyph + 1 px gap
        lcd_draw_text(s_panel, (LCD_W - w) / 2, y, 0xFFFF, lines[i]);
        y += 12;
    }
}

static const char *const kNoGif[] = {
    "No GIF on the device",
    "Connect to WiFi",
    "\"tdisplay-setup\"",
    "open 192.168.4.1",
    "and upload a .gif",
};

static const char *const kGifErr[] = {
    "GIF decode error",
    "upload a valid .gif",
};

// -------------------------------------------------
static void gif_task(void *arg)
{
    s_panel = (esp_lcd_panel_handle_t)arg;
    s_events = xEventGroupCreate();

    static AnimatedGIF gif; // lives in .bss, not on the task stack
    bool clear_shadow = true;

    for (;;) {
        for (;;) {
            gif.begin(GIF_PALETTE_RGB565_BE); // begin() must precede open()
            if (gif.open(GIF_PATH, gif_open, gif_close, gif_read, gif_seek, GIFDraw)) {
                ESP_LOGI(TAG, "GIF %dx%d", gif.getCanvasWidth(), gif.getCanvasHeight());
                if (clear_shadow) {
                    // Only clear on first load / reload / error — clearing on a
                    // seamless loop flashes black under transparent frame-0 pixels.
                    memset(s_shadow, 0, sizeof(s_shadow));
                    clear_shadow = false;
                }
                break;
            }
            clear_shadow = true;
            ESP_LOGW(TAG, "no playable GIF at %s - showing setup message", GIF_PATH);
            if (!s_banner_active)
                show_message(kNoGif, 5);
            EventBits_t bits = s_banner_active
                ? GIF_BIT_BANNER
                : xEventGroupWaitBits(s_events,
                                      GIF_BIT_RELOAD | GIF_BIT_STOP | GIF_BIT_UPLOAD | GIF_BIT_BANNER | GIF_BIT_QR,
                                      pdTRUE, pdFALSE, portMAX_DELAY);
            if ((bits & GIF_BIT_STOP) ||
                ((bits & GIF_BIT_UPLOAD) && service_upload_overlay()) ||
                ((bits & GIF_BIT_QR) && service_qr_screen(false))) {
                xEventGroupSetBits(s_events, GIF_BIT_STOPPED);
                vTaskDelete(NULL);
            }
            if (bits & GIF_BIT_BANNER) {
                while (s_banner_active && (int32_t)(xTaskGetTickCount() - s_banner_until) < 0) {
                    memset(s_shadow, 0, sizeof(s_shadow));
                    draw_banner_into_shadow();
                    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, s_shadow);
                    lcd_sync();
                    vTaskDelay(pdMS_TO_TICKS(100));
                    if (xEventGroupGetBits(s_events) & (GIF_BIT_STOP | GIF_BIT_UPLOAD | GIF_BIT_RELOAD))
                        break;
                }
                s_banner_active = false;
                xEventGroupClearBits(s_events, GIF_BIT_BANNER);
            }
        }

        bool reload = false, err = false;
        uint32_t frames = 0;
        for (;;) {
            int delay = 0;
            TickType_t t0 = xTaskGetTickCount();
            int rc = gif.playFrame(false, &delay, NULL); // ESP_PLATFORM: we pace ourselves
            int decode_ms = (xTaskGetTickCount() - t0) * portTICK_PERIOD_MS;
            if (rc != -1) {
                TickType_t t1 = xTaskGetTickCount();
                // End coords are EXCLUSIVE (vendor covers x_start..x_end-1),
                // same convention as the old per-row calls.
                bool drew_banner = draw_banner_into_shadow();
                esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, s_shadow);
                if (drew_banner) {
                    // Wait for DMA to finish reading the banner pixels, then put the
                    // clean frame pixels back into s_shadow so nothing lingers.
                    lcd_sync();
                    restore_banner_from_shadow();
                }
                int flush_ms = (xTaskGetTickCount() - t1) * portTICK_PERIOD_MS;
                if (++frames % 32 == 1)
                    ESP_LOGI(TAG, "paint probe: decode %d ms, flush %d ms, delay %d ms, %u rows (%u transp)",
                             decode_ms, flush_ms, delay, s_rows, s_trans_rows);
            }
            if (rc == 0) {
                if (delay > 0)
                    vTaskDelay(pdMS_TO_TICKS(delay));
                break;
            }
            if (rc < 0) {
                ESP_LOGE(TAG, "playFrame failed (rc=%d)", rc);
                err = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(delay > 0 ? delay : 20));
            EventBits_t bits = xEventGroupGetBits(s_events);
            if (bits & GIF_BIT_STOP) { // quiesce SPI before the chip sleeps
                gif.close();
                xEventGroupSetBits(s_events, GIF_BIT_STOPPED);
                vTaskDelete(NULL);
            }
            if (s_qr_visible && service_qr_screen(true)) {
                gif.close();
                xEventGroupSetBits(s_events, GIF_BIT_STOPPED);
                vTaskDelete(NULL);
            }
            if (s_upload_active && service_upload_overlay()) {
                gif.close();
                xEventGroupSetBits(s_events, GIF_BIT_STOPPED);
                vTaskDelete(NULL);
            }
            bits = xEventGroupGetBits(s_events);
            if (bits & GIF_BIT_RELOAD) {
                xEventGroupClearBits(s_events, GIF_BIT_RELOAD | GIF_BIT_UPLOAD);
                reload = true;
                break;
            }
        }
        gif.close();

        if (err) {
            clear_shadow = true;
            show_message(kGifErr, 2);
            EventBits_t bits = xEventGroupWaitBits(s_events,
                                                   GIF_BIT_RELOAD | GIF_BIT_STOP | GIF_BIT_UPLOAD | GIF_BIT_BANNER | GIF_BIT_QR,
                                                   pdTRUE, pdFALSE, portMAX_DELAY);
            if ((bits & GIF_BIT_STOP) ||
                ((bits & GIF_BIT_UPLOAD) && service_upload_overlay()) ||
                ((bits & GIF_BIT_QR) && service_qr_screen(false))) {
                xEventGroupSetBits(s_events, GIF_BIT_STOPPED);
                vTaskDelete(NULL);
            }
            if (bits & GIF_BIT_BANNER) {
                while (s_banner_active && (int32_t)(xTaskGetTickCount() - s_banner_until) < 0) {
                    memset(s_shadow, 0, sizeof(s_shadow));
                    draw_banner_into_shadow();
                    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, s_shadow);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    if (xEventGroupGetBits(s_events) & (GIF_BIT_STOP | GIF_BIT_UPLOAD | GIF_BIT_RELOAD))
                        break;
                }
                s_banner_active = false;
            }
        } else if (reload) {
            clear_shadow = true;
        } else {
            vTaskDelay(pdMS_TO_TICKS(10)); // fuse: pathological files must not hot-loop
        }
    }
}

void gif_task_start(esp_lcd_panel_handle_t panel)
{
    xTaskCreatePinnedToCore(gif_task, "gif", 8192, panel, 5, NULL, 1);
}