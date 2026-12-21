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
#define LONG_PRESS_MS 1000

static const char *kTag = "main";
static settings_t s_settings;

#if CONFIG_USB_WIFI_LARGE_FONT
typedef enum {
    UI_MAIN,
    UI_MENU,
    UI_INFO,
    UI_SETUP_AP,
} ui_screen_t;

static ui_screen_t s_ui_screen;
static int s_menu_selection;
static uint32_t s_scroll_offset;
#endif

#if !CONFIG_USB_WIFI_LARGE_FONT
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
        display_write_line(9, network_ap_ssid(), DISPLAY_COLOR_WHITE);
        display_write_line(10, "CFG: /-CONFIG", DISPLAY_COLOR_WHITE);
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
        display_write_line(13, "AI: /-CONTROL", DISPLAY_COLOR_WHITE);
    }
    display_write_line(16, "BOOT: SWITCH", DISPLAY_COLOR_WHITE);
    display_write_line(17, "HOLD: SETUP AP", DISPLAY_COLOR_WHITE);
    display_present();
}
#else

static const char *network_state_text(void)
{
    if (network_station_connected()) {
        return "Station";
    }
    if (network_ap_active()) {
        return s_settings.ssid[0] ? "AP+RETRY" : "AP SETUP";
    }
    return "CONNECTING";
}

static void format_capacity(char *text, size_t size, uint64_t capacity)
{
    if (capacity >= 1000000000) {
        snprintf(text, size, "%lluG",
            (unsigned long long)((capacity + 500000000) / 1000000000));
    } else {
        snprintf(text, size, "%lluM",
            (unsigned long long)(capacity / (1024 * 1024)));
    }
}

static void show_main_screen(void)
{
    char line[32];
    display_write_line(0, " ^ MENU/ACT", DISPLAY_COLOR_RED);
    display_write_line(1, "", DISPLAY_COLOR_GRAY);
    uint16_t usb_color = s_settings.run_mode == SETTINGS_RUN_USB ?
        DISPLAY_COLOR_YELLOW : DISPLAY_COLOR_GRAY;
    uint16_t wifi_color = s_settings.run_mode == SETTINGS_RUN_USB ?
        DISPLAY_COLOR_GRAY : DISPLAY_COLOR_YELLOW;
    display_write_span(1, 0, "USB", usb_color);
    display_write_span(1, 3, "-", DISPLAY_COLOR_WHITE);
    display_write_span(1, 4, "WIFI", wifi_color);

    display_write_line(2, "", DISPLAY_COLOR_GRAY);
    display_write_span(2, 0, storage_fat_name(), DISPLAY_COLOR_CYAN);
    format_capacity(line, sizeof(line), storage_capacity_bytes());
    display_write_span(2, 6, line, DISPLAY_COLOR_CYAN);
    display_write_span(2, 10, storage_is_sd() ? "uSD" : "INT", DISPLAY_COLOR_GREEN);
    display_write_line(3, network_state_text(), DISPLAY_COLOR_GREEN);

    if (storage_error()[0]) {
        display_write_line(4, "STORAGE ERROR", DISPLAY_COLOR_MAGENTA);
    } else if (!network_station_connected() && network_disconnect_reason() != 0) {
        snprintf(line, sizeof(line), "WIFI ERR: %d", network_disconnect_reason());
        display_write_line(4, line, DISPLAY_COLOR_MAGENTA);
    } else {
        char address[16];
        network_ip_address(address, sizeof(address));
        if (strlen(address) > 13) {
            display_write_scrolling(4, address, s_scroll_offset, DISPLAY_COLOR_CYAN);
        } else {
            display_write_line(4, address, DISPLAY_COLOR_CYAN);
        }
    }
}

static void show_menu_screen(void)
{
    const char *items[4] = {
        "RETURN",
        "SET UP AP",
        s_settings.run_mode == SETTINGS_RUN_USB ? "TO WIFI" : "TO USB",
        "HELP",
    };
    display_write_line(0, " ^ HOLD: ACT", DISPLAY_COLOR_RED);
    for (int i = 0; i < 4; ++i) {
        if (i == s_menu_selection) {
            display_write_inverted(i + 1, items[i], DISPLAY_COLOR_YELLOW, 9);
        } else {
            display_write_line(i + 1, items[i], DISPLAY_COLOR_YELLOW);
        }
    }
    display_draw_project_qr();
}

static void show_info_screen(void)
{
    char address[16];
    char explorer[32];
    network_ip_address(address, sizeof(address));
    snprintf(explorer, sizeof(explorer), "//%s", address);
    display_write_line(0, " ^ RETURN", DISPLAY_COLOR_RED);
    display_write_scrolling(1, "net start WebClient", s_scroll_offset, DISPLAY_COLOR_GRAY);
    if (strlen(explorer) > 13) {
        display_write_scrolling(2, explorer, s_scroll_offset, DISPLAY_COLOR_CYAN);
    } else {
        display_write_line(2, explorer, DISPLAY_COLOR_CYAN);
    }
    display_write_line(3, "IP/-usb", DISPLAY_COLOR_GRAY);
    display_write_line(4, "IP/-wifi", DISPLAY_COLOR_GRAY);
}

static void show_setup_ap_screen(void)
{
    char line[32];
    display_write_line(0, " ^ RETURN", DISPLAY_COLOR_RED);
    display_write_line(1, network_ap_ssid(), DISPLAY_COLOR_GREEN);
    snprintf(line, sizeof(line), "PW:%s", CONFIG_USB_WIFI_AP_PASSWORD);
    display_write_line(2, line, DISPLAY_COLOR_CYAN);
    display_write_line(3, "192.168.4.1", DISPLAY_COLOR_CYAN);
    display_write_line(4, "IP/-config", DISPLAY_COLOR_GRAY);
}

