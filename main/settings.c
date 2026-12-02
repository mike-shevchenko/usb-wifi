#include "settings.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *kTag = "settings";
static const char *kNamespace = "usbwifi";

static esp_err_t update_value(const char *key, const void *value, nvs_type_t type)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    if (type == NVS_TYPE_STR) {
        err = nvs_set_str(handle, key, value);
    } else if (type == NVS_TYPE_U8) {
        err = nvs_set_u8(handle, key, *(const uint8_t *)value);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static void read_string(nvs_handle_t handle, const char *key, char *value, size_t size)
{
    size_t length = size;
    if (nvs_get_str(handle, key, value, &length) != ESP_OK) {
        value[0] = '\0';
    }
}

esp_err_t settings_load(settings_t *settings)
{
    memset(settings, 0, sizeof(*settings));
    settings->media = SETTINGS_MEDIA_AUTO;
    settings->fat = SETTINGS_FAT_AUTO;
    settings->run_mode = SETTINGS_RUN_NETWORK;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    read_string(handle, "ssid", settings->ssid, sizeof(settings->ssid));
    read_string(handle, "password", settings->password, sizeof(settings->password));
    uint8_t value;
    if (nvs_get_u8(handle, "media", &value) == ESP_OK && value <= SETTINGS_MEDIA_SD) {
        settings->media = value;
    }
    if (nvs_get_u8(handle, "fat", &value) == ESP_OK && value <= SETTINGS_FAT32) {
        settings->fat = value;
    }
    if (nvs_get_u8(handle, "mode", &value) == ESP_OK && value <= SETTINGS_RUN_USB) {
        settings->run_mode = value;
    }
    uint8_t flag = 0;
    if (nvs_get_u8(handle, "force_ap", &flag) == ESP_OK) {
        settings->force_ap = flag != 0;
    }
    flag = 0;
    if (nvs_get_u8(handle, "format", &flag) == ESP_OK) {
        settings->format_pending = flag != 0;
    }
    nvs_close(handle);
    return ESP_OK;
}

esp_err_t settings_save(const settings_t *settings)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(handle, "ssid", settings->ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, "password", settings->password);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, "media", settings->media);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, "fat", settings->fat);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, "format", settings->format_pending);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Cannot save settings: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t settings_set_run_mode(settings_run_mode_t mode)
{
    const uint8_t value = mode;
    return update_value("mode", &value, NVS_TYPE_U8);
}

esp_err_t settings_request_setup(void)
{
    const uint8_t value = 1;
    esp_err_t err = update_value("force_ap", &value, NVS_TYPE_U8);
    if (err == ESP_OK) {
        const uint8_t mode = SETTINGS_RUN_NETWORK;
        err = update_value("mode", &mode, NVS_TYPE_U8);
    }
    return err;
}

esp_err_t settings_clear_setup(void)
{
    const uint8_t value = 0;
    return update_value("force_ap", &value, NVS_TYPE_U8);
}

esp_err_t settings_clear_format_pending(void)
{
    const uint8_t value = 0;
    return update_value("format", &value, NVS_TYPE_U8);
}
