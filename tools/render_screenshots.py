#!/usr/bin/env python3
"""Synthesize native-resolution firmware screens into one vertical PNG."""

# Written with the help of Kimi.

import argparse
import struct
import zlib
from pathlib import Path

import mk_zx_font as font

ROOT = Path(__file__).resolve().parent.parent
WIDTH = 320
HEIGHT = 172
LINE_HEIGHT = 32
TEXT_X = 4
TEXT_Y = 6
SCALE = 4
FONT_WIDTH = 6
FONT_HEIGHT = 8
TEXT_COLUMNS = 13
TEXT_WIDTH = TEXT_COLUMNS * FONT_WIDTH * SCALE
GLYPH_HEIGHT = FONT_HEIGHT * SCALE
PIXELS_PER_MM = (WIDTH ** 2 + HEIGHT ** 2) ** 0.5 / (1.47 * 25.4)
EXTERNAL_SPACING = 8
VERTICAL_MARGIN = 16
BODY_WIDTH = round(37 * PIXELS_PER_MM)
BODY_HEIGHT = round(20 * PIXELS_PER_MM)
CONNECTOR_EXTRUSION = round(15 * PIXELS_PER_MM)
CONNECTOR_WIDTH = round(12 * PIXELS_PER_MM)
CONNECTOR_NOTCH_OFFSET = round(3.5 * PIXELS_PER_MM)
CONNECTOR_NOTCH_LENGTH = round(2.0 * PIXELS_PER_MM)
CONNECTOR_NOTCH_WIDTH = round(2.5 * PIXELS_PER_MM)
CONNECTOR_NOTCH_SIDE = round(1.5 * PIXELS_PER_MM)
BUTTON_WIDTH = round(2.0 * PIXELS_PER_MM)
BUTTON_HEIGHT = round(1.5 * PIXELS_PER_MM)
BODY_RADIUS = 8
BODY_LEFT = EXTERNAL_SPACING + CONNECTOR_EXTRUSION
BODY_TOP = VERTICAL_MARGIN + BUTTON_HEIGHT
BODY_RIGHT = BODY_LEFT + BODY_WIDTH - 1
BODY_BOTTOM = BODY_TOP + BODY_HEIGHT - 1
SCREEN_OFFSET_X = BODY_LEFT + (BODY_WIDTH - WIDTH) // 2
SCREEN_OFFSET_Y = BODY_TOP + (BODY_HEIGHT - HEIGHT) // 2
DEVICE_WIDTH = BODY_RIGHT + 1 + EXTERNAL_SPACING
DEVICE_HEIGHT = BODY_BOTTOM + 1 + BUTTON_HEIGHT + VERTICAL_MARGIN
IP_ADDRESS = b"10.1.30.125"

BLACK = 0x0000
WHITE = 0xFFFF
GREEN = 0x07E0
YELLOW = 0xFFE0
RED = 0xF800
CYAN = 0x07FF
GRAY = 0xC618


def rgb565(value):
    red = (value >> 11) & 0x1F
    green = (value >> 5) & 0x3F
    blue = value & 0x1F
    return (
        (red << 3) | (red >> 2),
        (green << 2) | (green >> 4),
        (blue << 3) | (blue >> 2),
    )


