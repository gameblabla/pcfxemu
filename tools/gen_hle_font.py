#!/usr/bin/env python3
"""Generate clean-room Japanese Kana/Kanji bitmap tables for PC-FX HLE BIOS.

Source font: Noto Sans CJK JP (SIL Open Font License 1.1).
Contains NO copyrighted NEC/Hudson BIOS bytes or font data.

Output:
  mednafen/pcfx/pcfx_hle_font.h
  mednafen/pcfx/pcfx_hle_font.c
"""

from __future__ import annotations

import os
import struct
import zlib
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

FONT_CANDIDATES = [
    "/usr/share/fonts/noto/NotoSansCJK-Medium.ttc",
    "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc",
]


def find_font_path() -> str:
    for p in FONT_CANDIDATES:
        if os.path.exists(p):
            return p
    raise FileNotFoundError("Noto Sans CJK JP TTC not found in /usr/share/fonts/noto/")


def collect_sjis_codes() -> list[int]:
    """Collect valid JIS X 0208 Shift-JIS codes (symbols, kana, Level 1 & 2 kanji)."""
    codes: list[int] = []
    # Standard JIS X 0208 Shift-JIS lead bytes: 0x81..0x9F, 0xE0..0xEA (plus 0x87 NEC specials via cp932)
    leads = list(range(0x81, 0xA0)) + list(range(0xE0, 0xEB))
    trails = list(range(0x40, 0x7F)) + list(range(0x80, 0xFD))
    for lead in leads:
        for trail in trails:
            b = bytes([lead, trail])
            try:
                ch = b.decode("shift_jis")
            except UnicodeDecodeError:
                continue
            if len(ch) == 1:
                codes.append((lead << 8) | trail)
    return codes


def build_ranges(codes: list[int]) -> list[tuple[int, int]]:
    """Group sorted Shift-JIS codes into contiguous (start, end) ranges."""
    assert codes, "no codes"
    ranges: list[tuple[int, int]] = []
    s = e = codes[0]
    for c in codes[1:]:
        if c == e + 1:
            e = c
        else:
            ranges.append((s, e))
            s = e = c
    ranges.append((s, e))
    return ranges


def render_glyph_bits(font: ImageFont.FreeTypeFont, ch: str, width: int, height: int,
                      size: int, threshold: int = 96) -> list[int]:
    """Render a single character into `height` row bitmasks (MSB = leftmost pixel)."""
    img = Image.new("L", (width, height), 0)
    draw = ImageDraw.Draw(img)
    # Render using top-left anchor with slight centering based on font bbox.
    bbox = draw.textbbox((0, 0), ch, font=font)
    gw = bbox[2] - bbox[0]
    gh = bbox[3] - bbox[1]
    ox = (width - gw) // 2 - bbox[0]
    oy = (height - gh) // 2 - bbox[1]
    # Keep within bounds softly if glyph slightly exceeds box
    if ox > 2:
        ox = 2
    if oy > 2:
        oy = 2
    draw.text((ox, oy), ch, fill=255, font=font)
    px = img.load()
    rows: list[int] = []
    for y in range(height):
        row = 0
        for x in range(width):
            row = (row << 1) | (1 if px[x, y] >= threshold else 0)
        rows.append(row)
    return rows


def pack_16x16(rows: list[int]) -> bytes:
    """16 rows * 2 bytes big-endian (32 bytes)."""
    out = bytearray(32)
    for y in range(16):
        r = rows[y] & 0xFFFF
        out[y * 2 + 0] = (r >> 8) & 0xFF
        out[y * 2 + 1] = r & 0xFF
    return bytes(out)


def pack_12x12(rows: list[int]) -> bytes:
    """12 rows * 12 bits tightly packed MSB-first (18 bytes)."""
    out = bytearray(18)
    for pair in range(6):
        r0 = rows[pair * 2 + 0] & 0xFFF
        r1 = rows[pair * 2 + 1] & 0xFFF
        out[pair * 3 + 0] = (r0 >> 4) & 0xFF
        out[pair * 3 + 1] = ((r0 & 0xF) << 4) | ((r1 >> 8) & 0xF)
        out[pair * 3 + 2] = r1 & 0xFF
    return bytes(out)


def pack_8xh(rows: list[int], height: int) -> bytes:
    return bytes(r & 0xFF for r in rows[:height])


