/*
 * USB mass-storage integration is based on Espressif's ESP-IDF tusb_msc example.
 * SPDX-License-Identifier: MIT
 */

#include "storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "diskio_wl.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"
#include "spi_flash_mmap.h"
#include "tinyusb.h"
#include "tusb_msc_storage.h"
#include "wear_levelling.h"
#include "write_queue.h"

#define SD_PIN_CLK 14
#define SD_PIN_CMD 15
#define SD_PIN_D0 16
#define SD_PIN_D1 18
#define SD_PIN_D2 17
#define SD_PIN_D3 21
#define USB_ENDPOINT_MSC 1
#define USB_DESCRIPTOR_LENGTH (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)

static const char *kTag = "storage";
static wl_handle_t s_wl_handle = WL_INVALID_HANDLE;
static sdmmc_card_t *s_card;
static bool s_is_sd;
static bool s_ready;
static bool s_usb_exposed;
static bool s_write_queue;
static uint8_t s_fat_type;
static uint64_t s_free_bytes;
static bool s_free_valid;
static char s_serial[13];
static char s_error[160];
static portMUX_TYPE s_metrics_lock = portMUX_INITIALIZER_UNLOCKED;
static storage_metrics_t s_metrics;
static uint32_t s_last_usb_io_ms;
static bool s_usb_io_seen;
static uint32_t s_last_usb_write_ms;
static bool s_usb_write_io_seen;

static tusb_desc_device_t s_device_descriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303A,
    .idProduct = 0x4002,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

static const uint8_t s_configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, USB_DESCRIPTOR_LENGTH, 0, 100),
    TUD_MSC_DESCRIPTOR(0, 0, USB_ENDPOINT_MSC, 0x80 | USB_ENDPOINT_MSC, 64),
};

static char const *s_string_descriptors[] = {
    (const char[]){0x09, 0x04},
    "ESP32-S3",
    "USB WiFi Drive",
    s_serial,
};

static void set_error(const char *message)
{
    strlcpy(s_error, message, sizeof(s_error));
}

static void record_metric(storage_io_metric_t *metric, int64_t started)
{
    uint32_t elapsed = (uint32_t)(esp_timer_get_time() - started);
    portENTER_CRITICAL(&s_metrics_lock);
    ++metric->count;
    metric->total_us += elapsed;
    if (elapsed > metric->max_us) {
        metric->max_us = elapsed;
    }
    portEXIT_CRITICAL(&s_metrics_lock);
}

static void note_usb_io(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_metrics_lock);
    s_last_usb_io_ms = now;
    s_usb_io_seen = true;
    portEXIT_CRITICAL(&s_metrics_lock);
}

esp_err_t __real_wl_read(wl_handle_t handle, size_t src_addr, void *dest, size_t size);
esp_err_t __real_wl_write(wl_handle_t handle, size_t dest_addr, const void *src, size_t size);
esp_err_t __real_wl_erase_range(wl_handle_t handle, size_t start_addr, size_t size);

// Wear leveling maps each 4 KB page independently, so a request must not cross a virtual page.
esp_err_t __wrap_wl_read(wl_handle_t handle, size_t src_addr, void *dest, size_t size)
{
    int64_t started = esp_timer_get_time();
    esp_err_t err = ESP_OK;
    while (size > 0) {
        size_t chunk = SPI_FLASH_SEC_SIZE - src_addr % SPI_FLASH_SEC_SIZE;
        if (chunk > size) {
            chunk = size;
        }
        err = __real_wl_read(handle, src_addr, dest, chunk);
        if (err != ESP_OK) {
            break;
        }
        src_addr += chunk;
        dest = (uint8_t *)dest + chunk;
        size -= chunk;
    }
    record_metric(&s_metrics.wl_read, started);
    return err;
}

esp_err_t __wrap_wl_write(wl_handle_t handle, size_t dest_addr, const void *src, size_t size)
{
    int64_t started = esp_timer_get_time();
    esp_err_t err = ESP_OK;
    while (size > 0) {
        size_t chunk = SPI_FLASH_SEC_SIZE - dest_addr % SPI_FLASH_SEC_SIZE;
        if (chunk > size) {
            chunk = size;
        }
        err = __real_wl_write(handle, dest_addr, src, chunk);
        if (err != ESP_OK) {
            break;
        }
        dest_addr += chunk;
        src = (const uint8_t *)src + chunk;
        size -= chunk;
    }
    record_metric(&s_metrics.wl_write, started);
    return err;
}