class Frame:
    def __init__(self, glyphs, width=WIDTH, height=HEIGHT):
        self.glyphs = glyphs
        self.width = width
        self.height = height
        self.pixels = [BLACK] * (width * height)

    def set_pixel(self, x, y, color):
        self.pixels[y * self.width + x] = color

    def fill_rect(self, x, y, width, height, color):
        for py in range(y, y + height):
            for px in range(x, x + width):
                self.set_pixel(px, py, color)

    def rectangle(self, x, y, width, height, color):
        right = x + width - 1
        bottom = y + height - 1
        for px in range(x, right + 1):
            self.set_pixel(px, y, color)
            self.set_pixel(px, bottom, color)
        for py in range(y, bottom + 1):
            self.set_pixel(x, py, color)
            self.set_pixel(right, py, color)

    def button_outline(self, x, y, width, height, color, above_body):
        right = x + width - 1
        bottom = y + height - 1
        outer_y = y if above_body else bottom
        for px in range(x, right + 1):
            self.set_pixel(px, outer_y, color)
        for py in range(y, bottom + 1):
            self.set_pixel(x, py, color)
            self.set_pixel(right, py, color)

    def rounded_rectangle(self, x, y, width, height, radius, color):
        right = x + width - 1
        bottom = y + height - 1
        for px in range(x + radius, right - radius + 1):
            self.set_pixel(px, y, color)
            self.set_pixel(px, bottom, color)
        for py in range(y + radius, bottom - radius + 1):
            self.set_pixel(x, py, color)
            self.set_pixel(right, py, color)
        points = set()
        dx = radius
        dy = 0
        error = 1 - radius
        while dx >= dy:
            points.update((
                (dx, dy), (-dx, dy), (dx, -dy), (-dx, -dy),
                (dy, dx), (-dy, dx), (dy, -dx), (-dy, -dx),
            ))
            dy += 1
            if error < 0:
                error += 2 * dy + 1
            else:
                dx -= 1
                error += 2 * (dy - dx) + 1
        corners = (
            (x + radius, y + radius, -1, -1),
            (right - radius, y + radius, 1, -1),
            (right - radius, bottom - radius, 1, 1),
            (x + radius, bottom - radius, -1, 1),
        )
        for cx, cy, sx, sy in corners:
            for dx, dy in points:
                if dx * sx >= 0 and dy * sy >= 0:
                    self.set_pixel(cx + dx, cy + dy, color)

    def paste(self, source, x, y):
        for py in range(source.height):
            destination = (y + py) * self.width + x
            origin = py * source.width
            self.pixels[destination:destination + source.width] = \
                source.pixels[origin:origin + source.width]

    def write_span(self, line, column, text, color):
        if line < 0 or line >= HEIGHT // LINE_HEIGHT or column < 0:
            return
        if column >= WIDTH // (FONT_WIDTH * SCALE):
            return
        capacity = WIDTH // (FONT_WIDTH * SCALE) - column
        text = text[:capacity]
        x_base = TEXT_X + column * FONT_WIDTH * SCALE
        y_base = line * LINE_HEIGHT + TEXT_Y
        for character, cell in enumerate(text):
            glyph = self.glyphs.get(cell, bytes(FONT_HEIGHT))
            x_origin = x_base + character * FONT_WIDTH * SCALE
            for row in range(FONT_HEIGHT):
                for glyph_column in range(FONT_WIDTH):
                    if not glyph[row] & (1 << (FONT_WIDTH - 1 - glyph_column)):
                        continue
                    for dy in range(SCALE):
                        for dx in range(SCALE):
                            x = x_origin + glyph_column * SCALE + dx
                            y = y_base + row * SCALE + dy
                            self.set_pixel(x, y, color)

    def write_line(self, line, text, color):
        self.write_span(line, 0, text, color)

    def write_scrolling(self, line, text, offset, color):
        if not text:
            return
        period = (len(text) + 2) * FONT_WIDTH * SCALE
        y_base = line * LINE_HEIGHT + TEXT_Y
        for y in range(GLYPH_HEIGHT):
            for x in range(TEXT_WIDTH):
                source = (x + offset) % period
                character = source // (FONT_WIDTH * SCALE)
                if character >= len(text):
                    continue
                glyph = self.glyphs[text[character]]
                column = source % (FONT_WIDTH * SCALE) // SCALE
                if glyph[y // SCALE] & (1 << (FONT_WIDTH - 1 - column)):
                    self.set_pixel(TEXT_X + x, y_base + y, color)

    def write_inverted(self, line, text, color, columns):
        self.fill_rect(
            TEXT_X,
            line * LINE_HEIGHT + TEXT_Y,
            columns * FONT_WIDTH * SCALE,
            GLYPH_HEIGHT,
            color,
        )
        self.write_span(line, 0, text, BLACK)

    def draw_project_qr(self, rows):
        for y in range(33):
            for x in range(33):
                if rows[y][x][:3] != (0, 0, 0):
                    continue
                self.fill_rect(221 + x * 3, 37 + y * 3, 3, 3, GRAY)


def load_glyphs():
    rows, width, height = font.read_png(ROOT / "fonts/zx-cyr-6x8-koi8.png")
    if width != 32 * FONT_WIDTH or height != 8 * FONT_HEIGHT:
        raise ValueError("font PNG has unexpected dimensions")
    cells = font.ASCII_CODES + list(range(0xC0, 0x100)) + [0x7F]
    return {cell: font.cell_glyph(rows, cell) for cell in cells}


def boot_screen(glyphs):
    frame = Frame(glyphs)
    frame.write_line(0, b" \xeb\xe9\xe2\xe5\xf2-\xed\xf5\xfa\xe5\xea,", RED)
    frame.write_line(1, b"    \xed\xf5\xf2\xef\xed", RED)
    frame.write_line(3, b"PREPARING FAT", YELLOW)
    return frame


def main_screen(glyphs):
    frame = Frame(glyphs)
    frame.write_line(0, b" ^ MENU/ACT", RED)
    frame.write_span(1, 0, b"USB", YELLOW)
    frame.write_span(1, 3, b"-", WHITE)
    frame.write_span(1, 4, b"WIFI", GRAY)
    frame.write_span(2, 0, b"FAT16", CYAN)
    frame.write_span(2, 6, b"2G", CYAN)
    frame.write_span(2, 10, b"uSD", GREEN)
    frame.write_line(3, b"Station", GREEN)
    frame.write_line(4, IP_ADDRESS, CYAN)
    return frame


def menu_screen(glyphs, qr_rows):
    frame = Frame(glyphs)
    frame.write_line(0, b" ^ HOLD: ACT", RED)
    items = (b"RETURN", b"SET UP AP", b"TO WIFI", b"HELP")
    for index, item in enumerate(items):
        if index == 1:
            frame.write_inverted(index + 1, item, YELLOW, 9)
        else:
            frame.write_line(index + 1, item, YELLOW)
    frame.draw_project_qr(qr_rows)
    return frame


def help_screen(glyphs):
    frame = Frame(glyphs)
    frame.write_line(0, b" ^ RETURN", RED)
    frame.write_scrolling(1, b"net start WebClient", 0, GRAY)
    explorer = b"//" + IP_ADDRESS
    if len(explorer) > TEXT_COLUMNS:
        frame.write_scrolling(2, explorer, 0, CYAN)
    else:
        frame.write_line(2, explorer, CYAN)
    frame.write_line(3, b"IP/-usb", GRAY)
    frame.write_line(4, b"IP/-wifi", GRAY)
    return frame


def caret_center_x(glyphs):
    glyph = glyphs[ord("^")]
    columns = [column for column in range(FONT_WIDTH)
        if any(row & (1 << (FONT_WIDTH - 1 - column)) for row in glyph)]
    offset = (min(columns) + max(columns) + 1) * SCALE // 2
    return SCREEN_OFFSET_X + TEXT_X + FONT_WIDTH * SCALE + offset


def outline_device(screen):
    frame = Frame(screen.glyphs, DEVICE_WIDTH, DEVICE_HEIGHT)
    frame.rounded_rectangle(
        BODY_LEFT,
        BODY_TOP,
        BODY_WIDTH,
        BODY_HEIGHT,
        BODY_RADIUS,
        GRAY,
    )
    button_x = caret_center_x(screen.glyphs) - BUTTON_WIDTH // 2
    frame.button_outline(
        button_x, VERTICAL_MARGIN, BUTTON_WIDTH, BUTTON_HEIGHT, GRAY, True)
    frame.button_outline(
        button_x, BODY_BOTTOM + 1, BUTTON_WIDTH, BUTTON_HEIGHT, GRAY, False)
    connector_y = BODY_TOP + (BODY_HEIGHT - CONNECTOR_WIDTH) // 2
    frame.rectangle(
        BODY_LEFT - CONNECTOR_EXTRUSION,
        connector_y,
        CONNECTOR_EXTRUSION + 1,
        CONNECTOR_WIDTH,
        GRAY,
    )
    connector_left = BODY_LEFT - CONNECTOR_EXTRUSION
    notch_x = connector_left + CONNECTOR_NOTCH_OFFSET
    notch_y = connector_y + CONNECTOR_NOTCH_SIDE
    frame.rectangle(notch_x, notch_y, CONNECTOR_NOTCH_LENGTH, CONNECTOR_NOTCH_WIDTH, GRAY)
    notch_y = connector_y + CONNECTOR_WIDTH - CONNECTOR_NOTCH_SIDE - CONNECTOR_NOTCH_WIDTH
    frame.rectangle(notch_x, notch_y, CONNECTOR_NOTCH_LENGTH, CONNECTOR_NOTCH_WIDTH, GRAY)
    frame.paste(screen, SCREEN_OFFSET_X, SCREEN_OFFSET_Y)
    return frame


def write_png(path, screens):
    raw = bytearray()
    width = screens[0].width
    height = sum(screen.height for screen in screens)
    for screen in screens:
        if screen.width != width:
            raise ValueError("all screens must have the same width")
        for y in range(screen.height):
            raw.append(0)
            for value in screen.pixels[y * width:(y + 1) * width]:
                raw.extend(rgb565(value))
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    output = bytearray(b"\x89PNG\r\n\x1a\n")
    output += font.png_chunk(b"IHDR", header)
    output += font.png_chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    output += font.png_chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(output)
    return width, height


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", nargs="?", type=Path, default=ROOT / "release-screenshots.png")
    args = parser.parse_args()
    glyphs = load_glyphs()
    qr_rows, qr_width, qr_height = font.read_png(ROOT / "fonts/project-qr.png")
    if (qr_width, qr_height) != (33, 33):
        raise ValueError("project QR PNG has unexpected dimensions")
    screens = [
        boot_screen(glyphs),
        main_screen(glyphs),
        menu_screen(glyphs, qr_rows),
        help_screen(glyphs),
    ]
    devices = [outline_device(screen) for screen in screens]
    width, height = write_png(args.output, devices)
    print(f"Wrote {args.output} ({width}x{height})")


if __name__ == "__main__":
    main()
