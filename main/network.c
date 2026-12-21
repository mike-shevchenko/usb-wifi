#include "network.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "ota.h"
#include "storage.h"
#include "webdav.h"

#define HTTP_BODY_LIMIT 2048

static const char *kTag = "network";
static settings_t s_settings;
static esp_netif_t *s_station;
static esp_netif_t *s_access_point;
static bool s_station_connected;
static bool s_ap_active;
static bool s_restart_pending;
static bool s_replug_pending;
static int s_connect_retries;
static int s_disconnect_reason;
static char s_station_ip[16];
static char s_ap_ssid[33];

static void set_common_headers(httpd_req_t *request)
{
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
}

static esp_err_t send_text(httpd_req_t *request, const char *status,
    const char *type, const char *text)
{
    set_common_headers(request);
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, type);
    return httpd_resp_sendstr(request, text);
}

static void init_ap_ssid(void)
{
    uint8_t mac[6];
    uint32_t hash = 2166136261;
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        memset(mac, 0, sizeof(mac));
    }
    for (size_t i = 0; i < sizeof(mac); ++i) {
        hash = (hash ^ mac[i]) * 16777619;
    }
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s-%04" PRIu32,
        CONFIG_USB_WIFI_AP_SSID, hash % 10000);
}

static void enable_ap(void)
{
    if (s_ap_active) {
        return;
    }
    wifi_config_t config = {0};
    strlcpy((char *)config.ap.ssid, s_ap_ssid, sizeof(config.ap.ssid));
    strlcpy((char *)config.ap.password, CONFIG_USB_WIFI_AP_PASSWORD,
        sizeof(config.ap.password));
    config.ap.ssid_len = strlen(s_ap_ssid);
    config.ap.channel = CONFIG_USB_WIFI_AP_CHANNEL;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.max_connection = 4;
    config.ap.pmf_cfg.required = false;
    wifi_mode_t mode = s_settings.ssid[0] && !s_settings.force_ap
        ? WIFI_MODE_APSTA : WIFI_MODE_AP;
    if (esp_wifi_set_mode(mode) == ESP_OK &&
        esp_wifi_set_config(WIFI_IF_AP, &config) == ESP_OK) {
        s_ap_active = true;
        ESP_LOGW(kTag, "Configuration AP %s available at 192.168.4.1", s_ap_ssid);
    }
}

static void wifi_event_handler(void *argument, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        s_disconnect_reason = event->reason;
        s_station_connected = false;
        s_station_ip[0] = '\0';
        ++s_connect_retries;
        if (s_connect_retries >= 5) {
            enable_ap();
        }
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        s_station_connected = true;
        s_connect_retries = 0;
        s_disconnect_reason = 0;
        snprintf(s_station_ip, sizeof(s_station_ip), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(kTag, "Station address: %s", s_station_ip);
    }
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static esp_err_t form_value(const char *body, const char *key, char *value, size_t size)
{
    char pattern[40];
    snprintf(pattern, sizeof(pattern), "%s=", key);
    const char *start = body;
    while (start) {
        if (strncmp(start, pattern, strlen(pattern)) == 0) {
            start += strlen(pattern);
            break;
        }
        start = strchr(start, '&');
        if (start) {
            ++start;
        }
    }
    if (!start) {
        return ESP_ERR_NOT_FOUND;
    }

    size_t used = 0;
    while (*start && *start != '&') {
        char c = *start++;
        if (c == '%') {
            int high = hex_value(start[0]);
            int low = hex_value(start[1]);
            if (high < 0 || low < 0) {
                return ESP_ERR_INVALID_ARG;
            }
            c = (high << 4) | low;
            start += 2;
        } else if (c == '+') {
            c = ' ';
        }
        if (used + 1 >= size) {
            return ESP_ERR_INVALID_SIZE;
        }
        value[used++] = c;
    }
    value[used] = '\0';
    return ESP_OK;
}

static esp_err_t read_body(httpd_req_t *request, char *body, size_t size)
{
    if (request->content_len >= size) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t used = 0;
    while (used < request->content_len) {
        int received = httpd_req_recv(request, body + used, request->content_len - used);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            return ESP_FAIL;
        }
        used += received;
    }
    body[used] = '\0';
    return ESP_OK;
}

