#include "write_queue.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define QUEUE_SECTORS 8192
#define QUEUE_SECTOR_SIZE 512
#define QUEUE_PAGE_SECTORS 8
#define QUEUE_PAGE_SIZE (QUEUE_PAGE_SECTORS * QUEUE_SECTOR_SIZE)
#define QUEUE_IDLE_MS 1000
#define QUEUE_SPACE_TIMEOUT_US 2000000
#define QUEUE_FLUSH_TIMEOUT_MS 300000
#define QUEUE_RETRY_DELAY_US 1000000

static const char *kTag = "write_queue";

typedef struct {
    uint32_t lba;
    bool valid;
    bool flushing;
} queue_entry_t;

static queue_entry_t *s_entries;
static uint8_t *s_data;
static DMA_ATTR uint8_t s_flush_data[QUEUE_PAGE_SIZE];
static wl_handle_t s_handle = WL_INVALID_HANDLE;
static sdmmc_card_t *s_card;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_medium_lock;
static SemaphoreHandle_t s_wakeup;
static uint32_t s_head;
static uint32_t s_tail;
static uint32_t s_count;
static uint32_t s_high_water;
static uint32_t s_flushed;
static uint32_t s_batches;
static uint32_t s_full_pages;
static uint32_t s_full_events;
static uint32_t s_read_lock_count;
static uint32_t s_read_lock_max_us;
static uint64_t s_read_lock_total_us;
static uint32_t s_errors;
static esp_err_t s_last_error;
static esp_err_t s_pending_error;
static uint32_t s_last_activity_ms;
static int64_t s_retry_after;
static bool s_force_flush;
static bool s_accepting;
static bool s_ready;

static void touch_host_activity(void)
{
    s_last_activity_ms = (uint32_t)(esp_timer_get_time() / 1000);
}

static void wake_worker(void)
{
    xSemaphoreGive(s_wakeup);
}

static uint8_t *entry_data(uint32_t index)
{
    return s_data + (size_t)index * QUEUE_SECTOR_SIZE;
}

void write_queue_pause(void)
{
    if (!s_ready) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_accepting = false;
    xSemaphoreGive(s_lock);
}

void write_queue_resume(void)
{
    if (!s_ready) {
        return;
    }
    touch_host_activity();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_accepting = true;
    xSemaphoreGive(s_lock);
}