esp_err_t __wrap_wl_erase_range(wl_handle_t handle, size_t start_addr, size_t size)
{
    int64_t started = esp_timer_get_time();
    esp_err_t err = __real_wl_erase_range(handle, start_addr, size);
    record_metric(&s_metrics.wl_erase, started);
    return err;
}

FRESULT __real_f_read(FIL *file, void *buffer, UINT size, UINT *read);
FRESULT __real_f_write(FIL *file, const void *buffer, UINT size, UINT *written);
int __real_ff_mutex_take(int volume);

FRESULT __wrap_f_read(FIL *file, void *buffer, UINT size, UINT *read)
{
    int64_t started = esp_timer_get_time();
    FRESULT result = __real_f_read(file, buffer, size, read);
    record_metric(&s_metrics.fat_read, started);
    return result;
}

FRESULT __wrap_f_write(FIL *file, const void *buffer, UINT size, UINT *written)
{
    int64_t started = esp_timer_get_time();
    FRESULT result = __real_f_write(file, buffer, size, written);
    record_metric(&s_metrics.fat_write, started);
    return result;
}

int __wrap_ff_mutex_take(int volume)
{
    int64_t started = esp_timer_get_time();
    int result = __real_ff_mutex_take(volume);
    record_metric(&s_metrics.fat_lock, started);
    return result;
}

esp_err_t __real_sdmmc_read_sectors(sdmmc_card_t *card, void *buffer,
    size_t start_sector, size_t sector_count);
esp_err_t __real_sdmmc_write_sectors(sdmmc_card_t *card, const void *buffer,
    size_t start_sector, size_t sector_count);

esp_err_t __wrap_sdmmc_read_sectors(sdmmc_card_t *card, void *buffer,
    size_t start_sector, size_t sector_count)
{
    int64_t started = esp_timer_get_time();
    esp_err_t result = __real_sdmmc_read_sectors(card, buffer, start_sector, sector_count);
    record_metric(&s_metrics.sd_read, started);
    return result;
}

esp_err_t __wrap_sdmmc_write_sectors(sdmmc_card_t *card, const void *buffer,
    size_t start_sector, size_t sector_count)
{
    int64_t started = esp_timer_get_time();
    esp_err_t result = __real_sdmmc_write_sectors(card, buffer, start_sector, sector_count);
    record_metric(&s_metrics.sd_write, started);
    return result;
}

static esp_err_t usb_read(uint32_t lba, uint32_t offset, void *buffer, uint32_t size)
{
    if (!s_ready || !s_usb_exposed || !tinyusb_msc_storage_in_use_by_usb_host()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t sector_size = tinyusb_msc_storage_get_sector_size();
    uint64_t address = (uint64_t)lba * sector_size + offset;
    uint64_t capacity = (uint64_t)tinyusb_msc_storage_get_sector_count() * sector_size;
    if (offset >= sector_size || size == 0 || address + size > capacity) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_write_queue) {
        if (offset != 0 || size % sector_size != 0) {
            return ESP_ERR_INVALID_ARG;
        }
        return write_queue_read(lba, buffer, size / sector_size);
    }
    if (s_is_sd) {
        if (offset != 0 || size % sector_size != 0) {
            return ESP_ERR_INVALID_ARG;
        }
        return sdmmc_read_sectors(s_card, buffer, lba, size / sector_size);
    }
    return wl_read(s_wl_handle, address, buffer, size);
}

static esp_err_t usb_write(uint32_t lba, uint32_t offset, const void *buffer, uint32_t size)
{
    if (!s_ready || !s_usb_exposed || !tinyusb_msc_storage_in_use_by_usb_host()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t sector_size = tinyusb_msc_storage_get_sector_size();
    uint64_t address = (uint64_t)lba * sector_size + offset;
    uint64_t capacity = (uint64_t)tinyusb_msc_storage_get_sector_count() * sector_size;
    if (offset != 0 || size == 0 || size % sector_size != 0 || address + size > capacity) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_write_queue) {
        return write_queue_write(lba, buffer, size / sector_size);
    }
    if (s_is_sd) {
        return sdmmc_write_sectors(s_card, buffer, lba, size / sector_size);
    }
    esp_err_t err = wl_erase_range(s_wl_handle, address, size);
    if (err == ESP_OK) {
        err = wl_write(s_wl_handle, address, buffer, size);
    }
    return err;
}

