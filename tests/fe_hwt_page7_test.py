#!/usr/bin/env python3
"""FE_game hardware test disc (the current build), pinned to a real console's capture (2026-12-01, the video
"2026-12-01 06-29-53.mkv"): page 1, page 5 and page 7 (KING fuzz passes A, B, C).
Boots the disc, turns to page 7 (pages 1 and 5 run on the way), runs passes A-C, reads g_hwt, g_hwl and g_kf from RAM.
Every expectation is a HARDWARE number.
OPEN (FAIL rows, not hidden as gaps): raster pairs.  The console tore 3797 of 400000 page 1 pairs and 0 of 200000 page 5
pairs; both loops are the same 'in.h 0x300; shr; andi; in.h 0x300' at the same alignment, so the count is set by the
loop's exact period against the 1365-clk line (with interrupts off a loop whose period divides the line keeps one phase
and never tears), not by TETSU.  It cannot match until the CPU loop timing is exact (the loop-speed gap below).
Usage: tests/run_fe_hwt_page7_test.sh [-v]   (FE_HWT_DIR = the folder with fe_hwtest.cue and hwtest.map)"""
import atexit, os, re, struct, subprocess, sys, tempfile, shutil
# The disc filmed 2026-12-01 06:29, unpacked from FE_game build/pcfx_hwtest/hardware_test_pcfx_fe_specific-2nd-test.zip (built 06:22).
# build/hwtest_20261201b is NOT that disc: its fe_hwtest.bin/.cue/.map are hard links to build/pcfx_hwtest that the 2026-12-02
# rebuild overwrote, and its hwtest.elf is an 08:28 build.  Those place T1's raster loop at 0xdcbc (36 clk a pass) where the
# filmed disc has it at 0xba1e (37: its branch lands on a 32-bit instruction at 4n+2), and the raster rows follow that period.
HWT = os.environ.get('FE_HWT_DIR', '/home/anonymous/Documents/DEV/FE_game/build/hwtest_20261201b_console')
EMU = os.environ.get('PCFXEMU', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS', os.path.expanduser('~/.pcfxemu/pcfx.rom'))
VERBOSE = '-v' in sys.argv
tmp = tempfile.mkdtemp()
atexit.register(shutil.rmtree, tmp, True)      # RAM dumps and saves: /tmp is a small tmpfs here
cmd = os.path.join(tmp, 'p.cmd')
# One held press per page (90 fields, so a page busy computing still sees it), then I three times: passes A, B, C.
# The old script pressed RUN 9 times and counted on the emulator dropping some of them.
SEQ = [('START', 400), ('START', 2600), ('START', 600), ('START', 2600), ('START', 300), ('START', 300),
       ('A', 2600), ('A', 1300), ('A', 1300)]
f, c = 1900, []
for b, w in SEQ:
    c.append('%d %s\n%d NONE\n' % (f, b, f + 90)); f += 90 + w
FRAMES = f
open(cmd, 'w').write(''.join(c))
ram = os.path.join(tmp, 'r.ram')
subprocess.run([EMU, '--pcfx', '--bios-dir', BIOS, '--frames', str(FRAMES), '--save-dir', tmp, '--commands', cmd, '--dump', 'ram', ram,
                os.path.join(HWT, 'fe_hwtest.cue')], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
r = open(ram, 'rb').read()
MAGIC = {'g_kf': 0x4B465A31, 'g_hwt': 0x31545748, 'g_hwl': 0x314C5748}
def sym(n):                             # no map was kept with the filmed disc: each block is the word-aligned one with its magic
    mp = os.path.join(HWT, 'hwtest.map')
    if os.path.exists(mp): return int(re.search(r'^\s+0x([0-9a-f]+)\s+' + n + r'\s*$', open(mp).read(), re.M).group(1), 16)
    m = struct.pack('<I', MAGIC[n])
    a = next((i for i in range(0x8000, len(r) - 4, 4) if r[i:i + 4] == m), -1)
    if a < 0: sys.exit('%s not found (magic %08x)' % (n, MAGIC[n]))
    return a
G = sym('g_kf')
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
check('RR nop 256', A[2][0][2], 3370, .03, LOOP)       # reads with no fetch: the emulator is ~5 % SLOW here (KRAM read seek)
# RR against n fetch slots steps (0,1) (2,3) (4,5) (6,7) on the console, not the smooth n*n/4 clk of a random arrival: the
# loop locks to the 32-clk slot cycle, so where it steps follows the loop's exact period.  OPEN: the emulator steps at n=5.
for k, hw in ((0, 3370), (1, 3390), (2, 3460), (3, 3460), (4, 3620), (5, 3610), (6, 4100), (7, 4110)):
    check('B RR n=%d 256' % k, B[1][k][2], hw, .03, LOOP)
for k, hw in ((5, 1370), (6, 1380), (7, 1390)):
    check('B WA n=%d 64K' % k, B[0][k][0], hw, .03, LOOP)
for i in range(0x10, 0x16): check('C reg %02x lo' % i, rl[i], 0x2222, 0); check('C reg %02x hi' % i, rh[i], 0x2222, 0)
check('C 0x0F hi', rh[0x0F], 0, 0); check('C 0x90', a10, 0x2222, 0); check('C 0x95', a15, 0x2222, 0)
# page 1 of this disc (the console's run 1 and run 3 read the same)
w = struct.unpack_from('<43I', r, sym('g_hwt'))
if w[0] != 0x31545748: sys.exit('page 1 did not finish (magic %08x)' % w[0])
for i in range(6): check('P1 T%d errs' % (i + 1), w[2 + i], 0, 0)
for i, hw in enumerate((1782, 1796, 2466, 10969, 2466, 839)):
    check('P1 T%d ns' % (i + 1), w[26 + i], hw, .03, LOOP if i < 2 else None)
check('P1 T5 sel bad', w[14], 0, 0); check('P1 T6 rd bad', w[15], 0, 0)
check('P1 T7 lines', w[8], 1000000, .0002); check('P1 T8 ticks', w[9], 1430422, .0001); check('P1 lpf', w[34], 262, 0)
check('P1 T1 torn', w[10], 3797, .05)                   # OPEN: see the top
check('P1 T5 irqs', w[16], 1552, .05)                   # OPEN: the stream under the map's fetch with the timer IRQ, loop-timing bound
# page 5: L1..L4 ns per pair, then 262- and 263-line mode: highest raster, torn pairs, junk pairs, ticks of the 60-field wait
l = struct.unpack_from('<15I', r, sym('g_hwl'))
if l[0] != 0x314C5748: sys.exit('page 5 did not run (magic %08x)' % l[0])
for i, hw in enumerate((265, 342, 294, 294)): check('P5 L%d ns' % (i + 1), l[1 + i], hw, .03, LOOP)
for m, nm in enumerate(('262', '263')):
    check('P5 top ' + nm, l[5 + m], (261, 262)[m], 0)
    check('P5 torn ' + nm, l[7 + m], 0, 0)              # OPEN: see the top
    check('P5 junk ' + nm, l[9 + m], 0, 0)
    check('P5 w261 ' + nm, l[11 + m], (1430540, 1436000)[m], .0001)
    check('P5 wtop ' + nm, l[13 + m], (1430542, 1436002)[m], .0001)
print('%d rows: %d ok, %d known gaps, %d FAIL' % (n[0], n[0] - len(fail) - len(gaps), len(gaps), len(fail)))
sys.exit(1 if fail else 0)