esp_err_t write_queue_take_error(void)
{
    if (!s_ready) {
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t error = s_pending_error;
    s_pending_error = ESP_OK;
    xSemaphoreGive(s_lock);
    return error;
}

static bool read_overlay(uint32_t lba, uint8_t *buffer)
{
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (uint32_t n = 0; n < s_count; ++n) {
        uint32_t index = (s_head + s_count - 1 - n) % QUEUE_SECTORS;
        const queue_entry_t *entry = &s_entries[index];
        if (entry->valid && entry->lba == lba) {
            memcpy(buffer, entry_data(index), QUEUE_SECTOR_SIZE);
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return found;
}

static void record_read_lock_wait(int64_t started)
{
    uint32_t elapsed = (uint32_t)(esp_timer_get_time() - started);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ++s_read_lock_count;
    s_read_lock_total_us += elapsed;
    if (elapsed > s_read_lock_max_us) {
        s_read_lock_max_us = elapsed;
    }
    xSemaphoreGive(s_lock);
}

esp_err_t write_queue_read(uint32_t lba, void *buffer, uint32_t sectors)
{
    touch_host_activity();
    esp_err_t error = write_queue_take_error();
    if (error != ESP_OK) {
        return error;
    }
    uint8_t *output = buffer;
    for (uint32_t sector = 0; sector < sectors; ++sector) {
        if (read_overlay(lba + sector, output)) {
            output += QUEUE_SECTOR_SIZE;
            continue;
        }
        int64_t lock_started = esp_timer_get_time();
        xSemaphoreTake(s_medium_lock, portMAX_DELAY);
        record_read_lock_wait(lock_started);
        if (s_card) {
            error = sdmmc_read_sectors(s_card, output, lba + sector, 1);
        } else {
            error = wl_read(s_handle, (size_t)(lba + sector) * QUEUE_SECTOR_SIZE,
                output, QUEUE_SECTOR_SIZE);
        }
        xSemaphoreGive(s_medium_lock);
        if (error != ESP_OK) {
            return error;
        }
        output += QUEUE_SECTOR_SIZE;
    }
    return ESP_OK;
}

static esp_err_t accept_sector(uint32_t lba, const uint8_t *data)
{
    bool accepted = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_accepting) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_count > 0) {
        uint32_t index = (s_tail + QUEUE_SECTORS - 1) % QUEUE_SECTORS;
        queue_entry_t *entry = &s_entries[index];
        if (entry->valid && !entry->flushing && entry->lba == lba) {
            memcpy(entry_data(index), data, QUEUE_SECTOR_SIZE);
            accepted = true;
        }
    }
    if (!accepted && s_count < QUEUE_SECTORS) {
        queue_entry_t *entry = &s_entries[s_tail];
        entry->lba = lba;
        entry->valid = true;
        entry->flushing = false;
        memcpy(entry_data(s_tail), data, QUEUE_SECTOR_SIZE);
        s_tail = (s_tail + 1) % QUEUE_SECTORS;
        ++s_count;
        if (s_count == QUEUE_SECTORS) {
            ++s_full_events;
        }
        if (s_count > s_high_water) {
            s_high_water = s_count;
        }
        accepted = true;
    }
    xSemaphoreGive(s_lock);
    return accepted ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t write_queue_write(uint32_t lba, const void *buffer, uint32_t sectors)
{
    touch_host_activity();
    esp_err_t error = write_queue_take_error();
    if (error != ESP_OK) {
        return error;
    }
    const uint8_t *input = buffer;
    for (uint32_t sector = 0; sector < sectors; ++sector) {
        int64_t deadline = esp_timer_get_time() + QUEUE_SPACE_TIMEOUT_US;
        while ((error = accept_sector(lba + sector, input)) == ESP_ERR_TIMEOUT) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_force_flush = true;
            error = s_pending_error;
            xSemaphoreGive(s_lock);
            if (error != ESP_OK) {
                return error;
            }
            wake_worker();
            if (esp_timer_get_time() >= deadline) {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (error != ESP_OK) {
            return error;
        }
        input += QUEUE_SECTOR_SIZE;
        wake_worker();
    }
    return ESP_OK;
}

static uint32_t next_flush(uint32_t *lba)
{
    uint32_t sectors = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_count > 0 && !s_entries[s_head].flushing) {
        *lba = s_entries[s_head].lba;
        uint32_t limit = QUEUE_PAGE_SECTORS - *lba % QUEUE_PAGE_SECTORS;
        if (limit > s_count) {
            limit = s_count;
        }
        while (sectors < limit) {
            uint32_t index = (s_head + sectors) % QUEUE_SECTORS;
            queue_entry_t *entry = &s_entries[index];
            if (!entry->valid || entry->flushing || entry->lba != *lba + sectors) {
                break;
            }
            entry->flushing = true;
            memcpy(s_flush_data + (size_t)sectors * QUEUE_SECTOR_SIZE,
                entry_data(index), QUEUE_SECTOR_SIZE);
            ++sectors;
        }
    }
    xSemaphoreGive(s_lock);
    return sectors;
}

static void complete_flush(esp_err_t error, uint32_t sectors)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool full_page = sectors == QUEUE_PAGE_SECTORS &&
        s_entries[s_head].lba % QUEUE_PAGE_SECTORS == 0;
    for (uint32_t sector = 0; sector < sectors; ++sector) {
        uint32_t index = (s_head + sector) % QUEUE_SECTORS;
        s_entries[index].flushing = false;
    }
    if (error == ESP_OK) {
        for (uint32_t sector = 0; sector < sectors; ++sector) {
            s_entries[s_head].valid = false;
            s_head = (s_head + 1) % QUEUE_SECTORS;
            --s_count;
            ++s_flushed;
        }
        ++s_batches;
        if (full_page) {
            ++s_full_pages;
        }
        if (s_count == 0) {
            s_force_flush = false;
        }
    } else {
        ++s_errors;
        s_last_error = error;
        s_pending_error = error;
        s_force_flush = true;
        s_retry_after = esp_timer_get_time() + QUEUE_RETRY_DELAY_US;
    }
    xSemaphoreGive(s_lock);
}

static void flush_batch(uint32_t lba, uint32_t sectors)
{
    size_t address = (size_t)lba * QUEUE_SECTOR_SIZE;
    size_t size = (size_t)sectors * QUEUE_SECTOR_SIZE;
    xSemaphoreTake(s_medium_lock, portMAX_DELAY);
    esp_err_t error;
    if (s_card) {
        error = sdmmc_write_sectors(s_card, s_flush_data, lba, sectors);
    } else {
        error = wl_erase_range(s_handle, address, size);
        if (error == ESP_OK) {
            error = wl_write(s_handle, address, s_flush_data, size);
        }
    }
    complete_flush(error, sectors);
    xSemaphoreGive(s_medium_lock);
}

static void worker_task(void *argument)
{
    (void)argument;
    while (true) {
        xSemaphoreTake(s_wakeup, pdMS_TO_TICKS(100));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool can_flush = s_count > 0;
        int64_t now = esp_timer_get_time();
        uint32_t now_ms = (uint32_t)(now / 1000);
        if (!s_force_flush && now_ms - s_last_activity_ms < QUEUE_IDLE_MS) {
            can_flush = false;
        }
        if (now < s_retry_after) {
            can_flush = false;
        }
        xSemaphoreGive(s_lock);
        if (!can_flush) {
            continue;
        }
        uint32_t lba;
        uint32_t sectors = next_flush(&lba);
        if (sectors > 0) {
            flush_batch(lba, sectors);
        }
    }
}

esp_err_t write_queue_flush(void)
{
    if (!s_ready) {
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_force_flush = true;
    xSemaphoreGive(s_lock);
    wake_worker();
    int64_t deadline = esp_timer_get_time() + (int64_t)QUEUE_FLUSH_TIMEOUT_MS * 1000;
    while (true) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint32_t count = s_count;
        esp_err_t error = s_pending_error;
        if (error != ESP_OK) {
            s_pending_error = ESP_OK;
        }
        xSemaphoreGive(s_lock);
        if (error != ESP_OK) {
            return error;
        }
        if (count == 0) {
            return ESP_OK;
        }
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        wake_worker();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void write_queue_get_stats(write_queue_stats_t *stats)
{
    memset(stats, 0, sizeof(*stats));
    if (!s_ready) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    stats->count = s_count;
    stats->high_water = s_high_water;
    stats->flushed = s_flushed;
    stats->errors = s_errors;
    stats->last_error = (uint32_t)s_last_error;
    stats->batches = s_batches;
    stats->full_pages = s_full_pages;
    stats->full_events = s_full_events;
    stats->read_lock_count = s_read_lock_count;
    stats->read_lock_max_us = s_read_lock_max_us;
    stats->read_lock_total_us = s_read_lock_total_us;
    xSemaphoreGive(s_lock);
}

esp_err_t write_queue_init(wl_handle_t handle, sdmmc_card_t *card)
{
    if (s_ready) {
        return ESP_OK;
    }
    s_handle = handle;
    s_card = card;
    size_t entries_size = (size_t)QUEUE_SECTORS * sizeof(*s_entries);
    s_entries = heap_caps_malloc(entries_size, MALLOC_CAP_SPIRAM);
    s_data = heap_caps_malloc((size_t)QUEUE_SECTORS * QUEUE_SECTOR_SIZE,
        MALLOC_CAP_SPIRAM);
    if (!s_entries || !s_data) {
        heap_caps_free(s_entries);
        heap_caps_free(s_data);
        s_entries = NULL;
        s_data = NULL;
        return ESP_ERR_NO_MEM;
    }
    memset(s_entries, 0, entries_size);
    s_lock = xSemaphoreCreateMutex();
    s_medium_lock = xSemaphoreCreateMutex();
    s_wakeup = xSemaphoreCreateBinary();
    if (!s_lock || !s_medium_lock || !s_wakeup) {
        return ESP_ERR_NO_MEM;
    }
    s_last_activity_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_accepting = true;
    BaseType_t created = xTaskCreate(worker_task, "usb_write_queue", 4096,
        NULL, 5, NULL);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    ESP_LOGI(kTag, "Owned write queue for %s: %u sectors, %u bytes in PSRAM",
        s_card ? "SD card" : "internal flash", QUEUE_SECTORS,
        QUEUE_SECTORS * QUEUE_SECTOR_SIZE);
    return ESP_OK;
}
