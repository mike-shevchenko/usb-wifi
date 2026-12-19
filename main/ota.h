#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "esp_http_server.h"

typedef struct {
    bool pending;
    bool restart_pending;
    size_t received;
    size_t total;
    char running[16];
    char target[16];
    char version[32];
    char error[64];
} ota_status_t;

void ota_init(bool enabled);
esp_err_t ota_handle_post(httpd_req_t *request);
bool ota_is_pending(void);
void ota_get_status(ota_status_t *status);
void ota_confirm_if_ready(void);
