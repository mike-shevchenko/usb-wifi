#include "ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define OTA_BUFFER_SIZE 4096

static const char *kTag = "ota";
static bool s_enabled;
static bool s_pending;
static bool s_restart_pending;
static bool s_confirmed;
static size_t s_received;
static size_t s_total;
static char s_running[16];
static char s_target[16];
static char s_version[32];
static char s_error[64];

static esp_err_t send_response(httpd_req_t *request, const char *status,
    const char *type, const char *text)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, type);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
    return httpd_resp_sendstr(request, text);
}

static esp_err_t fail_update(httpd_req_t *request, esp_ota_handle_t handle,
    bool handle_active, esp_err_t error, const char *message)
{
    if (handle_active) {
        esp_ota_abort(handle);
    }
    s_pending = false;
    s_restart_pending = false;
    strlcpy(s_error, message, sizeof(s_error));
    ESP_LOGE(kTag, "Update failed: %s", message);
    return send_response(request, "500 Internal Server Error", "text/plain", message);
}

static void restart_task(void *argument)
{
    (void)argument;
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

esp_err_t ota_handle_post(httpd_req_t *request)
{
    if (!s_enabled) {
        return send_response(request, "409 Conflict", "text/plain",
            "Firmware updates require network mode");
    }
    if (s_pending) {
        return send_response(request, "409 Conflict", "text/plain", "Update already pending");
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        return send_response(request, "500 Internal Server Error", "text/plain",
            "No OTA target partition");
    }
    if (request->content_len == 0) {
        return send_response(request, "411 Length Required", "text/plain",
            "Firmware image length is required");
    }
    if (request->content_len > target->size) {
        return send_response(request, "413 Payload Too Large", "text/plain",
            "Firmware image exceeds OTA partition");
    }

    char *buffer = malloc(OTA_BUFFER_SIZE);
    if (!buffer) {
        return send_response(request, "500 Internal Server Error", "text/plain",
            "Out of memory");
    }
    s_pending = true;
    s_restart_pending = false;
    s_received = 0;
    s_total = request->content_len;
    s_error[0] = '\0';
    strlcpy(s_target, target->label, sizeof(s_target));

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, request->content_len, &handle);
    if (err != ESP_OK) {
        free(buffer);
        return fail_update(request, handle, false, err, esp_err_to_name(err));
    }
    size_t remaining = request->content_len;
    while (remaining > 0) {
        size_t size = remaining > OTA_BUFFER_SIZE ? OTA_BUFFER_SIZE : remaining;
        int received = httpd_req_recv(request, buffer, size);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            err = ESP_FAIL;
            break;
        }
        err = esp_ota_write(handle, buffer, received);
        if (err != ESP_OK) {
            break;
        }
        remaining -= received;
        s_received += received;
    }
    if (err == ESP_OK && remaining != 0) {
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        err = esp_ota_end(handle);
        if (err != ESP_OK) {
            free(buffer);
            return fail_update(request, handle, false, err, esp_err_to_name(err));
        }
    } else {
        free(buffer);
        return fail_update(request, handle, true, err, esp_err_to_name(err));
    }
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        free(buffer);
        return fail_update(request, handle, false, err, esp_err_to_name(err));
    }
    free(buffer);

    s_restart_pending = true;
    BaseType_t created = xTaskCreate(restart_task, "ota_restart", 2048, NULL, 5, NULL);
    if (created != pdPASS) {
        return fail_update(request, handle, false, ESP_ERR_NO_MEM, "Cannot start OTA restart");
    }
    ESP_LOGI(kTag, "Updated %s with %u bytes; restarting", target->label,
        (unsigned)s_received);
    return send_response(request, "202 Accepted", "application/json",
        "{\"status\":\"updated\",\"delay_ms\":1000}\n");
}

void ota_init(bool enabled)
{
    s_enabled = enabled;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        strlcpy(s_running, running->label, sizeof(s_running));
    } else {
        strlcpy(s_running, "unknown", sizeof(s_running));
    }
    strlcpy(s_version, esp_app_get_description()->version, sizeof(s_version));
}

bool ota_is_pending(void)
{
    return s_pending;
}

void ota_get_status(ota_status_t *status)
{
    status->pending = s_pending;
    status->restart_pending = s_restart_pending;
    status->received = s_received;
    status->total = s_total;
    strlcpy(status->running, s_running, sizeof(status->running));
    strlcpy(status->target, s_target, sizeof(status->target));
    strlcpy(status->version, s_version, sizeof(status->version));
    strlcpy(status->error, s_error, sizeof(status->error));
}

void ota_confirm_if_ready(void)
{
    if (s_confirmed) {
        return;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        return;
    }
    esp_ota_img_states_t state;
    esp_err_t err = esp_ota_get_state_partition(running, &state);
    if (err == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            ESP_LOGI(kTag, "Application self-test passed; rollback cancelled");
        }
    }
    if (err == ESP_OK || err == ESP_ERR_NOT_SUPPORTED) {
        s_confirmed = true;
    } else {
        ESP_LOGE(kTag, "Cannot confirm application: %s", esp_err_to_name(err));
    }
}