static void note_usb_write(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_metrics_lock);
    s_last_usb_write_ms = now;
    s_usb_write_io_seen = true;
    portEXIT_CRITICAL(&s_metrics_lock);
}

// Report medium and delayed queue failures through SCSI return codes.
int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
    void *buffer, uint32_t bufsize)
{
    (void)lun;
    note_usb_io();
    int64_t started = esp_timer_get_time();
    esp_err_t err = usb_read(lba, offset, buffer, bufsize);
    record_metric(&s_metrics.usb_read, started);
    return err == ESP_OK ? (int32_t)bufsize : -1;
}

int32_t __wrap_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
    uint8_t *buffer, uint32_t bufsize)
{
    (void)lun;
    note_usb_io();
    note_usb_write();
    int64_t started = esp_timer_get_time();
    esp_err_t err = usb_write(lba, offset, buffer, bufsize);
    record_metric(&s_metrics.usb_write, started);
    return err == ESP_OK ? (int32_t)bufsize : -1;
}

esp_err_t __real_tinyusb_msc_storage_mount(const char *base_path);
esp_err_t __real_tinyusb_msc_storage_unmount(void);
bool __real_tud_msc_test_unit_ready_cb(uint8_t lun);
bool __real_tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition,
    bool start, bool load_eject);
int32_t __real_tud_msc_scsi_cb(uint8_t lun, uint8_t const command[16],
    void *buffer, uint16_t bufsize);

esp_err_t __wrap_tinyusb_msc_storage_mount(const char *base_path)
{
    storage_pause_writes();
    esp_err_t err = storage_flush();
    if (err != ESP_OK) {
        storage_resume_writes();
        return err;
    }
    err = __real_tinyusb_msc_storage_mount(base_path);
    if (err != ESP_OK) {
        storage_resume_writes();
    }
    return err;
}

esp_err_t __wrap_tinyusb_msc_storage_unmount(void)
{
    esp_err_t err = __real_tinyusb_msc_storage_unmount();
    if (err == ESP_OK) {
        storage_resume_writes();
    }
    return err;
}

bool __wrap_tud_msc_test_unit_ready_cb(uint8_t lun)
{
    if (s_write_queue && write_queue_take_error() != ESP_OK) {
        return false;
    }
    return __real_tud_msc_test_unit_ready_cb(lun);
}

bool __wrap_tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition,
    bool start, bool load_eject)
{
    if (load_eject && !start) {
        storage_pause_writes();
        if (storage_flush() != ESP_OK) {
            storage_resume_writes();
            return false;
        }
    } else if (load_eject && start) {
        storage_resume_writes();
    }
    return __real_tud_msc_start_stop_cb(lun, power_condition, start, load_eject);
}

int32_t __wrap_tud_msc_scsi_cb(uint8_t lun, uint8_t const command[16],
    void *buffer, uint16_t bufsize)
{
    if (command[0] == 0x35) {
        return storage_flush() == ESP_OK ? 0 : -1;
    }
    return __real_tud_msc_scsi_cb(lun, command, buffer, bufsize);
}

static esp_err_t init_sd(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = CONFIG_USB_WIFI_SD_FREQUENCY_KHZ;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = SD_PIN_CLK;
    slot.cmd = SD_PIN_CMD;
    slot.d0 = SD_PIN_D0;
    slot.d1 = SD_PIN_D1;
    slot.d2 = SD_PIN_D2;
    slot.d3 = SD_PIN_D3;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = host.init();
    if (err != ESP_OK) {
        return err;
    }
    err = sdmmc_host_init_slot(host.slot, &slot);
    if (err != ESP_OK) {
        host.deinit();
        return err;
    }

    s_card = calloc(1, sizeof(*s_card));
    if (!s_card) {
        host.deinit();
        return ESP_ERR_NO_MEM;
    }
    err = sdmmc_card_init(&host, s_card);
    if (err != ESP_OK) {
        free(s_card);
        s_card = NULL;
        host.deinit();
        return err;
    }
    s_is_sd = true;
    return ESP_OK;
}

