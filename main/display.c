#include "display.h"

#include <ctype.h>
#include <string.h>

#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "project_qr.h"
#include "zx_font.h"

#if CONFIG_USB_WIFI_LARGE_FONT
#define LCD_WIDTH 320
#define LCD_HEIGHT 172
#define LCD_LINE_HEIGHT 32
#define LCD_GLYPH_HEIGHT 32
#define LCD_SCALE 4
#define LCD_TEXT_X 4
#define LCD_TEXT_Y 6
#define LCD_TEXT_WIDTH (13 * ZX_FONT_WIDTH * LCD_SCALE)
#define QR_X 221
#define QR_Y 37
#define QR_MODULE_SIZE 3
#define QR_DRAW_MODULES 33
#else
#define LCD_WIDTH 172
#define LCD_HEIGHT 320
#define LCD_LINE_HEIGHT 16
#define LCD_GLYPH_HEIGHT 14
#endif
#define LCD_PIN_MOSI 45
#define LCD_PIN_SCLK 40
#define LCD_PIN_CS 42
#define LCD_PIN_DC 41
#define LCD_PIN_RST 39
#define LCD_PIN_BACKLIGHT 48
#define LCD_BACKLIGHT_FREQUENCY 20000
#define LCD_BACKLIGHT_DUTY 128

static esp_lcd_panel_handle_t s_panel;
static uint16_t s_framebuffer[LCD_WIDTH * LCD_HEIGHT];

#if !CONFIG_USB_WIFI_LARGE_FONT
static const uint8_t kLetters[26][5] = {
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, {0x7F, 0x49, 0x49, 0x49, 0x36},
    {0x3E, 0x41, 0x41, 0x41, 0x22}, {0x7F, 0x41, 0x41, 0x22, 0x1C},
    {0x7F, 0x49, 0x49, 0x49, 0x41}, {0x7F, 0x09, 0x09, 0x09, 0x01},
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, {0x7F, 0x08, 0x08, 0x08, 0x7F},
    {0x00, 0x41, 0x7F, 0x41, 0x00}, {0x20, 0x40, 0x41, 0x3F, 0x01},
    {0x7F, 0x08, 0x14, 0x22, 0x41}, {0x7F, 0x40, 0x40, 0x40, 0x40},
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, {0x7F, 0x04, 0x08, 0x10, 0x7F},
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, {0x7F, 0x09, 0x09, 0x09, 0x06},
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, {0x7F, 0x09, 0x19, 0x29, 0x46},
    {0x46, 0x49, 0x49, 0x49, 0x31}, {0x01, 0x01, 0x7F, 0x01, 0x01},
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, {0x1F, 0x20, 0x40, 0x20, 0x1F},
    {0x3F, 0x40, 0x38, 0x40, 0x3F}, {0x63, 0x14, 0x08, 0x14, 0x63},
    {0x07, 0x08, 0x70, 0x08, 0x07}, {0x61, 0x51, 0x49, 0x45, 0x43},
};

static const uint8_t kDigits[10][5] = {
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, {0x00, 0x42, 0x7F, 0x40, 0x00},
    {0x42, 0x61, 0x51, 0x49, 0x46}, {0x21, 0x41, 0x45, 0x4B, 0x31},
    {0x18, 0x14, 0x12, 0x7F, 0x10}, {0x27, 0x45, 0x45, 0x45, 0x39},
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, {0x01, 0x71, 0x09, 0x05, 0x03},
    {0x36, 0x49, 0x49, 0x49, 0x36}, {0x06, 0x49, 0x49, 0x29, 0x1E},
};

static void get_glyph(char character, uint8_t glyph[5])
{
    const unsigned char c = toupper((unsigned char)character);
    memset(glyph, 0, 5);
    if (c >= 'A' && c <= 'Z') {
        memcpy(glyph, kLetters[c - 'A'], 5);
    } else if (c >= '0' && c <= '9') {
        memcpy(glyph, kDigits[c - '0'], 5);
    } else {
        uint8_t columns[5] = {0};
        switch (c) {
        case '.': columns[0] = 0x60; columns[1] = 0x60; break;
        case ',': columns[0] = 0x50; columns[1] = 0x30; break;
        case ':': columns[0] = 0x36; columns[1] = 0x36; break;
        case '-': columns[0] = 0x08; columns[1] = 0x08; columns[2] = 0x08; break;
        case '_': columns[0] = 0x40; columns[1] = 0x40; columns[2] = 0x40;
            columns[3] = 0x40; columns[4] = 0x40; break;
        case '/': columns[0] = 0x60; columns[1] = 0x10; columns[2] = 0x08;
            columns[3] = 0x04; columns[4] = 0x03; break;
        case '\\': columns[0] = 0x03; columns[1] = 0x04; columns[2] = 0x08;
            columns[3] = 0x10; columns[4] = 0x60; break;
        case '!': columns[0] = 0x5F; break;
        case '?': columns[0] = 0x02; columns[1] = 0x01; columns[2] = 0x51;
            columns[3] = 0x09; columns[4] = 0x06; break;
        case '%': columns[0] = 0x23; columns[1] = 0x13; columns[2] = 0x08;
            columns[3] = 0x64; columns[4] = 0x62; break;
        case '+': columns[0] = 0x08; columns[1] = 0x08; columns[2] = 0x3E;
            columns[3] = 0x08; columns[4] = 0x08; break;
        case '=': columns[0] = 0x14; columns[1] = 0x14; columns[2] = 0x14;
            columns[3] = 0x14; break;
        case '(': columns[0] = 0x1C; columns[1] = 0x22; columns[2] = 0x41; break;
        case ')': columns[0] = 0x41; columns[1] = 0x22; columns[2] = 0x1C; break;
        case '>': columns[0] = 0x41; columns[1] = 0x22; columns[2] = 0x14;
            columns[3] = 0x08; break;
        case '<': columns[0] = 0x08; columns[1] = 0x14; columns[2] = 0x22;
            columns[3] = 0x41; break;
        default: break;
        }
        memcpy(glyph, columns, 5);
    }
}
#endif