static esp_err_t send_html_escaped(httpd_req_t *request, const char *text)
{
    char escaped[193];
    size_t used = 0;
    for (const char *p = text; *p && used + 6 < sizeof(escaped); ++p) {
        const char *entity = NULL;
        if (*p == '&') entity = "&amp;";
        if (*p == '<') entity = "&lt;";
        if (*p == '>') entity = "&gt;";
        if (*p == '"') entity = "&quot;";
        if (entity) {
            strcpy(escaped + used, entity);
            used += strlen(entity);
        } else {
            escaped[used++] = *p;
        }
    }
    escaped[used] = '\0';
    if (used == 0) {
        return ESP_OK;
    }
    return httpd_resp_sendstr_chunk(request, escaped);
}

static void send_selected(httpd_req_t *request, bool selected)
{
    if (selected) {
        httpd_resp_sendstr_chunk(request, " selected");
    }
}

static esp_err_t handle_config_get(httpd_req_t *request)
{
    set_common_headers(request);
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(request,
        "<!doctype html><meta charset=utf-8><meta name=viewport content=\"width=device-width\">"
        "<title>USB WiFi Drive</title><style>body{font-family:sans-serif;max-width:42em;"
        "margin:2em}label{display:block;margin-top:1em}input,select{font:inherit}"
        ".warning{color:#a00}</style><h1>USB WiFi Drive configuration</h1>"
        "<form method=post action=\"/-config\"><label>Wi-Fi SSID"
        "<input name=ssid maxlength=32 value=\"");
    send_html_escaped(request, s_settings.ssid);
    httpd_resp_sendstr_chunk(request,
        "\"></label><label>Wi-Fi password (leave blank to keep it)"
        "<input name=password type=password maxlength=63></label>"
        "<label>Storage medium<select name=media><option value=auto");
    send_selected(request, s_settings.media == SETTINGS_MEDIA_AUTO);
    httpd_resp_sendstr_chunk(request, ">Automatic: SD, then internal flash</option>"
        "<option value=internal");
    send_selected(request, s_settings.media == SETTINGS_MEDIA_INTERNAL);
    httpd_resp_sendstr_chunk(request, ">Internal flash</option><option value=sd");
    send_selected(request, s_settings.media == SETTINGS_MEDIA_SD);
    httpd_resp_sendstr_chunk(request, ">SD card</option></select></label>"
        "<label>FAT type for formatting<select name=fat><option value=auto");
    send_selected(request, s_settings.fat == SETTINGS_FAT_AUTO);
    httpd_resp_sendstr_chunk(request, ">Automatic: FAT16 internal, FAT32 SD</option>"
        "<option value=fat16");
    send_selected(request, s_settings.fat == SETTINGS_FAT16);
    httpd_resp_sendstr_chunk(request, ">FAT16</option><option value=fat32");
    send_selected(request, s_settings.fat == SETTINGS_FAT32);
    httpd_resp_sendstr_chunk(request,
        ">FAT32</option></select></label><p class=warning>Formatting erases the selected "
        "medium. To format, enable the checkbox and type ERASE.</p><label>"
        "<input type=checkbox name=format value=1> Format during restart</label>"
        "<label>Erase confirmation<input name=confirm autocomplete=off></label>"
        "<p><button type=submit>Save configuration</button></p></form>"
        "<p>After saving, POST action=restart to /-control, or press RESET.</p>"
        "<h2>Remote control</h2><pre>curl http://DEVICE/-control\n"
        "curl -d action=network http://DEVICE/-control\n"
        "curl -d action=usb http://DEVICE/-control\n"
        "curl -d action=flush http://DEVICE/-control\n"
        "curl -d action=replug http://DEVICE/-control</pre>"
        "<p><a href=\"/\">Browse files in network mode</a></p>");
    return httpd_resp_sendstr_chunk(request, NULL);
}

