#pragma once

#include <stdbool.h>
#include <stdint.h>

#define PROJECT_QR_MODULES 33
#define PROJECT_QR_ROW_BYTES 5

extern const uint8_t project_qr_rows[PROJECT_QR_MODULES][PROJECT_QR_ROW_BYTES];

bool project_qr_module(int x, int y);