static esp_err_t init_backlight(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = LCD_BACKLIGHT_FREQUENCY,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        return err;
    }
    const ledc_channel_config_t channel = {
        .gpio_num = LCD_PIN_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = LCD_BACKLIGHT_DUTY,
        .hpoint = 0,
    };
    return ledc_channel_config(&channel);
}

esp_err_t display_init(void)
{
    const spi_bus_config_t bus_config = {
        .sclk_io_num = LCD_PIN_SCLK,
        .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = sizeof(s_framebuffer),
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus_config, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        return err;
    }

    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_PIN_CS,
        .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = 20000000,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io;
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_config, &io);
    if (err != ESP_OK) {
        return err;
    }

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = LCD_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_st7789(io, &panel_config, &s_panel);
    if (err != ESP_OK) {
        return err;
    }
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, true);
#if CONFIG_USB_WIFI_LARGE_FONT
    esp_lcd_panel_swap_xy(s_panel, true);
    esp_lcd_panel_mirror(s_panel, false, true);
    esp_lcd_panel_set_gap(s_panel, 0, 34);
#else
    esp_lcd_panel_set_gap(s_panel, 34, 0);
#endif
    esp_lcd_panel_disp_on_off(s_panel, true);

    err = init_backlight();
    if (err != ESP_OK) {
        return err;
    }
    display_clear();
    display_present();
    return ESP_OK;
}

void display_clear(void)
{
    memset(s_framebuffer, 0, sizeof(s_framebuffer));
}

#if CONFIG_USB_WIFI_LARGE_FONT
static void draw_large_text(int line, int column, const char *text, uint16_t color)
{
    if (!s_panel || line < 0 || line >= LCD_HEIGHT / LCD_LINE_HEIGHT || column < 0) {
        return;
    }
    uint16_t *line_pixels = s_framebuffer + line * LCD_LINE_HEIGHT * LCD_WIDTH +
        LCD_TEXT_Y * LCD_WIDTH + LCD_TEXT_X;
    const uint16_t foreground = __builtin_bswap16(color);
    size_t length = strlen(text);
    if (column >= LCD_WIDTH / (ZX_FONT_WIDTH * LCD_SCALE)) {
        return;
    }
    size_t capacity = LCD_WIDTH / (ZX_FONT_WIDTH * LCD_SCALE) - column;
    if (length > capacity) {
        length = capacity;
    }
    for (size_t character = 0; character < length; ++character) {
        const uint8_t *glyph = zx_font_glyph((uint8_t)text[character]);
        const int x_origin = (column + character) * ZX_FONT_WIDTH * LCD_SCALE;
        for (int row = 0; row < ZX_FONT_HEIGHT; ++row) {
            for (int glyph_column = 0; glyph_column < ZX_FONT_WIDTH; ++glyph_column) {
                if (!(glyph[row] & (1U << (ZX_FONT_WIDTH - 1 - glyph_column)))) {
                    continue;
                }
                for (int dy = 0; dy < LCD_SCALE; ++dy) {
                    for (int dx = 0; dx < LCD_SCALE; ++dx) {
                        int x = x_origin + glyph_column * LCD_SCALE + dx;
                        int y = row * LCD_SCALE + dy;
                        line_pixels[y * LCD_WIDTH + x] = foreground;
                    }
                }
            }
        }
    }
}
#endif