static esp_err_t handle_config_post(httpd_req_t *request)
{
    char body[HTTP_BODY_LIMIT];
    if (read_body(request, body, sizeof(body)) != ESP_OK) {
        return send_text(request, "400 Bad Request", "text/plain", "Invalid form body");
    }
    settings_t updated = s_settings;
    char value[80];
    if (form_value(body, "ssid", updated.ssid, sizeof(updated.ssid)) == ESP_ERR_INVALID_SIZE) {
        return send_text(request, "400 Bad Request", "text/plain", "SSID is too long");
    }
    if (form_value(body, "password", value, sizeof(value)) == ESP_OK && value[0]) {
        strlcpy(updated.password, value, sizeof(updated.password));
    }
    if (form_value(body, "media", value, sizeof(value)) == ESP_OK) {
        if (strcmp(value, "auto") == 0) updated.media = SETTINGS_MEDIA_AUTO;
        else if (strcmp(value, "internal") == 0) updated.media = SETTINGS_MEDIA_INTERNAL;
        else if (strcmp(value, "sd") == 0) updated.media = SETTINGS_MEDIA_SD;
        else return send_text(request, "400 Bad Request", "text/plain", "Invalid medium");
    }
    if (form_value(body, "fat", value, sizeof(value)) == ESP_OK) {
        if (strcmp(value, "auto") == 0) updated.fat = SETTINGS_FAT_AUTO;
        else if (strcmp(value, "fat16") == 0) updated.fat = SETTINGS_FAT16;
        else if (strcmp(value, "fat32") == 0) updated.fat = SETTINGS_FAT32;
        else return send_text(request, "400 Bad Request", "text/plain", "Invalid FAT type");
    }
    updated.format_pending = form_value(body, "format", value, sizeof(value)) == ESP_OK;
    if (updated.format_pending) {
        if (form_value(body, "confirm", value, sizeof(value)) != ESP_OK ||
            strcmp(value, "ERASE") != 0) {
            return send_text(request, "400 Bad Request", "text/plain",
                "Type ERASE to confirm formatting");
        }
    }
    esp_err_t err = settings_save(&updated);
    if (err != ESP_OK) {
        return send_text(request, "500 Internal Server Error", "text/plain",
            "Cannot save configuration");
    }
    s_settings = updated;
    return send_text(request, "200 OK", "text/html; charset=utf-8",
        "<!doctype html><meta charset=utf-8><title>Saved</title><h1>Configuration saved</h1>"
        "<p>Restart to apply it. The current connection remains active until then.</p>"
        "<form method=post action=\"/-control\"><input type=hidden name=action value=restart>"
        "<button>Restart now</button></form><p><a href=\"/-config\">Back</a></p>");
}

