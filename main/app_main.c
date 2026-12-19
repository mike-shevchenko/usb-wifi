#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "display.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "network.h"
#include "nvs_flash.h"
#include "ota.h"
#include "settings.h"
#include "storage.h"

#define BOOT_BUTTON_GPIO 0
#define LONG_PRESS_MS 3000

static const char *kTag = "main";
static settings_t s_settings;

static void show_status(void)
{
    static char previous[160];
    char current[160];
    char address[16];
    network_ip_address(address, sizeof(address));
    snprintf(current, sizeof(current), "%d|%s|%s|%s|%" PRIu64 "|%" PRIu64 "|%s|%s",
        s_settings.run_mode, network_state(), address, storage_error(),
        storage_capacity_bytes(), storage_free_bytes(), storage_media_name(), storage_fat_name());
    if (strcmp(previous, current) == 0) {
        return;
    }
    strlcpy(previous, current, sizeof(previous));
    display_clear();
    display_write_line(0, "USB WIFI DRIVE", DISPLAY_COLOR_CYAN);
    display_write_line(1, s_settings.run_mode == SETTINGS_RUN_USB ? "MODE: USB MSC" :
        "MODE: WEBDAV", DISPLAY_COLOR_GREEN);

    char line[64];
    snprintf(line, sizeof(line), "%s", storage_media_name());
    display_write_line(3, line, DISPLAY_COLOR_WHITE);
    snprintf(line, sizeof(line), "%s %llu MB", storage_fat_name(),
        (unsigned long long)(storage_capacity_bytes() / (1024 * 1024)));
    display_write_line(4, line, DISPLAY_COLOR_WHITE);
    if (s_settings.run_mode == SETTINGS_RUN_NETWORK && storage_is_ready()) {
        snprintf(line, sizeof(line), "FREE %llu MB",
            (unsigned long long)(storage_free_bytes() / (1024 * 1024)));
        display_write_line(5, line, DISPLAY_COLOR_WHITE);
    }

    display_write_line(7, network_state(), DISPLAY_COLOR_YELLOW);
    display_write_line(8, address, DISPLAY_COLOR_CYAN);
    if (network_ap_active()) {
        display_write_line(9, CONFIG_USB_WIFI_AP_SSID, DISPLAY_COLOR_WHITE);
        display_write_line(10, "CFG: /__CONFIG", DISPLAY_COLOR_WHITE);
    } else if (network_station_connected()) {
        display_write_line(9, "USB-WIFI.LOCAL", DISPLAY_COLOR_WHITE);
    }
    if (!network_station_connected() && network_disconnect_reason() != 0) {
        snprintf(line, sizeof(line), "WIFI ERR: %d", network_disconnect_reason());
        display_write_line(10, line, DISPLAY_COLOR_RED);
    }

    if (!storage_is_ready()) {
        display_write_line(12, "STORAGE ERROR", DISPLAY_COLOR_RED);
        display_write_line(13, "OPEN CONFIG PAGE", DISPLAY_COLOR_YELLOW);
    } else if (s_settings.run_mode == SETTINGS_RUN_USB) {
        display_write_line(12, "GOTEK READY", DISPLAY_COLOR_GREEN);
        display_write_line(13, "WEBDAV PAUSED", DISPLAY_COLOR_YELLOW);
        display_write_line(14, "EJECT HOST", DISPLAY_COLOR_YELLOW);
    } else {
        display_write_line(12, "WEBDAV PORT 80", DISPLAY_COLOR_GREEN);
        display_write_line(13, "AI: /__CONTROL", DISPLAY_COLOR_WHITE);
    }
    display_write_line(16, "BOOT: SWITCH", DISPLAY_COLOR_WHITE);
    display_write_line(17, "HOLD: SETUP AP", DISPLAY_COLOR_WHITE);
    display_present();
}

static void restart_for_mode(settings_run_mode_t mode)
{
    display_clear();
    display_write_line(3, "RESTARTING", DISPLAY_COLOR_YELLOW);
    display_write_line(5, mode == SETTINGS_RUN_USB ? "USB MSC MODE" : "WEBDAV MODE",
        DISPLAY_COLOR_GREEN);
    display_present();
    if (settings_set_run_mode(mode) != ESP_OK) {
        ESP_LOGE(kTag, "Cannot persist mode");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static void restart_for_setup(void)
{
    display_clear();
    display_write_line(3, "SETUP AP", DISPLAY_COLOR_YELLOW);
    display_write_line(5, "RESTARTING", DISPLAY_COLOR_YELLOW);
    display_present();
    if (settings_request_setup() != ESP_OK) {
        ESP_LOGE(kTag, "Cannot request setup AP");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static void poll_button(void)
{
    static bool ready;
    static bool pressed;
    static bool long_press;
    static TickType_t press_started;

    if (!ready) {
        if (gpio_get_level(BOOT_BUTTON_GPIO) != 0) {
            ready = true;
        }
        return;
    }
    if (gpio_get_level(BOOT_BUTTON_GPIO) == 0) {
        if (!pressed) {
            pressed = true;
            long_press = false;
            press_started = xTaskGetTickCount();
        } else if (!long_press &&
            xTaskGetTickCount() - press_started >= pdMS_TO_TICKS(LONG_PRESS_MS)) {
            long_press = true;
            restart_for_setup();
        }
    } else if (pressed) {
        if (!long_press) {
            restart_for_mode(s_settings.run_mode == SETTINGS_RUN_USB
                ? SETTINGS_RUN_NETWORK : SETTINGS_RUN_USB);
        }
        pressed = false;
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(settings_load(&s_settings));
    ESP_ERROR_CHECK(display_init());
    gpio_set_direction(BOOT_BUTTON_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BOOT_BUTTON_GPIO, GPIO_PULLUP_ONLY);

    display_write_line(0, "USB WIFI DRIVE", DISPLAY_COLOR_CYAN);
    display_write_line(3, "PREPARING FAT", DISPLAY_COLOR_YELLOW);
    display_present();
    err = storage_init(&s_settings);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Storage unavailable: %s", storage_error());
    } else if (s_settings.run_mode == SETTINGS_RUN_USB) {
        ESP_ERROR_CHECK(storage_expose_usb());
    }

    err = network_start(&s_settings);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Network initialization failed: %s", esp_err_to_name(err));
    } else if (s_settings.force_ap) {
        ESP_ERROR_CHECK(settings_clear_setup());
    }

    bool network_ready = err == ESP_OK;
    while (true) {
        if (network_ready && storage_is_ready() &&
            (network_station_connected() || network_ap_active())) {
            ota_confirm_if_ready();
        }
        poll_button();
        show_status();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