static esp_err_t init_internal(void)
{
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "storage");
    if (!partition) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = wl_mount(partition, &s_wl_handle);
    if (err == ESP_OK) {
        s_is_sd = false;
    }
    return err;
}

static esp_err_t register_disk(uint8_t *pdrv)
{
    BYTE drive;
    esp_err_t err = ff_diskio_get_drive(&drive);
    if (err != ESP_OK) {
        return err;
    }
    if (s_is_sd) {
        ff_diskio_register_sdmmc(drive, s_card);
        ff_sdmmc_set_disk_status_check(drive, false);
    } else {
        err = ff_diskio_register_wl_partition(drive, s_wl_handle);
    }
    if (err != ESP_OK) {
        return err;
    }
    *pdrv = drive;
    return ESP_OK;
}

static void unregister_disk(uint8_t pdrv)
{
    char drive[3] = {(char)('0' + pdrv), ':', '\0'};
    f_mount(NULL, drive, 0);
    if (!s_is_sd) {
        ff_diskio_clear_pdrv_wl(s_wl_handle);
    }
    ff_diskio_unregister(pdrv);
}

static uint8_t requested_fat(const settings_t *settings)
{
    if (settings->fat == SETTINGS_FAT16) {
        return FS_FAT16;
    }
    if (settings->fat == SETTINGS_FAT32) {
        return FS_FAT32;
    }
    return s_is_sd ? FS_FAT32 : FS_FAT16;
}

