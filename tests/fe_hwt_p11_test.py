#!/usr/bin/env python3
"""FE_game hardware test disc, page 11 (I/O stalls, the KING fetch off), pinned to a real console's capture (2026-12-01, the
video "2026-12-01 12-14-46.mkv", the table at 03:37) of the disc built at FE_game 6656df4 (saved as build/hwtest_20261201c).
Boots the disc, turns to page 11, runs it (I), reads g_hws from RAM.  Every expectation is a HARDWARE number.
Each pass of a run is a stopwatch read (0xFC0), its store, then one body; a held pass is one 2+ stopwatch ticks (15 clk) over
the usual.  Per body:  clk  clk per pass | A /100  held passes per 100 lines from line 40 | +clk  a held pass's extra clk |
pos  where in the line held passes end (clk after the raster counter's change) | B /100, +clk  the same in the blank.
Rows (no allowances; a miss is a FAIL):
  clk      within 5 %
  held     a body the console holds (/100 >= 20): /100 within 25, +clk within 4, pos within 45 (3 ticks)
  unheld   a body the console never holds (/100 <= 4): /100 at most 10
Held counts follow the loop's exact period against the line (a loop locks to the hold), so they move with any clk change.
Usage: tests/run_fe_hwt_p11_test.sh [-v]   (FE_HWT_DIR = the folder with fe_hwtest.cue and hwtest.map)"""
import atexit, os, re, struct, subprocess, sys, tempfile, shutil
HWT = os.environ.get('FE_HWT_DIR', '/home/anonymous/Documents/DEV/FE_game/build/hwtest_20261201c')
EMU = os.environ.get('PCFXEMU', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS', os.path.expanduser('~/.pcfxemu/pcfx.rom'))
VERBOSE = '-v' in sys.argv
# console, fetch off: clk x10, A held /100, A +clk, A pos, B held /100, B +clk
HW = [('-', 121, 0, 0, 0, 0, 0), ('nop', 162, 1, 28, 45, 4, 28), ('ldw', 262, 0, 0, 0, 0, 0), ('stw', 193, 82, 25, 1275, 110, 26),
      ('tets', 295, 35, 30, 1320, 34, 30), ('ksta', 295, 36, 30, 1275, 38, 30), ('vdc', 294, 36, 30, 1290, 36, 30),
      ('kwr', 244, 0, 0, 0, 0, 0), ('krd', 447, 54, 30, 1305, 71, 30), ('tsel', 142, 1, 30, 45, 4, 30),
      ('tmr', 213, 76, 23, 1260, 56, 23), ('wsk', 376, 103, 23, 1290, 110, 23), ('nc', 284, 91, 32, 1260, 75, 32)]
tmp = tempfile.mkdtemp()
atexit.register(shutil.rmtree, tmp, True)      # RAM dumps and saves: /tmp is a small tmpfs here
cmd = os.path.join(tmp, 'p.cmd')
# Page 9 (RAINBOW) reads its streams with this disc's eris_cd_read, which selects the drive without waiting for BUS FREE.  The
# drive holds BSY ~150 us after the message byte (console, hwtest4 page 8), so each back-to-back read's first selection fails and
# is retried (the SCSI test disc's B08 pitfall): the page takes ~3300 fields to load.  Its press gets that much longer.
P9_LOAD = 3600
SEQ = [('START', 2610)] * 7 + [('START', 2610 + P9_LOAD)] + [('START', 2610)] * 2 + [('A', 700)]   # one held press per page (90 fields): RUN x10 to page 11, I
f, c = 1900, []
for b, w in SEQ:
    c.append('%d %s\n%d NONE\n' % (f, b, f + 90)); f += 90 + w
open(cmd, 'w').write(''.join(c))
ram = os.path.join(tmp, 'r.ram')
subprocess.run([EMU, '--pcfx', '--bios-dir', BIOS, '--frames', str(f), '--save-dir', tmp, '--commands', cmd, '--dump', 'ram', ram,
                os.path.join(HWT, 'fe_hwtest.cue')], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
MAP = open(os.path.join(HWT, 'hwtest.map')).read()
G = int(re.search(r'^\s+0x([0-9a-f]+)\s+_?g_hws\s*$', MAP, re.M).group(1), 16)
r = open(ram, 'rb').read()
magic, runs, mode, done = struct.unpack_from('<4I', r, G)
if magic != 0x31535748 or not done & 1: sys.exit('page 11 did not run (magic %08x done %x)' % (magic, done))
fail, n = [], [0]
def check(name, got, hw, ok, unit=''):
    n[0] += 1
    if not ok: fail.append(name)
    if VERBOSE or not ok: print('%s %-12s emu %6s  HW %6s %s' % ('ok  ' if ok else 'FAIL', name, got, hw, unit))
for v, (name, clk, ra, xa, pa, rb, xb) in enumerate(HW):
    a = struct.unpack_from('<6H', r, G + 16 + (v * 2) * 12)       # mode 0 (fetch off): clk10, rate, ex, pos, base, n
    b = struct.unpack_from('<6H', r, G + 16 + (v * 2 + 1) * 12)
    check(name + ' clk', a[0] / 10, clk / 10, abs(a[0] - clk) <= .05 * clk, 'clk/pass')
    for part, got, hw, gx, hx, gp, hp in (('A', a[1], ra, a[2], xa, a[3], pa), ('B', b[1], rb, b[2], xb, None, None)):
        if hw >= 20:
            check('%s %s /100' % (name, part), got, hw, abs(got - hw) <= 25, 'held/100 lines')
            check('%s %s +clk' % (name, part), gx, hx, got > 0 and abs(gx - hx) <= 4, 'clk')
            if hp is not None: check('%s %s pos' % (name, part), gp, hp, got > 0 and abs(gp - hp) <= 45, 'clk')
        else:
            check('%s %s /100' % (name, part), got, hw, got <= 10, 'held/100 lines (never held)')
print('%d rows: %d ok, %d FAIL' % (n[0], n[0] - len(fail), len(fail)))
sys.exit(1 if fail else 0)
