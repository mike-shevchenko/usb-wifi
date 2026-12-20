#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "settings.h"

esp_err_t network_start(const settings_t *settings);
const char *network_state(void);
void network_ip_address(char *address, size_t size);
bool network_station_connected(void);
bool network_ap_active(void);
const char *network_ap_ssid(void);
int network_disconnect_reason(void);
