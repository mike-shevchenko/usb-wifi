#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "settings.h"

#define STORAGE_BASE_PATH "/data"

typedef struct {
    uint32_t count;
    uint32_t max_us;
    uint64_t total_us;
} storage_io_metric_t;

typedef struct {
    storage_io_metric_t usb_read;
    storage_io_metric_t usb_write;
    storage_io_metric_t fat_read;
    storage_io_metric_t fat_write;
    storage_io_metric_t fat_lock;
    storage_io_metric_t sd_read;
    storage_io_metric_t sd_write;
    storage_io_metric_t wl_read;
    storage_io_metric_t wl_write;
    storage_io_metric_t wl_erase;
    uint32_t queue_count;
    uint32_t queue_high_water;
    uint32_t queue_flushed;
    uint32_t queue_errors;
    uint32_t queue_last_error;
    uint32_t queue_batches;
    uint32_t queue_full_pages;
    uint32_t queue_full_events;
    storage_io_metric_t queue_read_lock;
    uint32_t usb_idle_ms;
    bool usb_io_seen;
    uint32_t usb_write_idle_ms;
    bool usb_write_io_seen;
} storage_metrics_t;

esp_err_t storage_init(const settings_t *settings);
esp_err_t storage_expose_usb(void);
esp_err_t storage_flush(void);
void storage_pause_writes(void);
void storage_resume_writes(void);
esp_err_t storage_replug(void);
bool storage_is_ready(void);
bool storage_is_sd(void);
const char *storage_media_name(void);
const char *storage_fat_name(void);
uint64_t storage_capacity_bytes(void);
uint64_t storage_free_bytes(void);
void storage_get_metrics(storage_metrics_t *metrics);
void storage_note_changed(void);
const char *storage_error(void);