static void show_museum_banner(void)
{
    display_write_line(0, " \xeb\xe9\xe2\xe5\xf2-\xed\xf5\xfa\xe5\xea,", DISPLAY_COLOR_RED);
    display_write_line(1, "    \xed\xf5\xf2\xef\xed", DISPLAY_COLOR_RED);
    display_write_line(2, "", DISPLAY_COLOR_RED);
}

static void show_status(void)
{
    static char previous[192];
    char current[192];
    char address[16];
    network_ip_address(address, sizeof(address));
    bool scroll_main_ip = s_ui_screen == UI_MAIN && !storage_error()[0] &&
        (network_station_connected() || network_disconnect_reason() == 0) && strlen(address) > 13;
    if (s_ui_screen == UI_INFO || scroll_main_ip) {
        s_scroll_offset += 8;
    } else {
        s_scroll_offset = 0;
    }
    snprintf(current, sizeof(current), "%d|%d|%d|%s|%s|%s|%d|%d|%d|%" PRIu64 "|%s|%u",
        s_ui_screen, s_menu_selection, s_settings.run_mode, storage_error(),
        network_state_text(), address, network_station_connected(), network_ap_active(),
        network_disconnect_reason(), storage_capacity_bytes(), network_ap_ssid(),
        (unsigned)s_scroll_offset);
    if (strcmp(previous, current) == 0) {
        return;
    }
    strlcpy(previous, current, sizeof(previous));
    display_clear();
    if (s_ui_screen == UI_MENU) {
        show_menu_screen();
    } else if (s_ui_screen == UI_INFO) {
        show_info_screen();
    } else if (s_ui_screen == UI_SETUP_AP) {
        show_setup_ap_screen();
    } else {
        show_main_screen();
    }
    display_present();
}
#endif

static void restart_for_mode(settings_run_mode_t mode)
{
    display_clear();
#if CONFIG_USB_WIFI_LARGE_FONT
    show_museum_banner();
    display_write_line(3, "RESTARTING", DISPLAY_COLOR_YELLOW);
    display_write_line(4, mode == SETTINGS_RUN_USB ? "USB MSC" : "WEBDAV",
        DISPLAY_COLOR_GREEN);
#else
    display_write_line(3, "RESTARTING", DISPLAY_COLOR_YELLOW);
    display_write_line(5, mode == SETTINGS_RUN_USB ? "USB MSC MODE" : "WEBDAV MODE",
        DISPLAY_COLOR_GREEN);
#endif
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
#if CONFIG_USB_WIFI_LARGE_FONT
    show_museum_banner();
    display_write_line(3, "SET UP AP", DISPLAY_COLOR_YELLOW);
    display_write_line(4, "RESTARTING", DISPLAY_COLOR_GREEN);
#else
    display_write_line(3, "SETUP AP", DISPLAY_COLOR_YELLOW);
    display_write_line(5, "RESTARTING", DISPLAY_COLOR_YELLOW);
#endif
    display_present();
    if (settings_request_setup() != ESP_OK) {
        ESP_LOGE(kTag, "Cannot request setup AP");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static void short_button_action(void)
{
#if CONFIG_USB_WIFI_LARGE_FONT
    if (s_ui_screen == UI_SETUP_AP) {
        restart_for_mode(s_settings.run_mode);
    } else if (s_ui_screen == UI_INFO) {
        s_ui_screen = UI_MENU;
    } else if (s_ui_screen == UI_MENU) {
        s_menu_selection = (s_menu_selection + 1) % 4;
    } else {
        s_ui_screen = UI_MENU;
        s_menu_selection = 0;
    }
#else
    restart_for_mode(s_settings.run_mode == SETTINGS_RUN_USB
        ? SETTINGS_RUN_NETWORK : SETTINGS_RUN_USB);
#endif
}

static void long_button_action(void)
{
#if CONFIG_USB_WIFI_LARGE_FONT
    if (s_ui_screen == UI_SETUP_AP || s_ui_screen == UI_INFO) {
        return;
    }
    if (s_ui_screen == UI_MENU && s_menu_selection == 0) {
        s_ui_screen = UI_MAIN;
    } else if (s_ui_screen == UI_MENU && s_menu_selection == 1) {
        restart_for_setup();
    } else if (s_ui_screen == UI_MENU && s_menu_selection == 3) {
        s_ui_screen = UI_INFO;
        s_scroll_offset = 0;
    } else {
        restart_for_mode(s_settings.run_mode == SETTINGS_RUN_USB
            ? SETTINGS_RUN_NETWORK : SETTINGS_RUN_USB);
    }
#else
    restart_for_setup();
#endif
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
            long_button_action();
        }
    } else if (pressed) {
        if (!long_press) {
            short_button_action();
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
#if CONFIG_USB_WIFI_LARGE_FONT
    if (s_settings.force_ap || !s_settings.ssid[0]) {
        s_ui_screen = UI_SETUP_AP;
    }
#endif
    ESP_ERROR_CHECK(display_init());
    gpio_set_direction(BOOT_BUTTON_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BOOT_BUTTON_GPIO, GPIO_PULLUP_ONLY);

#if CONFIG_USB_WIFI_LARGE_FONT
    show_museum_banner();
    display_write_line(3, "PREPARING FAT", DISPLAY_COLOR_YELLOW);
#else
    display_write_line(0, "USB WIFI DRIVE", DISPLAY_COLOR_CYAN);
    display_write_line(3, "PREPARING FAT", DISPLAY_COLOR_YELLOW);
#endif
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
