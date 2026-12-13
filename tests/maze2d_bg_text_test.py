#!/usr/bin/env python3
"""Maze2D (saga/HyperClub, Maze2D.lzh): the KING BG1 text ("TIME" and the white timer) must be the plain font.

Maze2D's BG1 is a 4-colour BAT plane whose microprogram reads IND CG0 *and* IND CG1, though the HuC6272 manual
(C6272_2 3.6.7, 4-colour mode: 1 CG access, offset 0) allows only offset 0.  The console shows clean glyphs
(Screenshot_20261214_000817.png).  The emulator once read offset 1 as the next cell row and ORed it into the latch,
so every glyph row was smeared into the one above it: a filled top row and the ' and " marks doubled at the bottom.

Check: glyph row 0 of both text rows (y=16 "TIME", y=24 timer) is blank and row 1 is not.

Usage: tests/maze2d_bg_text_test.py   (env: PCFXEMU, PCFX_BIOS_DIR, MAZE2D_LZH, MAZE2D_STATE)
"""
import os, struct, subprocess, sys, tempfile, zlib

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
EMU = os.environ.get('PCFXEMU', os.path.join(ROOT, 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS_DIR', os.path.expanduser('~/.pcfxemu'))
LZH = os.environ.get('MAZE2D_LZH', os.path.join(ROOT, 'Maze2D.lzh'))
STATE = os.environ.get('MAZE2D_STATE', os.path.expanduser('~/.pcfxemu/states/Maze2D_slot0.mcr'))


def read_png_rgba(path):
    """8-bit RGBA, non-interlaced: what pcfx-headless --screenshot writes."""
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n'
    pos, idat, w, h = 8, b'', 0, 0
    while pos < len(data):
        n, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b'IHDR':
            w, h, depth, ctype = struct.unpack('>IIBB', body[:10])
            assert depth == 8 and ctype == 6, 'expected 8-bit RGBA'
        elif kind == b'IDAT':
            idat += body
        pos += 12 + n
    raw, bpp, stride = zlib.decompress(idat), 4, w * 4
    rows, prev, i = [], bytearray(stride), 0
    for _ in range(h):
        f, line = raw[i], bytearray(raw[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    return w, h, rows



def count(rows, y, x0, x1, pred):
    return sum(1 for x in range(x0, x1) if pred(rows[y][4 * x:4 * x + 3]))


def main():
    for p in (EMU, LZH, STATE):
        if not os.path.exists(p):
            print('SKIP: missing', p)
            return 0
    with tempfile.TemporaryDirectory() as td:
        png = os.path.join(td, 'maze.png')
        subprocess.run([EMU, '--bios-dir', BIOS, '--state-in', STATE, '--frames', '2', '--screenshot', png, LZH],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        w, h, rows = read_png_rgba(png)
    white = lambda p: p[0] > 200 and p[1] > 200 and p[2] > 200
    red = lambda p: p[0] > 150 and p[1] < 100
    checks = [
        ('TIME glyph row 0 blank', count(rows, 16, 144, 256, red) == 0),
        ('TIME glyph row 1 drawn', count(rows, 17, 144, 256, red) > 0),
        ('timer glyph row 0 blank', count(rows, 24, 144, 256, white) == 0),
        ('timer glyph row 1 drawn', count(rows, 25, 144, 256, white) > 0),
    ]
    bad = [n for n, ok in checks if not ok]
    for n, ok in checks:
        print(('ok   ' if ok else 'FAIL ') + n)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
