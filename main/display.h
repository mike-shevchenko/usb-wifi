#pragma once

#include <stdint.h>

#include "esp_err.h"

#define DISPLAY_COLOR_WHITE 0xFFFF
#define DISPLAY_COLOR_BLACK 0x0000
#define DISPLAY_COLOR_GREEN 0x07E0
#define DISPLAY_COLOR_YELLOW 0xFFE0
#define DISPLAY_COLOR_RED 0xF800
#define DISPLAY_COLOR_CYAN 0x07FF
#define DISPLAY_COLOR_BLUE 0x001F
#define DISPLAY_COLOR_MAGENTA 0xF81F
#define DISPLAY_COLOR_GRAY 0xC618

esp_err_t display_init(void);
void display_clear(void);
void display_write_line(int line, const char *text, uint16_t color);
void display_write_span(int line, int column, const char *text, uint16_t color);
void display_write_scrolling(int line, const char *text, uint32_t offset, uint16_t color);
void display_write_inverted(int line, const char *text, uint16_t color, int columns);
void display_draw_project_qr(void);
void display_present(void);
