#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "gif_store.h"
#include "gif_task.h"
#include "web_server.h"

static const char *TAG = "web";

// 16 KB buffer cuts TCP recv calls and flash writes by 8x vs 2 KB.
static char s_rx_buf[16384];

static esp_err_t root_handler(httpd_req_t *req)
{
    static char html[2304];
    uint32_t sz = 0;
    size_t max_sz = gif_store_max_size();
    bool has_gif = gif_store_get_size(&sz);
    unsigned pct = (has_gif && max_sz > 0) ? (unsigned)(((uint64_t)sz * 100ULL) / max_sz) : 0;
    if (pct > 100) pct = 100;

    char state[96];
    if (has_gif) {
        snprintf(state, sizeof(state), "Stored: %u / %u B (%u%%)",
                 (unsigned)sz, (unsigned)max_sz, pct);
    } else {
        snprintf(state, sizeof(state), "Empty: 0 / %u B", (unsigned)max_sz);
    }

    snprintf(html, sizeof(html),
        "<!doctype html><meta charset='utf8'><meta name='viewport' content='width=device-width'>"
        "<title>TTGO T-Display</title>"
        "<style>"
        "*{box-sizing:border-box}"
        "body{margin:0;min-height:100vh;display:grid;place-items:center;background:#000;color:#fff;"
        "font:14px/1.5 ui-monospace,SFMono-Regular,Menlo,monospace;padding:16px}"
        ".card{width:100%%;max-width:420px;border:2px solid #2dd4bf;background:#000;padding:20px}"
        "h1{margin:0 0 6px;font-size:16px;letter-spacing:.08em;color:#2dd4bf;text-transform:uppercase}"
        ".sub{margin:0 0 14px;font-size:12px;color:#a3a3a3}"
        ".bar{height:14px;border:1px solid #fff;background:#1f2937;padding:1px;margin:8px 0 16px}"
        ".fill{height:100%%;background:#2dd4bf;width:%u%%;transition:width .1s}"
        "input[type=file]{width:100%%;margin:0 0 12px;color:#d4d4d4;font:inherit;font-size:12px}"
        "input::file-selector-button{background:#000;color:#2dd4bf;border:1px solid #2dd4bf;"
        "padding:6px 10px;margin-right:10px;font:inherit;cursor:pointer}"
        "button{width:100%%;padding:10px;background:#2dd4bf;color:#000;border:2px solid #2dd4bf;"
        "font:inherit;font-weight:700;letter-spacing:.08em;text-transform:uppercase;cursor:pointer}"
        "button:disabled{opacity:.45;cursor:not-allowed}"
        "#msg{margin:12px 0 0;font-size:12px;min-height:1.2em;color:#2dd4bf}"
        "#msg.err{color:#ff6b6b}"
        "</style>"
        "<div class='card'>"
        "<h1>T-Display GIF</h1>"
        "<p class='sub'>%s</p>"
        "<div class='bar'><div class='fill' id='bf'></div></div>"
        "<input type='file' accept='.gif,image/gif' id='f'>"
        "<button id='b' onclick='up()'>Upload GIF</button>"
        "<p id='msg'></p>"
        "</div>"
        "<script>"
        "const $=id=>document.getElementById(id);"
        "function msg(t,e){$('msg').textContent=t;$('msg').className=e?'err':''}"
        "function up(){"
        "const f=$('f').files[0];"
        "if(!f){msg('PICK A .GIF FILE',1);return}"
        "$('b').disabled=true;$('bf').style.width='0%%';"
        "msg('GIF upload... 0%%');"
        "const x=new XMLHttpRequest();"
        "x.open('POST','/upload');"
        "x.upload.onprogress=e=>{if(e.lengthComputable){"
        "const p=Math.round(e.loaded*100/e.total);"
        "$('bf').style.width=p+'%%';msg('GIF upload... '+p+'%%')}};"
        "x.onload=()=>{$('b').disabled=false;msg(x.responseText,x.status>=400)};"
        "x.onerror=()=>{$('b').disabled=false;msg('UPLOAD FAILED',1)};"
        "x.send(f)}"
        "</script>",
        pct, state);

    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

// Validates GIF87a/GIF89a on the first chunk before erasing flash; header magic
// is written only on commit so interrupted uploads are never played.
static esp_err_t upload_handler(httpd_req_t *req)
{
    size_t max_sz = gif_store_max_size();
    if (req->content_len <= 0 || (size_t)req->content_len > max_sz) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "Empty or too large (limit %u bytes). Shrink it with ttgo_helper.py --autofit first.",
                 (unsigned)max_sz);
        httpd_resp_set_status(req, "507 Insufficient Storage");
        httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    int total = req->content_len;
    int remaining = total;
    int done = 0;
    bool started = false;

    ESP_LOGI(TAG, "upload start: %d bytes", total);
    TickType_t t0 = xTaskGetTickCount();
    gif_set_upload_progress(true, 0, (uint32_t)total);
    // Let gif_task finish any in-flight flash read and enter the overlay loop.
    vTaskDelay(pdMS_TO_TICKS(60));

    while (remaining > 0) {
        int chunk = remaining < (int)sizeof(s_rx_buf) ? remaining : (int)sizeof(s_rx_buf);
        int got = httpd_req_recv(req, s_rx_buf, chunk);
        if (got <= 0) {
            if (started) gif_store_abort();
            gif_set_upload_progress(false, 0, 0);
            ESP_LOGW(TAG, "upload aborted after %d bytes (client vanished)", done);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "client vanished mid-upload");
            return ESP_OK;
        }

        if (!started) {
            if (got < 6 || (memcmp(s_rx_buf, "GIF87a", 6) && memcmp(s_rx_buf, "GIF89a", 6))) {
                gif_set_upload_progress(false, 0, 0);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not a GIF file");
                return ESP_OK;
            }
            if (gif_store_begin_write((uint32_t)total) != ESP_OK) {
                gif_set_upload_progress(false, 0, 0);
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "flash erase failed");
                return ESP_OK;
            }
            started = true;
        }

        if (gif_store_write(s_rx_buf, (size_t)got) != ESP_OK) {
            gif_store_abort();
            gif_set_upload_progress(false, 0, 0);
            ESP_LOGE(TAG, "flash write failed at %d bytes", done);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "flash write failed");
            return ESP_OK;
        }

        remaining -= got;
        done += got;
        gif_set_upload_progress(true, (uint32_t)done, (uint32_t)total);
        if (done % 524288 < (int)sizeof(s_rx_buf))
            ESP_LOGI(TAG, "upload %d/%d bytes", done, total);
    }

    if (!started || gif_store_commit() != ESP_OK) {
        gif_store_abort();
        gif_set_upload_progress(false, 0, 0);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "commit failed");
        return ESP_OK;
    }

    uint32_t elapsed_ms = (xTaskGetTickCount() - t0) * portTICK_PERIOD_MS;
    if (elapsed_ms == 0) elapsed_ms = 1;
    ESP_LOGI(TAG, "upload done: %d bytes in %u ms (%u KB/s)",
             done, (unsigned)elapsed_ms, (unsigned)((uint64_t)done * 1000ULL / 1024ULL / elapsed_ms));

    gif_set_upload_progress(false, 0, 0);
    xEventGroupSetBits(gif_event_group(), GIF_BIT_RELOAD); // hot-swap without a reboot

    char ok_msg[96];
    snprintf(ok_msg, sizeof(ok_msg), "OK. Stored %d bytes in %.1fs (%.0f KB/s).",
             done, elapsed_ms / 1000.0f, (done / 1024.0f) / (elapsed_ms / 1000.0f));
    httpd_resp_send(req, ok_msg, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t debug_handler(httpd_req_t *req)
{
    char buf[192];
    uint32_t sz = 0;
    int have_gif = gif_store_get_size(&sz) ? 1 : 0;
    int n = snprintf(buf, sizeof(buf),
                     "reset_reason=%d uptime_s=%lu gif=%d gif_size=%u gif_max=%u",
                     (int)esp_reset_reason(),
                     (unsigned long)(xTaskGetTickCount() / configTICK_RATE_HZ),
                     have_gif, (unsigned)sz, (unsigned)gif_store_max_size());
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, buf, n);
}

void web_server_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.core_id = 0;       // keep the web task off the render core
    cfg.stack_size = 8192;

    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));

    httpd_uri_t root   = { .uri = "/",       .method = HTTP_GET,  .handler = root_handler };
    httpd_uri_t upload = { .uri = "/upload", .method = HTTP_POST, .handler = upload_handler };
    httpd_uri_t debug  = { .uri = "/debug",  .method = HTTP_GET,  .handler = debug_handler };
    httpd_register_uri_handler(server, &root);
    httpd_register_uri_handler(server, &upload);
    httpd_register_uri_handler(server, &debug);

    ESP_LOGI(TAG, "HTTP server up: http://192.168.4.1/");
}
