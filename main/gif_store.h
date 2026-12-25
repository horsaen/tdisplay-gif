#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 16-byte header stored at offset 0 of the raw "gifdata" partition.
// Magic is written only on commit so an interrupted upload is never played.
#define GIF_STORE_HEADER_SIZE 16U
#define GIF_STORE_MAGIC       0x47494631U // "GIF1"

esp_err_t gif_store_init(void);
size_t gif_store_max_size(void);
bool gif_store_get_size(uint32_t *size_out);
esp_err_t gif_store_read(uint32_t offset, void *buf, size_t len);

// Caller must pause the GIF render task (via gif_set_upload_progress) first.
esp_err_t gif_store_begin_write(uint32_t total_size);
esp_err_t gif_store_write(const void *data, size_t len);
esp_err_t gif_store_commit(void);
void gif_store_abort(void);

#ifdef __cplusplus
}
#endif