void display_write_line(int line, const char *text, uint16_t color)
{
    if (!s_panel || line < 0 || line >= LCD_HEIGHT / LCD_LINE_HEIGHT) {
        return;
    }
#if CONFIG_USB_WIFI_LARGE_FONT
    uint16_t *line_pixels = s_framebuffer + line * LCD_LINE_HEIGHT * LCD_WIDTH +
        LCD_TEXT_Y * LCD_WIDTH + LCD_TEXT_X;
    memset(line_pixels, 0, LCD_TEXT_WIDTH * LCD_GLYPH_HEIGHT * sizeof(*line_pixels));
    draw_large_text(line, 0, text, color);
#else
    uint16_t *line_pixels = s_framebuffer + line * LCD_LINE_HEIGHT * LCD_WIDTH;
    memset(line_pixels, 0, LCD_WIDTH * LCD_GLYPH_HEIGHT * sizeof(*line_pixels));
    size_t length = strlen(text);
    const uint16_t foreground = __builtin_bswap16(color);
    if (length > 15) {
        length = 15;
    }
    for (size_t character = 0; character < length; ++character) {
        uint8_t glyph[5];
        get_glyph(text[character], glyph);
        const int x_origin = character * 11;
        for (int column = 0; column < 5; ++column) {
            for (int row = 0; row < 7; ++row) {
                if (!(glyph[column] & (1U << row))) {
                    continue;
                }
                for (int dy = 0; dy < 2; ++dy) {
                    for (int dx = 0; dx < 2; ++dx) {
                        int x = x_origin + column * 2 + dx;
                        int y = row * 2 + dy;
                        line_pixels[y * LCD_WIDTH + x] = foreground;
                    }
                }
            }
        }
    }
#endif
}

void display_write_span(int line, int column, const char *text, uint16_t color)
{
#if CONFIG_USB_WIFI_LARGE_FONT
    draw_large_text(line, column, text, color);
#else
    (void)line;
    (void)column;
    (void)text;
    (void)color;
#endif
}

void display_write_scrolling(int line, const char *text, uint32_t offset, uint16_t color)
{
#if CONFIG_USB_WIFI_LARGE_FONT
    if (!s_panel || line < 0 || line >= LCD_HEIGHT / LCD_LINE_HEIGHT) {
        return;
    }
    size_t length = strlen(text);
    if (length == 0) {
        return;
    }
    uint16_t *line_pixels = s_framebuffer + line * LCD_LINE_HEIGHT * LCD_WIDTH +
        LCD_TEXT_Y * LCD_WIDTH + LCD_TEXT_X;
    memset(line_pixels, 0, LCD_TEXT_WIDTH * LCD_GLYPH_HEIGHT * sizeof(*line_pixels));
    const uint16_t foreground = __builtin_bswap16(color);
    size_t period = (length + 2) * ZX_FONT_WIDTH * LCD_SCALE;
    for (int y = 0; y < LCD_GLYPH_HEIGHT; ++y) {
        for (int x = 0; x < LCD_TEXT_WIDTH; ++x) {
            size_t source = (x + offset) % period;
            size_t character = source / (ZX_FONT_WIDTH * LCD_SCALE);
            if (character >= length) {
                continue;
            }
            const uint8_t *glyph = zx_font_glyph((uint8_t)text[character]);
            int column = source % (ZX_FONT_WIDTH * LCD_SCALE) / LCD_SCALE;
            if (glyph[y / LCD_SCALE] & (1U << (ZX_FONT_WIDTH - 1 - column))) {
                line_pixels[y * LCD_WIDTH + x] = foreground;
            }
        }
    }
#else
    (void)line;
    (void)text;
    (void)offset;
    (void)color;
#endif
}

void display_write_inverted(int line, const char *text, uint16_t color, int columns)
{
#if CONFIG_USB_WIFI_LARGE_FONT
    if (!s_panel || line < 0 || line >= LCD_HEIGHT / LCD_LINE_HEIGHT || columns <= 0) {
        return;
    }
    if (columns > LCD_WIDTH / (ZX_FONT_WIDTH * LCD_SCALE)) {
        columns = LCD_WIDTH / (ZX_FONT_WIDTH * LCD_SCALE);
    }
    uint16_t *line_pixels = s_framebuffer + line * LCD_LINE_HEIGHT * LCD_WIDTH +
        LCD_TEXT_Y * LCD_WIDTH + LCD_TEXT_X;
    const uint16_t background = __builtin_bswap16(color);
    int width = columns * ZX_FONT_WIDTH * LCD_SCALE;
    for (int y = 0; y < LCD_GLYPH_HEIGHT; ++y) {
        for (int x = 0; x < width; ++x) {
            line_pixels[y * LCD_WIDTH + x] = background;
        }
    }
    draw_large_text(line, 0, text, DISPLAY_COLOR_BLACK);
#else
    (void)columns;
    display_write_line(line, text, color);
#endif
}

void display_draw_project_qr(void)
{
#if CONFIG_USB_WIFI_LARGE_FONT
    if (!s_panel) {
        return;
    }
    const uint16_t foreground = __builtin_bswap16(DISPLAY_COLOR_GRAY);
    for (int y = 0; y < PROJECT_QR_MODULES; ++y) {
        for (int x = 0; x < QR_DRAW_MODULES; ++x) {
            if (!project_qr_module(x, y)) {
                continue;
            }
            for (int dy = 0; dy < QR_MODULE_SIZE; ++dy) {
                for (int dx = 0; dx < QR_MODULE_SIZE; ++dx) {
                    int px = QR_X + x * QR_MODULE_SIZE + dx;
                    int py = QR_Y + y * QR_MODULE_SIZE + dy;
                    s_framebuffer[py * LCD_WIDTH + px] = foreground;
                }
            }
        }
    }
#endif
}

void display_present(void)
{
    if (s_panel) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_WIDTH, LCD_HEIGHT, s_framebuffer);
    }
}