def format_c_array(name: str, data: bytes) -> str:
    lines = [f"const uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        lines.append("    " + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
    lines.append("};")
    return "\n".join(lines)


def main() -> None:
    font_path = find_font_path()
    print(f"Using font: {font_path} (face 0 = Noto Sans CJK JP, SIL OFL 1.1)")

    # Slightly smaller em size gives clean 1-bit legibility inside 16x16 / 12x12 boxes.
    font16 = ImageFont.truetype(font_path, 15, index=0)
    font12 = ImageFont.truetype(font_path, 11, index=0)
    font_ank16 = ImageFont.truetype(font_path, 14, index=0)
    font_ank12 = ImageFont.truetype(font_path, 10, index=0)
    font_ank8 = ImageFont.truetype(font_path, 8, index=0)

    codes = collect_sjis_codes()
    ranges = build_ranges(codes)
    print(f"Collected {len(codes)} Shift-JIS characters in {len(ranges)} contiguous ranges")
    assert len(ranges) <= 255, f"too many ranges: {len(ranges)}"

    # Build PC-FX BIOS Shift-JIS font tables:
    #   byte 0: pixel height/width (16 or 12)
    #   byte 1: range count
    #   bytes 2..: range_count * { uint16_le start_sjis; uint16_le end_sjis; }
    #   followed by contiguous glyph bitmaps in range order.
    header16 = bytearray([16, len(ranges)])
    header12 = bytearray([12, len(ranges)])
    for s, e in ranges:
        header16 += struct.pack("<HH", s, e)
        header12 += struct.pack("<HH", s, e)

    body16 = bytearray()
    body12 = bytearray()
    for c in codes:
        ch = bytes([(c >> 8) & 0xFF, c & 0xFF]).decode("shift_jis")
        rows16 = render_glyph_bits(font16, ch, 16, 16, 15, threshold=90)
        rows12 = render_glyph_bits(font12, ch, 12, 12, 11, threshold=85)
        body16 += pack_16x16(rows16)
        body12 += pack_12x12(rows12)

    table16 = bytes(header16 + body16)
    table12 = bytes(header12 + body12)

    # Halfwidth Katakana (0xA1..0xDF, 63 chars) for ANK tables
    hk_8x16 = bytearray()
    hk_8x12 = bytearray()
    hk_6x12 = bytearray()
    hk_8x8 = bytearray()
    for code in range(0xA1, 0xE0):
        ch = bytes([code]).decode("shift_jis")
        hk_8x16 += pack_8xh(render_glyph_bits(font_ank16, ch, 8, 16, 14, threshold=85), 16)
        hk_8x12 += pack_8xh(render_glyph_bits(font_ank12, ch, 8, 12, 10, threshold=85), 12)
        hk_6x12 += pack_8xh(render_glyph_bits(font_ank12, ch, 6, 12, 10, threshold=85), 12)
        hk_8x8  += pack_8xh(render_glyph_bits(font_ank8,  ch, 8,  8,  8, threshold=85),  8)

    z16 = zlib.compress(table16, level=9)
    z12 = zlib.compress(table12, level=9)

    print(f"Kanji16 table: {len(table16)} bytes -> {len(z16)} bytes zlib")
    print(f"Kanji12 table: {len(table12)} bytes -> {len(z12)} bytes zlib")

    out_dir = Path("mednafen/pcfx")
    h_path = out_dir / "pcfx_hle_font.h"
    c_path = out_dir / "pcfx_hle_font.c"

    h_text = f"""/*
 * Clean-room Japanese Kana/Kanji bitmap fonts for the PC-FX HLE BIOS.
 *
 * Generated by tools/gen_hle_font.py from Noto Sans CJK JP
 * (SIL Open Font License 1.1). Contains NO NEC/Hudson BIOS bytes.
 */
#ifndef PCFX_HLE_FONT_H
#define PCFX_HLE_FONT_H

#include <stdint.h>
#include <stddef.h>

#define PCFX_HLE_KANJI16_RAW_SIZE  {len(table16)}u
#define PCFX_HLE_KANJI12_RAW_SIZE  {len(table12)}u
#define PCFX_HLE_KANJI16_Z_SIZE    {len(z16)}u
#define PCFX_HLE_KANJI12_Z_SIZE    {len(z12)}u
#define PCFX_HLE_HKANA_FIRST       0xA1u
#define PCFX_HLE_HKANA_COUNT       {0xE0 - 0xA1}u

extern const uint8_t pcfx_hle_kanji16_z[{len(z16)}];
extern const uint8_t pcfx_hle_kanji12_z[{len(z12)}];
extern const uint8_t pcfx_hle_hkana_8x16[PCFX_HLE_HKANA_COUNT * 16u];
extern const uint8_t pcfx_hle_hkana_8x12[PCFX_HLE_HKANA_COUNT * 12u];
extern const uint8_t pcfx_hle_hkana_6x12[PCFX_HLE_HKANA_COUNT * 12u];
extern const uint8_t pcfx_hle_hkana_8x8[PCFX_HLE_HKANA_COUNT * 8u];

#endif /* PCFX_HLE_FONT_H */
"""

    c_parts = [
        "/*",
        " * Clean-room Japanese Kana/Kanji bitmap fonts for the PC-FX HLE BIOS.",
        " *",
        " * Generated by tools/gen_hle_font.py from Noto Sans CJK JP",
        " * (Copyright Google LLC / Adobe, licensed under the SIL Open Font License 1.1).",
        " * Contains NO copyrighted NEC/Hudson BIOS bytes or font data.",
        " */",
        '#include "pcfx_hle_font.h"',
        "",
        format_c_array("pcfx_hle_kanji16_z", z16),
        "",
        format_c_array("pcfx_hle_kanji12_z", z12),
        "",
        format_c_array("pcfx_hle_hkana_8x16", bytes(hk_8x16)),
        "",
        format_c_array("pcfx_hle_hkana_8x12", bytes(hk_8x12)),
        "",
        format_c_array("pcfx_hle_hkana_6x12", bytes(hk_6x12)),
        "",
        format_c_array("pcfx_hle_hkana_8x8", bytes(hk_8x8)),
        "",
    ]

    h_path.write_text(h_text, encoding="utf-8")
    c_path.write_text("\n".join(c_parts), encoding="utf-8")
    print(f"Wrote {h_path} and {c_path}")


if __name__ == "__main__":
    main()