static esp_err_t prepare_filesystem(const settings_t *settings)
{
    uint8_t pdrv;
    esp_err_t err = register_disk(&pdrv);
    if (err != ESP_OK) {
        return err;
    }

    char drive[3] = {(char)('0' + pdrv), ':', '\0'};
    FATFS *fs = ff_memalloc(sizeof(*fs));
    if (!fs) {
        unregister_disk(pdrv);
        return ESP_ERR_NO_MEM;
    }

    FRESULT result = f_mount(fs, drive, 1);
    bool format = settings->format_pending;
    if (!format && result != FR_OK && !s_is_sd &&
        (result == FR_NO_FILESYSTEM || result == FR_INT_ERR)) {
        format = true;
    }

    if (format) {
        f_mount(NULL, drive, 0);
        const uint8_t fat_type = requested_fat(settings);
        MKFS_PARM options = {
            .fmt = (fat_type == FS_FAT32 ? FM_FAT32 : FM_FAT) | FM_SFD,
            .n_fat = 2,
            .align = 0,
            .n_root = 0,
            .au_size = 0,
        };
        void *work = ff_memalloc(4096);
        if (!work) {
            ff_memfree(fs);
            unregister_disk(pdrv);
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGW(kTag, "Formatting %s as %s; all data will be erased",
            s_is_sd ? "SD card" : "internal flash", fat_type == FS_FAT32 ? "FAT32" : "FAT16");
        result = f_mkfs(drive, &options, work, 4096);
        ff_memfree(work);
        if (result == FR_OK) {
            result = f_mount(fs, drive, 1);
        }
    }

    if (result != FR_OK) {
        snprintf(s_error, sizeof(s_error), "FAT mount/format failed: FatFS error %d", result);
        ff_memfree(fs);
        unregister_disk(pdrv);
        return ESP_FAIL;
    }
    s_fat_type = fs->fs_type;
    f_mount(NULL, drive, 0);
    ff_memfree(fs);
    unregister_disk(pdrv);
    return ESP_OK;
}

static esp_err_t init_tinyusb_storage(void)
{
    if (s_is_sd) {
        const tinyusb_msc_sdmmc_config_t config = {
            .card = s_card,
            .mount_config = {
                .max_files = 8,
                .format_if_mount_failed = false,
                .disk_status_check_enable = false,
            },
        };
        return tinyusb_msc_storage_init_sdmmc(&config);
    }

    const tinyusb_msc_spiflash_config_t config = {
        .wl_handle = s_wl_handle,
        .mount_config = {
            .max_files = 8,
            .format_if_mount_failed = false,
        },
    };
    return tinyusb_msc_storage_init_spiflash(&config);
}

static esp_err_t mount_application(bool *geometry_valid)
{
    esp_err_t err = tinyusb_msc_storage_mount(STORAGE_BASE_PATH);
    if (err != ESP_OK) {
        return err;
    }
    DWORD free_clusters;
    FATFS *fs;
    if (f_getfree("0:", &free_clusters, &fs) != FR_OK) {
        return ESP_FAIL;
    }
    s_fat_type = fs->fs_type;
    s_free_bytes = (uint64_t)free_clusters * fs->csize * FF_MAX_SS;
    s_free_valid = true;
    uint64_t fat_data_bytes = (uint64_t)(fs->n_fatent - 2) * fs->csize * FF_MAX_SS;
    uint64_t capacity = (uint64_t)tinyusb_msc_storage_get_sector_count() *
        tinyusb_msc_storage_get_sector_size();
    *geometry_valid = capacity > 0 && fat_data_bytes <= capacity;
    if (!*geometry_valid) {
        ESP_LOGE(kTag, "FAT data area %llu bytes exceeds USB capacity %llu bytes",
            (unsigned long long)fat_data_bytes, (unsigned long long)capacity);
    }
    return ESP_OK;
}

esp_err_t storage_init(const settings_t *settings)
{
    s_ready = false;
    s_free_valid = false;
    s_error[0] = '\0';
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) {
        return err;
    }
    snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    err = ESP_FAIL;
    if (settings->media != SETTINGS_MEDIA_INTERNAL) {
        err = init_sd();
        if (err != ESP_OK && settings->media == SETTINGS_MEDIA_SD) {
            set_error("SD card initialization failed; check the card and connections");
            return err;
        }
    }
    if (settings->media == SETTINGS_MEDIA_INTERNAL ||
        (settings->media == SETTINGS_MEDIA_AUTO && err != ESP_OK)) {
        err = init_internal();
        if (err != ESP_OK) {
            set_error("Internal FAT partition initialization failed");
            return err;
        }
    }

    bool repair_geometry = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        settings_t effective = *settings;
        effective.format_pending = effective.format_pending || repair_geometry;
        err = prepare_filesystem(&effective);
        if (err != ESP_OK) {
            return err;
        }
        err = init_tinyusb_storage();
        if (err == ESP_OK) {
            bool geometry_valid;
            err = mount_application(&geometry_valid);
            if (err == ESP_OK && geometry_valid) {
                s_ready = true;
                break;
            }
            if (err == ESP_OK && !s_is_sd && !repair_geometry) {
                ESP_LOGW(kTag, "Reformatting the dedicated internal partition to repair geometry");
                repair_geometry = true;
            } else {
                set_error("FAT geometry exceeds the accessible storage capacity");
            }
            tinyusb_msc_storage_unmount();
        }
        tinyusb_msc_storage_deinit();
        if (s_ready || !repair_geometry) {
            break;
        }
    }
    if (!s_ready) {
        if (!s_error[0]) {
            set_error("TinyUSB could not mount the FAT volume");
        }
        return err == ESP_OK ? ESP_FAIL : err;
    }

    if (settings->format_pending) {
        err = settings_clear_format_pending();
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "Cannot clear format request: %s", esp_err_to_name(err));
        }
    }
    ESP_LOGI(kTag, "%s ready: %u sectors of %u bytes, %s",
        storage_media_name(), (unsigned)tinyusb_msc_storage_get_sector_count(),
        (unsigned)tinyusb_msc_storage_get_sector_size(), storage_fat_name());
    return ESP_OK;
}