static esp_err_t handle_control_get(httpd_req_t *request)
{
    char address[16];
    network_ip_address(address, sizeof(address));
    char response[2048];
    storage_metrics_t metrics;
    storage_get_metrics(&metrics);
    ota_status_t ota_status;
    ota_get_status(&ota_status);
    char usb_idle[16];
    if (metrics.usb_io_seen) {
        snprintf(usb_idle, sizeof(usb_idle), "%" PRIu32, metrics.usb_idle_ms);
    } else {
        strlcpy(usb_idle, "null", sizeof(usb_idle));
    }
    char usb_write_idle[16];
    if (metrics.usb_write_io_seen) {
        snprintf(usb_write_idle, sizeof(usb_write_idle), "%" PRIu32,
            metrics.usb_write_idle_ms);
    } else {
        strlcpy(usb_write_idle, "null", sizeof(usb_write_idle));
    }
    snprintf(response, sizeof(response),
        "{\"mode\":\"%s\",\"storage\":{\"ready\":%s,\"media\":\"%s\","
        "\"filesystem\":\"%s\",\"capacity\":%" PRIu64 ",\"free\":%" PRIu64 "},"
        "\"network\":{\"state\":\"%s\",\"ip\":\"%s\",\"station_connected\":%s,"
        "\"ap_active\":%s,\"disconnect_reason\":%d},\"restart_pending\":%s,"
        "\"replug_pending\":%s,\"metrics\":{"
        "\"usb_read\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"usb_write\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"fat_read\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"fat_write\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"fat_lock\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"sd_read\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"sd_write\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"wl_read\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"wl_write\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"wl_erase\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"write_queue\":[%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32
        ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 "],"
        "\"queue_read_lock\":[%" PRIu32 ",%" PRIu32 ",%llu],"
        "\"usb_idle_ms\":%s,\"usb_write_idle_ms\":%s},"
        "\"firmware\":{\"version\":\"%s\",\"running\":\"%s\","
        "\"update_pending\":%s,\"restart_pending\":%s,\"received\":%u,"
        "\"total\":%u,\"target\":\"%s\",\"error\":\"%s\"}}\n",
        s_settings.run_mode == SETTINGS_RUN_USB ? "usb" : "network",
        storage_is_ready() ? "true" : "false", storage_is_sd() ? "sd" : "internal",
        storage_fat_name(), storage_capacity_bytes(), storage_free_bytes(),
        network_state(), address, network_station_connected() ? "true" : "false",
        network_ap_active() ? "true" : "false", s_disconnect_reason,
        s_restart_pending || ota_status.restart_pending ? "true" : "false",
        s_replug_pending ? "true" : "false",
        metrics.usb_read.count, metrics.usb_read.max_us,
        (unsigned long long)metrics.usb_read.total_us,
        metrics.usb_write.count, metrics.usb_write.max_us,
        (unsigned long long)metrics.usb_write.total_us,
        metrics.fat_read.count, metrics.fat_read.max_us,
        (unsigned long long)metrics.fat_read.total_us,
        metrics.fat_write.count, metrics.fat_write.max_us,
        (unsigned long long)metrics.fat_write.total_us,
        metrics.fat_lock.count, metrics.fat_lock.max_us,
        (unsigned long long)metrics.fat_lock.total_us,
        metrics.sd_read.count, metrics.sd_read.max_us,
        (unsigned long long)metrics.sd_read.total_us,
        metrics.sd_write.count, metrics.sd_write.max_us,
        (unsigned long long)metrics.sd_write.total_us,
        metrics.wl_read.count, metrics.wl_read.max_us,
        (unsigned long long)metrics.wl_read.total_us,
        metrics.wl_write.count, metrics.wl_write.max_us,
        (unsigned long long)metrics.wl_write.total_us,
        metrics.wl_erase.count, metrics.wl_erase.max_us,
        (unsigned long long)metrics.wl_erase.total_us,
        metrics.queue_count, metrics.queue_high_water, metrics.queue_flushed,
        metrics.queue_errors, metrics.queue_last_error, metrics.queue_batches,
        metrics.queue_full_pages, metrics.queue_full_events,
        metrics.queue_read_lock.count, metrics.queue_read_lock.max_us,
        (unsigned long long)metrics.queue_read_lock.total_us, usb_idle, usb_write_idle,
        ota_status.version, ota_status.running, ota_status.pending ? "true" : "false",
        ota_status.restart_pending ? "true" : "false", (unsigned)ota_status.received,
        (unsigned)ota_status.total, ota_status.target, ota_status.error);
    return send_text(request, "200 OK", "application/json", response);
}

static void restart_task(void *argument)
{
    (void)argument;
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static void replug_task(void *argument)
{
    (void)argument;
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_err_t err = storage_replug();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "USB re-plug failed: %s", esp_err_to_name(err));
    }
    s_replug_pending = false;
    vTaskDelete(NULL);
}

static esp_err_t send_mode_page(httpd_req_t *request, settings_run_mode_t mode,
    bool restarting)
{
    const char *action = mode == SETTINGS_RUN_USB ? "Plug-in" : "Eject";
    const char *target = mode == SETTINGS_RUN_USB ? "USB Mass Storage" : "WebDAV";
    char body[512];
    if (restarting) {
        snprintf(body, sizeof(body),
            "<!doctype html><meta charset=utf-8><title>USB WiFi Drive</title>"
            "<h1>USB WiFi Drive</h1><p>%s requested. The drive is restarting into %s mode.</p>"
            "<p><a href=\"/-control\">Status</a></p>", action, target);
    } else {
        snprintf(body, sizeof(body),
            "<!doctype html><meta charset=utf-8><title>USB WiFi Drive</title>"
            "<h1>USB WiFi Drive</h1><p>The drive is already in %s mode.</p>"
            "<p><a href=\"/-control\">Status</a></p>", target);
    }
    set_common_headers(request);
    httpd_resp_set_status(request, restarting ? "202 Accepted" : "200 OK");
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_sendstr(request, body);
}

