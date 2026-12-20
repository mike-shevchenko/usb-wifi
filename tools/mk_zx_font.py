#!/usr/bin/env python3
"""Prepare the ZX Cyr 6x8 KOI8-R PNG and generate its firmware glyph table."""

# Written with the help of Kimi.

import argparse
import binascii
import json
import struct
import zlib
from pathlib import Path

WIDTH = 6
HEIGHT = 8
ASCII_CODES = list(range(0x20, 0x7F))
RUSSIAN = [ord(bytes([cell]).decode("koi8_r")) for cell in range(0xC0, 0x100)]
SQUARE = 0x25A1
PAPERS = ((0xFF, 0xFF, 0xFF), (0xC0, 0xC0, 0xC0))
INKS = ((0x00, 0x00, 0x80), (0x00, 0x00, 0x00))


def png_chunk(kind, data):
    return (struct.pack(">I", len(data)) + kind + data
            + struct.pack(">I", binascii.crc32(kind + data) & 0xFFFFFFFF))


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def read_png(path):
    data = Path(path).read_bytes()
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ValueError(f"{path}: not a PNG file")
    position = 8
    header = None
    compressed = bytearray()
    while position < len(data):
        size = struct.unpack(">I", data[position:position + 4])[0]
        kind = data[position + 4:position + 8]
        body = data[position + 8:position + 8 + size]
        crc = struct.unpack(">I", data[position + 8 + size:position + 12 + size])[0]
        if crc != binascii.crc32(kind + body) & 0xFFFFFFFF:
            raise ValueError(f"{path}: bad PNG chunk CRC")
        position += 12 + size
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            compressed += body
        elif kind == b"IEND":
            break
    if header is None:
        raise ValueError(f"{path}: no PNG header")
    width, height, depth, color, compression, filtering, interlace = header
    if depth != 8 or color not in (2, 6) or compression or filtering or interlace:
        raise ValueError(f"{path}: expected non-interlaced 8-bit RGB/RGBA")
    channels = 3 if color == 2 else 4
    stride = width * channels
    raw = zlib.decompress(bytes(compressed))
    if len(raw) != (stride + 1) * height:
        raise ValueError(f"{path}: wrong pixel data length")
    rows = []
    prior = bytearray(stride)
    position = 0
    for _ in range(height):
        filter_type = raw[position]
        row = bytearray(raw[position + 1:position + 1 + stride])
        position += stride + 1
        for x in range(stride):
            left = row[x - channels] if x >= channels else 0
            above = prior[x]
            upper_left = prior[x - channels] if x >= channels else 0
            if filter_type == 1:
                row[x] = (row[x] + left) & 0xFF
            elif filter_type == 2:
                row[x] = (row[x] + above) & 0xFF
            elif filter_type == 3:
                row[x] = (row[x] + (left + above) // 2) & 0xFF
            elif filter_type == 4:
                row[x] = (row[x] + paeth(left, above, upper_left)) & 0xFF
            elif filter_type != 0:
                raise ValueError(f"{path}: unknown PNG filter")
        rows.append([tuple(row[x:x + channels]) for x in range(0, stride, channels)])
        prior = row
    return rows, width, height


def cell_glyph(rows, cell, width=WIDTH, height=HEIGHT):
    cell_x, cell_y = cell % 32, cell // 32
    paper = PAPERS[(cell_x + cell_y) % 2]
    glyph = []
    for y in range(height):
        bits = 0
        for x in range(width):
            pixel = rows[cell_y * height + y][cell_x * width + x]
            alpha = pixel[3] if len(pixel) == 4 else 0xFF
            rgb = pixel[:3]
            if alpha == 0 or rgb == paper:
                continue
            if alpha != 0xFF or rgb not in INKS:
                raise ValueError(f"unexpected color in cell 0x{cell:02x}")
            bits |= 1 << (width - 1 - x)
        glyph.append(bits)
    return glyph


def write_sheet(path, glyphs):
    raw = bytearray()
    for cell_y in range(8):
        for y in range(HEIGHT):
            raw.append(0)
            for cell_x in range(32):
                cell = cell_y * 32 + cell_x
                paper, ink = ((255, 255, 255, 255), (0, 0, 128, 255)) \
                    if (cell_x + cell_y) % 2 == 0 else ((192, 192, 192, 255), (0, 0, 0, 255))
                glyph = glyphs.get(cell)
                if glyph is None:
                    raw += bytes((0, 0, 0, 0)) * WIDTH
                    continue
                for x in range(WIDTH):
                    raw += bytes(ink if glyph[y] & (1 << (WIDTH - 1 - x)) else paper)
    header = struct.pack(">IIBBBBB", 32 * WIDTH, 8 * HEIGHT, 8, 6, 0, 0, 0)
    output = bytearray(b"\x89PNG\r\n\x1a\n")
    output += png_chunk(b"IHDR", header)
    output += png_chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    output += png_chunk(b"IEND", b"")
    output_path = Path(path)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(output)


def assigned_cells():
    cells = {code: code for code in ASCII_CODES}
    cells.update({cell: code for cell, code in zip(range(0xC0, 0x100), RUSSIAN)})
    cells[0x7F] = SQUARE
    return cells


def source_codes(directory):
    model = json.loads((Path(directory) / "ttf.json").read_text(encoding="ascii"))
    encoding = model["codepage"]
    patches = {int(cell, 16): int(code, 16) for cell, code in model["codepage_patches"].items()}
    result = {}
    for cell in range(256):
        if cell in patches:
            result[patches[cell]] = cell
            continue
        try:
            result[ord(bytes([cell]).decode(encoding))] = cell
        except UnicodeDecodeError:
            pass
    return result, model["png"]


def prepare(source, output):
    source = Path(source)
    codes, png_name = source_codes(source)
    rows, width, height = read_png(source / png_name)
    if width != 32 * WIDTH or height not in (7 * HEIGHT, 8 * HEIGHT):
        raise ValueError("source PNG does not contain 32 by 7 or 8 cells of 6x8 pixels")
    glyphs = {}
    for cell, code in assigned_cells().items():
        if code == SQUARE:
            glyphs[cell] = [0, 0x3F, 0x21, 0x21, 0x21, 0x21, 0x3F, 0]
            continue
        if code not in codes:
            raise ValueError(f"source has no glyph for U+{code:04X}")
        glyph = cell_glyph(rows, codes[code] - 32)
        if code != 0x20 and not any(glyph):
            raise ValueError(f"source glyph U+{code:04X} is blank")
        glyphs[cell] = glyph
    write_sheet(output, glyphs)


def generate(source, output):
    rows, width, height = read_png(source)
    if width != 32 * WIDTH or height != 8 * HEIGHT:
        raise ValueError("font PNG does not contain 32 by 8 cells of 6x8 pixels")
    assigned = assigned_cells()
    cells = {cell: cell_glyph(rows, cell) for cell in range(256)}
    for cell, glyph in cells.items():
        if cell not in assigned and any(glyph):
            raise ValueError(f"unassigned cell 0x{cell:02x} is not blank")
    order = ASCII_CODES + list(range(0xC0, 0x100)) + [0x7F]
    lines = [
        "/* Generated by tools/mk_zx_font.py; do not edit. */",
        '#include "zx_font.h"',
        "",
        "const uint8_t zx_font_glyphs[ZX_FONT_GLYPH_COUNT][ZX_FONT_HEIGHT] = {",
    ]
    for cell in order:
        glyph = cells[cell]
        if cell != 0x20 and not any(glyph):
            raise ValueError(f"font cell 0x{cell:02x} is blank")
        values = ", ".join(f"0x{value:02x}" for value in glyph)
        lines.append(f"    {{{values}}}, /* 0x{cell:02x} */")
    lines += [
        "};",
        "",
        "const uint8_t *zx_font_glyph(uint8_t cell)",
        "{",
        "    static const uint8_t blank[ZX_FONT_HEIGHT];",
        "    if (cell >= 0x20 && cell <= 0x7e) {",
        "        return zx_font_glyphs[cell - 0x20];",
        "    }",
        "    if (cell >= 0xc0) {",
        "        return zx_font_glyphs[0x5f + cell - 0xc0];",
        "    }",
        "    if (cell == 0x7f) {",
        "        return zx_font_glyphs[ZX_FONT_GLYPH_COUNT - 1];",
        "    }",
        "    return blank;",
        "}",
        "",
    ]
    Path(output).write_text("\n".join(lines), encoding="ascii", newline="\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)
    prepare_parser = subparsers.add_parser("prepare")
    prepare_parser.add_argument("source", help="ZX Cyr .ttf.files directory")
    prepare_parser.add_argument("output", help="KOI8-R PNG")
    generate_parser = subparsers.add_parser("generate")
    generate_parser.add_argument("source", help="KOI8-R PNG")
    generate_parser.add_argument("output", help="generated C source")
    args = parser.parse_args()
    if args.command == "prepare":
        prepare(args.source, args.output)
    else:
        generate(args.source, args.output)


if __name__ == "__main__":
    main()
