#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "gif_store.h"

static const char *TAG = "gif_store";

#define PARTITION_LABEL "gifdata"
#define SECTOR_SIZE     4096U

typedef struct {
    uint32_t magic;
    uint32_t size;
    uint32_t reserved[2];
} gif_header_t;

_Static_assert(sizeof(gif_header_t) == GIF_STORE_HEADER_SIZE, "header must be 16 bytes");

static const esp_partition_t *s_part;
static uint32_t s_write_pos;
static uint32_t s_write_total;
static uint32_t s_write_done;
static uint32_t s_erased_end;
static bool s_writing;

esp_err_t gif_store_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, PARTITION_LABEL);
    if (!s_part) {
        ESP_LOGE(TAG, "partition '%s' not found", PARTITION_LABEL);
        return ESP_ERR_NOT_FOUND;
    }
    uint32_t sz = 0;
    if (gif_store_get_size(&sz)) {
        ESP_LOGI(TAG, "ready: %u bytes stored (max %u bytes)", (unsigned)sz, (unsigned)gif_store_max_size());
    } else {
        ESP_LOGI(TAG, "ready: empty (max %u bytes)", (unsigned)gif_store_max_size());
    }
    return ESP_OK;
}

size_t gif_store_max_size(void)
{
    if (!s_part || s_part->size <= GIF_STORE_HEADER_SIZE)
        return 0;
    return s_part->size - GIF_STORE_HEADER_SIZE;
}

bool gif_store_get_size(uint32_t *size_out)
{
    if (!s_part || s_writing)
        return false;
    gif_header_t hdr = {0};
    if (esp_partition_read(s_part, 0, &hdr, sizeof(hdr)) != ESP_OK)
        return false;
    if (hdr.magic != GIF_STORE_MAGIC || hdr.size == 0 || hdr.size > gif_store_max_size())
        return false;
    if (size_out)
        *size_out = hdr.size;
    return true;
}

esp_err_t gif_store_read(uint32_t offset, void *buf, size_t len)
{
    if (!s_part)
        return ESP_ERR_INVALID_STATE;
    return esp_partition_read(s_part, GIF_STORE_HEADER_SIZE + offset, buf, len);
}

static esp_err_t ensure_erased(uint32_t end_offset)
{
    if (end_offset <= s_erased_end)
        return ESP_OK;
    uint32_t aligned = (end_offset + SECTOR_SIZE - 1) & ~(SECTOR_SIZE - 1);
    if (aligned > s_part->size)
        aligned = s_part->size;
    esp_err_t err = esp_partition_erase_range(s_part, s_erased_end, aligned - s_erased_end);
    if (err == ESP_OK)
        s_erased_end = aligned;
    return err;
}

esp_err_t gif_store_begin_write(uint32_t total_size)
{
    if (!s_part)
        return ESP_ERR_INVALID_STATE;
    if (total_size == 0 || total_size > gif_store_max_size())
        return ESP_ERR_INVALID_SIZE;

    s_writing = true;
    s_write_total = total_size;
    s_write_done = 0;
    s_write_pos = GIF_STORE_HEADER_SIZE;
    s_erased_end = 0;

    // Erase the first sector now (leaves magic = 0xFFFFFFFF until commit).
    esp_err_t err = ensure_erased(GIF_STORE_HEADER_SIZE);
    if (err != ESP_OK) {
        s_writing = false;
        return err;
    }
    return ESP_OK;
}

esp_err_t gif_store_write(const void *data, size_t len)
{
    if (!s_writing || !s_part)
        return ESP_ERR_INVALID_STATE;
    if (s_write_done + len > s_write_total)
        return ESP_ERR_INVALID_SIZE;

    esp_err_t err = ensure_erased(s_write_pos + (uint32_t)len);
    if (err != ESP_OK)
        return err;

    err = esp_partition_write(s_part, s_write_pos, data, len);
    if (err != ESP_OK)
        return err;

    s_write_pos += (uint32_t)len;
    s_write_done += (uint32_t)len;
    return ESP_OK;
}

esp_err_t gif_store_commit(void)
{
    if (!s_writing || !s_part)
        return ESP_ERR_INVALID_STATE;
    if (s_write_done != s_write_total) {
        gif_store_abort();
        return ESP_ERR_INVALID_SIZE;
    }

    // Sector 0 was erased in begin_write; writing the header flips magic from
    // 0xFFFFFFFF -> GIF_STORE_MAGIC cleanly with no second erase.
    gif_header_t hdr = {
        .magic = GIF_STORE_MAGIC,
        .size = s_write_total,
        .reserved = {0, 0},
    };
    esp_err_t err = esp_partition_write(s_part, 0, &hdr, sizeof(hdr));
    s_writing = false;
    return err;
}

void gif_store_abort(void)
{
    // Sector 0 already holds magic=0xFFFFFFFF, so any partial payload is ignored.
    s_writing = false;
    s_write_done = 0;
    s_write_total = 0;
    s_write_pos = 0;
    s_erased_end = 0;
}
