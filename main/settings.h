#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    SETTINGS_MEDIA_AUTO = 0,
    SETTINGS_MEDIA_INTERNAL = 1,
    SETTINGS_MEDIA_SD = 2,
} settings_media_t;

typedef enum {
    SETTINGS_FAT_AUTO = 0,
    SETTINGS_FAT16 = 1,
    SETTINGS_FAT32 = 2,
} settings_fat_t;

typedef enum {
    SETTINGS_RUN_NETWORK = 0,
    SETTINGS_RUN_USB = 1,
} settings_run_mode_t;

typedef struct {
    char ssid[33];
    char password[64];
    settings_media_t media;
    settings_fat_t fat;
    settings_run_mode_t run_mode;
    bool force_ap;
    bool format_pending;
} settings_t;

esp_err_t settings_load(settings_t *settings);
esp_err_t settings_save(const settings_t *settings);
esp_err_t settings_set_run_mode(settings_run_mode_t mode);
esp_err_t settings_request_setup(void);
esp_err_t settings_clear_setup(void);
esp_err_t settings_clear_format_pending(void);
