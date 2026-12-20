#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdmmc_cmd.h"
#include "wear_levelling.h"

typedef struct {
    uint32_t count;
    uint32_t high_water;
    uint32_t flushed;
    uint32_t errors;
    uint32_t last_error;
    uint32_t batches;
    uint32_t full_pages;
    uint32_t full_events;
    uint32_t read_lock_count;
    uint32_t read_lock_max_us;
    uint64_t read_lock_total_us;
} write_queue_stats_t;

esp_err_t write_queue_init(wl_handle_t handle, sdmmc_card_t *card);
esp_err_t write_queue_read(uint32_t lba, void *buffer, uint32_t sectors);
esp_err_t write_queue_write(uint32_t lba, const void *buffer, uint32_t sectors);
esp_err_t write_queue_take_error(void);
void write_queue_pause(void);
void write_queue_resume(void);
esp_err_t write_queue_flush(void);
void write_queue_get_stats(write_queue_stats_t *stats);