esp_err_t storage_expose_usb(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = tinyusb_msc_storage_unmount();
    if (err != ESP_OK) {
        return err;
    }

    esp_err_t queue_err = write_queue_init(s_wl_handle, s_card);
    s_write_queue = queue_err == ESP_OK;
    if (queue_err != ESP_OK) {
        ESP_LOGW(kTag, "PSRAM write queue unavailable: %s; using synchronous writes",
            esp_err_to_name(queue_err));
    }

    const tinyusb_config_t config = {
        .device_descriptor = &s_device_descriptor,
        .string_descriptor = s_string_descriptors,
        .string_descriptor_count = sizeof(s_string_descriptors) / sizeof(s_string_descriptors[0]),
        .external_phy = false,
        .configuration_descriptor = s_configuration_descriptor,
    };
    err = tinyusb_driver_install(&config);
    s_usb_exposed = err == ESP_OK;
    return err;
}

void storage_pause_writes(void)
{
    if (s_write_queue) {
        write_queue_pause();
    }
}

void storage_resume_writes(void)
{
    if (s_write_queue) {
        write_queue_resume();
    }
}

esp_err_t storage_flush(void)
{
    return s_write_queue ? write_queue_flush() : ESP_OK;
}

esp_err_t storage_replug(void)
{
    if (!s_ready || !s_usb_exposed) {
        return ESP_ERR_INVALID_STATE;
    }
    storage_pause_writes();
    esp_err_t err = storage_flush();
    if (err != ESP_OK) {
        storage_resume_writes();
        return err;
    }
    if (!tud_disconnect()) {
        storage_resume_writes();
        return ESP_FAIL;
    }
    ESP_LOGI(kTag, "USB disconnected for logical re-plug");
    vTaskDelay(pdMS_TO_TICKS(1000));
    if (!tud_connect()) {
        storage_resume_writes();
        return ESP_FAIL;
    }
    storage_resume_writes();
    ESP_LOGI(kTag, "USB reconnected");
    return ESP_OK;
}

bool storage_is_ready(void)
{
    return s_ready;
}

bool storage_is_sd(void)
{
    return s_is_sd;
}

const char *storage_media_name(void)
{
    return s_is_sd ? "SD card" : "Internal flash";
}

const char *storage_fat_name(void)
{
    if (s_fat_type == FS_FAT16) {
        return "FAT16";
    }
    if (s_fat_type == FS_FAT32) {
        return "FAT32";
    }
    if (s_fat_type == FS_FAT12) {
        return "FAT12";
    }
    return "Unknown";
}

uint64_t storage_capacity_bytes(void)
{
    if (!s_ready) {
        return 0;
    }
    return (uint64_t)tinyusb_msc_storage_get_sector_count() *
        tinyusb_msc_storage_get_sector_size();
}

uint64_t storage_free_bytes(void)
{
    if (!s_ready || tinyusb_msc_storage_in_use_by_usb_host()) {
        return 0;
    }
    if (!s_free_valid) {
        DWORD free_clusters;
        FATFS *fs;
        if (f_getfree("0:", &free_clusters, &fs) != FR_OK) {
            return 0;
        }
        s_free_bytes = (uint64_t)free_clusters * fs->csize * FF_MAX_SS;
        s_free_valid = true;
    }
    return s_free_bytes;
}

void storage_get_metrics(storage_metrics_t *metrics)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_metrics_lock);
    *metrics = s_metrics;
    metrics->usb_io_seen = s_usb_io_seen;
    metrics->usb_idle_ms = s_usb_io_seen ? now - s_last_usb_io_ms : 0;
    metrics->usb_write_io_seen = s_usb_write_io_seen;
    metrics->usb_write_idle_ms = s_usb_write_io_seen ? now - s_last_usb_write_ms : 0;
    portEXIT_CRITICAL(&s_metrics_lock);
    write_queue_stats_t stats;
    write_queue_get_stats(&stats);
    metrics->queue_count = stats.count;
    metrics->queue_high_water = stats.high_water;
    metrics->queue_flushed = stats.flushed;
    metrics->queue_errors = stats.errors;
    metrics->queue_last_error = stats.last_error;
    metrics->queue_batches = stats.batches;
    metrics->queue_full_pages = stats.full_pages;
    metrics->queue_full_events = stats.full_events;
    metrics->queue_read_lock.count = stats.read_lock_count;
    metrics->queue_read_lock.max_us = stats.read_lock_max_us;
    metrics->queue_read_lock.total_us = stats.read_lock_total_us;
}

void storage_note_changed(void)
{
    s_free_valid = false;
}

const char *storage_error(void)
{
    return s_error;
}