static esp_err_t change_mode(httpd_req_t *request, settings_run_mode_t mode,
    bool browser, bool restart_if_same)
{
    if (!restart_if_same && mode == s_settings.run_mode) {
        return browser ? send_mode_page(request, mode, false)
            : send_text(request, "200 OK", "application/json", "{\"status\":\"unchanged\"}\n");
    }
    storage_pause_writes();
    esp_err_t err = storage_flush();
    if (err != ESP_OK) {
        storage_resume_writes();
        return send_text(request, "500 Internal Server Error", "text/plain",
            "Cannot flush USB writes");
    }
    if (mode != s_settings.run_mode) {
        err = settings_set_run_mode(mode);
    }
    if (err != ESP_OK) {
        storage_resume_writes();
        return send_text(request, "500 Internal Server Error", "text/plain",
            "Cannot save mode");
    }
    s_settings.run_mode = mode;
    s_restart_pending = true;
    BaseType_t created = xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    if (created != pdPASS) {
        s_restart_pending = false;
        storage_resume_writes();
        return send_text(request, "500 Internal Server Error", "text/plain", "Cannot restart");
    }
    if (browser) {
        return send_mode_page(request, mode, true);
    }
    return send_text(request, "202 Accepted", "application/json",
        "{\"status\":\"restarting\",\"delay_ms\":1000}\n");
}

static esp_err_t handle_eject_get(httpd_req_t *request)
{
    if (s_restart_pending || s_replug_pending || ota_is_pending()) {
        return send_text(request, "409 Conflict", "text/plain", "Operation already pending");
    }
    return change_mode(request, SETTINGS_RUN_NETWORK, true, false);
}

static esp_err_t handle_plug_in_get(httpd_req_t *request)
{
    if (s_restart_pending || s_replug_pending || ota_is_pending()) {
        return send_text(request, "409 Conflict", "text/plain", "Operation already pending");
    }
    return change_mode(request, SETTINGS_RUN_USB, true, false);
}

static esp_err_t handle_control_post(httpd_req_t *request)
{
    char body[256];
    if (read_body(request, body, sizeof(body)) != ESP_OK) {
        return send_text(request, "400 Bad Request", "text/plain", "Invalid request");
    }
    char action[24];
    if (form_value(body, "action", action, sizeof(action)) != ESP_OK) {
        return send_text(request, "400 Bad Request", "text/plain", "Missing action");
    }
    if (s_restart_pending || s_replug_pending || ota_is_pending()) {
        return send_text(request, "409 Conflict", "text/plain", "Operation already pending");
    }
    if (strcmp(action, "flush") == 0) {
        if (s_settings.run_mode != SETTINGS_RUN_USB || !storage_is_ready()) {
            return send_text(request, "409 Conflict", "text/plain",
                "Flush requires ready storage in USB mode");
        }
        storage_pause_writes();
        esp_err_t err = storage_flush();
        storage_resume_writes();
        if (err != ESP_OK) {
            return send_text(request, "500 Internal Server Error", "text/plain",
                "Cannot flush USB writes");
        }
        return send_text(request, "200 OK", "application/json",
            "{\"status\":\"flushed\"}\n");
    }
    if (strcmp(action, "replug") == 0) {
        if (s_settings.run_mode != SETTINGS_RUN_USB || !storage_is_ready()) {
            return send_text(request, "409 Conflict", "text/plain",
                "Re-plug requires ready storage in USB mode");
        }
        s_replug_pending = true;
        BaseType_t created = xTaskCreate(replug_task, "replug", 2048, NULL, 5, NULL);
        if (created != pdPASS) {
            s_replug_pending = false;
            return send_text(request, "500 Internal Server Error", "text/plain",
                "Cannot start USB re-plug");
        }
        return send_text(request, "202 Accepted", "application/json",
            "{\"status\":\"replugging\",\"disconnect_ms\":1000}\n");
    }
    settings_run_mode_t mode = s_settings.run_mode;
    if (strcmp(action, "network") == 0) {
        mode = SETTINGS_RUN_NETWORK;
    } else if (strcmp(action, "usb") == 0) {
        mode = SETTINGS_RUN_USB;
    } else if (strcmp(action, "restart") != 0) {
        return send_text(request, "400 Bad Request", "text/plain", "Unknown action");
    }
    return change_mode(request, mode, false, true);
}

static esp_err_t handle_ota_post(httpd_req_t *request)
{
    if (s_restart_pending || s_replug_pending) {
        return send_text(request, "409 Conflict", "text/plain", "Operation already pending");
    }
    return ota_handle_post(request);
}

