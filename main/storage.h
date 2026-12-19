#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "settings.h"

#define STORAGE_BASE_PATH "/data"

esp_err_t storage_init(const settings_t *settings);
esp_err_t storage_expose_usb(void);
esp_err_t storage_replug(void);
bool storage_is_ready(void);
bool storage_is_sd(void);
const char *storage_media_name(void);
const char *storage_fat_name(void);
uint64_t storage_capacity_bytes(void);
uint64_t storage_free_bytes(void);
void storage_note_changed(void);
const char *storage_error(void);
