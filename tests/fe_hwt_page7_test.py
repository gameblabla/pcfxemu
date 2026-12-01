#!/usr/bin/env python3
"""FE_game hardware test disc, page 7 (KING fuzz passes A, B, C), pinned to a real console's photos (2026-12-01).
Boots the disc, turns to page 7, runs passes A-C, reads g_kf from RAM.  Every expectation is a HARDWARE number (ns).
Usage: tests/run_fe_hwt_page7_test.sh [-v]   (FE_HWT_DIR = the folder with fe_hwtest.cue and hwtest.map)"""
import os, re, struct, subprocess, sys, tempfile
HWT = os.environ.get('FE_HWT_DIR', '/home/anonymous/Documents/DEV/FE_game/build/pcfx_hwtest')
EMU = os.environ.get('PCFXEMU', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS', os.path.expanduser('~/.pcfxemu/pcfx.rom'))
VERBOSE = '-v' in sys.argv
tmp = tempfile.mkdtemp()
cmd = os.path.join(tmp, 'p.cmd')
# RUN x6 to page 7 (pages 3 and 5 compute for a while), then I three times: passes A, B, C
open(cmd, 'w').write(''.join('%d START\n%d NONE\n' % (f, f + 10) for f in (1600, 1700, 3000, 3200, 3400, 5000, 5200, 5400, 5500)) +
                     ''.join('%d A\n%d NONE\n' % (f, f + 10) for f in (5600, 8200, 9400)))
ram = os.path.join(tmp, 'r.ram')
subprocess.run([EMU, '--pcfx', '--bios-dir', BIOS, '--frames', '9500', '--save-dir', tmp, '--commands', cmd, '--dump', 'ram', ram,
                os.path.join(HWT, 'fe_hwtest.cue')], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
G = int(re.search(r'^\s+0x([0-9a-f]+)\s+g_kf\s*$', open(os.path.join(HWT, 'hwtest.map')).read(), re.M).group(1), 16)
r = open(ram, 'rb').read()
magic, state = struct.unpack_from('<2I', r, G)
if magic != 0x4B465A31 or state != 3: sys.exit('page 7 passes did not run (magic %08x state %d)' % (magic, state))
km = lambda o: struct.unpack_from('<8H', r, G + o)
A = [[km(28 + (m * 16 + c) * 16) for c in range(16)] for m in range(6)]
B = [[km(1564 + (m * 9 + n) * 16) for n in range(9)] for m in range(3)]
rl = struct.unpack_from('<128H', r, G + 1996); rh = struct.unpack_from('<128H', r, G + 2252)
a10, a15 = struct.unpack_from('<2H', r, G + 3020)
fail, gaps, n = [], [], [0]
def check(name, got, hw, tol, gap=None):
    err = (got - hw) / hw if hw else (0.0 if got == hw else 1.0)
    tag = 'ok  ' if abs(err) <= tol else ('GAP ' if gap is not None and abs(err) <= gap else 'FAIL')
    (fail if tag == 'FAIL' else gaps if tag == 'GAP ' else []).append(name); n[0] += 1
    if VERBOSE or tag != 'ok  ': print('%s %-16s emu %6d  HW %6d  %+6.2f%%' % (tag, name, got, hw, 100 * err))
MN = ['4', '16', '256', '64K', '16M', 'BAT']
# Known gap: loops with no fetch in the way (NOP, the blank, microprogram off) run 6-10 % fast, the CPU loop-speed gap of page 1's T1/T2.
LOOP = .11
for m in range(6):
    check('WA nop ' + MN[m], A[m][0][0], 1300, .03, LOOP)
    check('WA cg0 ' + MN[m], A[m][1][0], 3750 if m in (0, 2, 4, 5) else 3820, .04)
    check('WA cg2 ' + MN[m], A[m][3][0], 1300, .03, LOOP)
    check('WA cg3 ' + MN[m], A[m][4][0], 3750, .04)
    check('WB cg0 ' + MN[m], A[m][1][1], 570, .03, LOOP)
    check('WB cg2 ' + MN[m], A[m][3][1], 2780 if m in (0, 2, 4) else 570, .11 if m in (0, 2, 4) else .03, None if m in (0, 2, 4) else LOOP)
    check('RR cg0 ' + MN[m], A[m][1][2], 12770 if m in (0, 2, 4) else 3370, .03)
    check('RR cg2 ' + MN[m], A[m][3][2], 3370, .06)
for m, nm in enumerate(['64K', '256', '16']):
    check('B WA n=8 ' + nm, B[m][8][0], 3820, .03)
    check('B WA n=4 ' + nm, B[m][4][0], 1300, .03, LOOP)
    check('B RR n=8 ' + nm, B[m][8][2], 12770 if m == 1 else 3370, .03)
    check('B RS n=8 ' + nm, B[m][8][3], 38430 // 10 if m == 1 else 944, .03, LOOP)
    check('B W32 n=8 ' + nm, B[m][8][4], 1123, .04)
    check('B VB ' + nm, B[m][8][5], 1217, .03, LOOP)
for i in range(0x10, 0x16): check('C reg %02x lo' % i, rl[i], 0x2222, 0); check('C reg %02x hi' % i, rh[i], 0x2222, 0)
check('C 0x0F hi', rh[0x0F], 0, 0); check('C 0x90', a10, 0x2222, 0); check('C 0x95', a15, 0x2222, 0)
print('%d rows: %d ok, %d known gaps, %d FAIL' % (n[0], n[0] - len(fail) - len(gaps), len(gaps), len(fail)))
sys.exit(1 if fail else 0)
