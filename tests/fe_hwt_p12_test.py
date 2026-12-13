#!/usr/bin/env python3
"""FE_game hardware test disc, pages 12 (CPU 2) and 13 (FPU), pinned to a real console's capture (2026-12-01, the video
"2026-12-01 12-14-46.mkv", pages from 03:38) of the disc built at FE_game 6656df4 (saved as build/hwtest_20261201c).
Boots the disc, turns to page 12, runs it (I), turns to page 13, runs it, reads g_hw2 and g_hwf from RAM.
Every expectation is a HARDWARE number.
OPEN (FAIL rows, not hidden as gaps):
  S3          'setf' alone 1.75 clk an op against the console's 1.875
  K6          64 nops with the cache off: console 75.3 clk, the emulator's uncached fetch (fitted to DIAG12 K19) is slower
Usage: tests/run_fe_hwt_p12_test.sh [-v]   (FE_HWT_DIR = the folder with fe_hwtest.cue and hwtest.map)"""
import atexit, os, re, struct, subprocess, sys, tempfile, shutil
HWT = os.environ.get('FE_HWT_DIR', '/home/anonymous/Documents/DEV/FE_game/build/hwtest_20261201c')
EMU = os.environ.get('PCFXEMU', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS', os.path.expanduser('~/.pcfxemu/pcfx.rom'))
VERBOSE = '-v' in sys.argv
tmp = tempfile.mkdtemp()
atexit.register(shutil.rmtree, tmp, True)      # RAM dumps and saves: /tmp is a small tmpfs here
cmd = os.path.join(tmp, 'p.cmd')
# one held press per page (90 fields): RUN x11 to page 12, I, RUN, I
# Page 9 (RAINBOW) reads its streams with this disc's eris_cd_read, which selects the drive without waiting for BUS FREE.  The
# drive holds BSY ~150 us after the message byte (console, hwtest4 page 8), so each back-to-back read's first selection fails and
# is retried (the SCSI test disc's B08 pitfall): the page takes ~3300 fields to load.  Its press gets that much longer.
P9_LOAD = 3600
SEQ = [('START', 2610)] * 7 + [('START', 2610 + P9_LOAD)] + [('START', 2610)] * 3 + [('A', 500), ('START', 300), ('A', 500)]
f, c = 1900, []
for b, w in SEQ:
    c.append('%d %s\n%d NONE\n' % (f, b, f + 90)); f += 90 + w
open(cmd, 'w').write(''.join(c))
ram = os.path.join(tmp, 'r.ram')
subprocess.run([EMU, '--pcfx', '--bios-dir', BIOS, '--frames', str(f), '--save-dir', tmp, '--commands', cmd, '--dump', 'ram', ram,
                os.path.join(HWT, 'fe_hwtest.cue')], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
MAP = open(os.path.join(HWT, 'hwtest.map')).read()
sym = lambda n: int(re.search(r'^\s+0x([0-9a-f]+)\s+_?' + n + r'\s*$', MAP, re.M).group(1), 16)
r = open(ram, 'rb').read()
fail, gaps, n = [], [], [0]
def check(name, got, hw, tol):
    err = (got - hw) / hw if hw else (0.0 if got == hw else 1.0)
    tag = 'ok  ' if abs(err) <= tol else 'FAIL'
    if tag == 'FAIL': fail.append(name)
    n[0] += 1
    if VERBOSE or tag != 'ok  ': print('%s %-14s emu %6d  HW %6d  %+6.2f%%' % (tag, name, got, hw, 100 * err))
G = sym('g_hw2')
w = struct.unpack_from('<24I', r, G)
if not w[1]: sys.exit('page 12 did not run')
for i, hw in enumerate((230, 220, 150, 380, 230)): check('S%d' % (i + 1), w[2 + i], hw, .05)
# torn counts are a sample (~500 edges of 100000 pairs, pseudo-random waits whose phase follows the boot): 2 sigma is ~10 %
for i, hw in enumerate((486, 629, 660, 853, 1108)): check('gap %d torn' % (0, 1, 2, 4, 8)[i], w[7 + i], hw, .10)
for i, hw in enumerate((66, 85, 90, 116, 151)): check('gap %d clk10' % (0, 1, 2, 4, 8)[i], w[12 + i], hw, .10)
for i, hw in enumerate((3092, 431, 18473, 8310, 703, 753, 4550)): check('K%d' % (i + 1), w[17 + i], hw, .06)
G = sym('g_hwf')
FP = 16
v = struct.unpack_from('<%dI' % (2 + 6 * FP), r, G)
if v[0] != 0x31465748: sys.exit('page 13 did not run (magic %08x)' % v[0])
clk = v[2:2 + FP]; res = v[2 + FP:2 + 2 * FP]; ecr = v[2 + 3 * FP:2 + 4 * FP]; epc = v[2 + 5 * FP:2 + 6 * FP]
NAME = ['mov,mov', 'mul 1*1', 'mul 1.5^2', 'mul pi*e', 'mul 0*1.5', 'mul 1.5*0', 'mul allm', 'mul -1*3', 'mul ovf', 'mul unf',
        'int 3*5', 'int 2e7^2', 'int 1e9^2', 'int -1*2', 'addf 1.5', 'divf 1.5']
HWC = (37, 251, 251, 251, 91, 91, 252, 252, 1055, 261, 843, 261, 252, 842, 211, 431)
HWR = (0x3FC00000, 0x3F800000, 0x40100000, 0x4108A2C0, 0, 0, 0x407FFFFE, 0xC0400000, 0x5E800000, 0, 3, 0, 0x37BB2F4F, 0xFFFFFFFF,
       0x40400000, 0x3F800000)
HWE = (0, 0, 0, 0, 0, 0, 0, 0, 0x64, 0, 0x60, 0, 0, 0x60, 0, 0)
for k in range(FP):
    check(NAME[k] + ' clk', clk[k], HWC[k], .03)
    check(NAME[k] + ' res', res[k], HWR[k], 0)
    check(NAME[k] + ' ecr', ecr[k] & 0xFF, HWE[k], 0)
    if HWE[k]: check(NAME[k] + ' @', epc[k], 0, 0)
print('%d rows: %d ok, %d FAIL' % (n[0], n[0] - len(fail), len(fail)))
sys.exit(1 if fail else 0)