static esp_err_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.max_uri_handlers = 12;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    config.stack_size = 8192;
    config.recv_wait_timeout = 20;
    config.send_wait_timeout = 20;

    ota_init(s_settings.run_mode == SETTINGS_RUN_NETWORK);
    httpd_handle_t server;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        return err;
    }
    const httpd_uri_t config_get = {
        .uri = "/-config", .method = HTTP_GET, .handler = handle_config_get,
    };
    const httpd_uri_t config_post = {
        .uri = "/-config", .method = HTTP_POST, .handler = handle_config_post,
    };
    const httpd_uri_t control_get = {
        .uri = "/-control", .method = HTTP_GET, .handler = handle_control_get,
    };
    const httpd_uri_t control_post = {
        .uri = "/-control", .method = HTTP_POST, .handler = handle_control_post,
    };
    const httpd_uri_t config_get_upper = {
        .uri = "/-CONFIG", .method = HTTP_GET, .handler = handle_config_get,
    };
    const httpd_uri_t config_post_upper = {
        .uri = "/-CONFIG", .method = HTTP_POST, .handler = handle_config_post,
    };
    const httpd_uri_t control_get_upper = {
        .uri = "/-CONTROL", .method = HTTP_GET, .handler = handle_control_get,
    };
    const httpd_uri_t control_post_upper = {
        .uri = "/-CONTROL", .method = HTTP_POST, .handler = handle_control_post,
    };
    const httpd_uri_t update_post = {
        .uri = "/-update", .method = HTTP_POST, .handler = handle_ota_post,
    };
    const httpd_uri_t eject_get = {
        .uri = "/-eject", .method = HTTP_GET, .handler = handle_eject_get,
    };
    const httpd_uri_t plug_in_get = {
        .uri = "/-plug-in", .method = HTTP_GET, .handler = handle_plug_in_get,
    };
    err = httpd_register_uri_handler(server, &config_get);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &config_post);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &control_get);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &control_post);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &config_get_upper);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &config_post_upper);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &control_get_upper);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &control_post_upper);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &update_post);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &eject_get);
    if (err == ESP_OK) err = httpd_register_uri_handler(server, &plug_in_get);
    if (err == ESP_OK) {
        err = webdav_register(server, s_settings.run_mode == SETTINGS_RUN_NETWORK);
    }
    return err;
}

esp_err_t network_start(const settings_t *settings)
{
    s_settings = *settings;
    init_ap_ssid();
    ESP_RETURN_ON_ERROR(esp_netif_init(), kTag, "Netif initialization failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), kTag, "Event loop failed");
    s_station = esp_netif_create_default_wifi_sta();
    s_access_point = esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(s_station, "usb-wifi");

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), kTag, "Wi-Fi initialization failed");
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL);

    if (s_settings.ssid[0] && !s_settings.force_ap) {
        wifi_config_t config = {0};
        strlcpy((char *)config.sta.ssid, s_settings.ssid, sizeof(config.sta.ssid));
        strlcpy((char *)config.sta.password, s_settings.password, sizeof(config.sta.password));
        config.sta.threshold.authmode = WIFI_AUTH_OPEN;
        config.sta.pmf_cfg.capable = true;
        config.sta.pmf_cfg.required = false;
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), kTag, "Station mode failed");
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &config), kTag,
            "Station config failed");
    } else {
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), kTag, "AP mode failed");
    }
    ESP_RETURN_ON_ERROR(esp_wifi_start(), kTag, "Wi-Fi start failed");
    if (!s_settings.ssid[0] || s_settings.force_ap) {
        enable_ap();
    }
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), kTag, "Wi-Fi power save failed");

    mdns_init();
    mdns_hostname_set("usb-wifi");
    mdns_instance_name_set("USB WiFi Drive");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    return start_http_server();
}

const char *network_state(void)
{
    if (s_station_connected && s_ap_active) return "Station + setup AP";
    if (s_station_connected) return "Station";
    if (s_ap_active && s_settings.ssid[0]) return "Setup AP + retry";
    if (s_ap_active) return "Setup AP";
    return "Connecting";
}

void network_ip_address(char *address, size_t size)
{
    if (s_station_connected) {
        strlcpy(address, s_station_ip, size);
    } else if (s_ap_active) {
        strlcpy(address, "192.168.4.1", size);
    } else {
        strlcpy(address, "0.0.0.0", size);
    }
}

bool network_station_connected(void)
{
    return s_station_connected;
}

bool network_ap_active(void)
{
    return s_ap_active;
}

const char *network_ap_ssid(void)
{
    return s_ap_ssid;
}

int network_disconnect_reason(void)
{
    return s_disconnect_reason;
}
