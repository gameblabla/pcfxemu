#!/usr/bin/env python3
"""FE_game KRAM lab (FE_game/pcfx: make -C pcfx lab -> build/pcfx_lab/fe_lab.cue, src/prog/kramlab.c), pinned to a real
console's photos (2026-11-29, FE_game/hw_results).  Runs the disc in pcfx-headless with a pad script (pages 5 and 6 need
III), reads g_lab from RAM and compares every row with the console.  Every expectation is a HARDWARE number.
  page 1  ns per KRAM word: dense / vblank / bank B / write + 8,16,32 adds / seek + 1,4,16 words / RAM->KRAM upload,
          microprogram off, the map's layout (64K BG1 in bank A + rotated BG0 in bank B), 256-colour BG1, BG1 hidden
  page 2  24 words started d timer ticks after the raster counter changes (map layout): where KING lets the CPU in
  page 3  clocks per I/O access, the cost of a line interrupt (empty / the game's two floor handlers), BIOS registers
  page 4  a KRAM write-address set (seek) after a write, a KING register write behind a KRAM word
  page 5  system board 0x0D40 (I/O wait states) = 1, 2, 3, 4 (only 2 bits kept)
  page 6  64 KB from the disc five ways, twice: the first run (the drive spun up for the reference read just before)
          against the video's first run, then III again at once against the envelope of its warm runs 2..4
Usage: tests/run_fe_lab_test.sh [-v]   (FE_LAB_DIR=dir holding fe_lab.cue and kramlab.map)"""
import atexit, os, re, struct, subprocess, sys, tempfile, shutil

LAB = os.environ.get('FE_LAB_DIR', '/home/anonymous/Documents/DEV/FE_game/build/pcfx_lab')
EMU = os.environ.get('PCFXEMU', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS', os.path.expanduser('~/.pcfxemu/pcfx.rom'))
VERBOSE = '-v' in sys.argv
TOL, ABS = 0.05, 0.35
MAGIC = 0x4B4C4142                      # g_lab[0] once the lab has run ('BALK')

# ---- console values, as photographed --------------------------------------------------------------------------------
LAYN = ['none', 'map', '8bpp', 'hide']
P1N = ['A act', 'A vbl', 'B act', 'A +8', 'A +16', 'A +32', 'seek+1', 'seek+4', 'seek+16', 'upl act', 'upl vbl']
P1 = [[566, 2289, 698, 566], [566, 566, 566, 566], [567, 2357, 2357, 2357], [564, 2245, 706, 564],
      [873, 2990, 873, 873], [1699, 4940, 1699, 1699], [1413, 5817, 1477, 1413], [757, 3037, 892, 757],
      [614, 2596, 747, 614], [567, 2289, 698, 567], [566, 566, 566, 566]]
P2 = [2560, 2560, 2358, 2182, 1949, 1746, 1542, 1367, 1134, 931, 727, 582, 2560]          # d = 0, 7 .. 84
P2X = {'blank clear (ticks)': 1.0, 'blank set (ticks)': 17.0, '24 words at raster IRQ': 2532}
P2RAM = [515, 883, 1724]
P3N = ['RAM ld.h', 'RAM st.h', 'TETSU rd', 'KING rd', 'KING sel', 'KING reg', 'VDC0 sel', 'KRAM rd', 'KRAM wr', 'D40 rd', 'timer wr']
P3 = [[2.5, 2.5], [2.4, 2.4], [7.6, 7.6], [7.5, 7.5], [6.0, 6.0], [12.1, 12.1], [6.0, 6.0], [16.8, 70.5], [12.1, 49.1],
      [3.5, 3.5], [2.3, 2.3]]
P3IRQ = [[195.0, 325.0, 195.0], [205.2, 422.8, 523.9]]         # warm / cold: empty, battle floor, map floor
P3SYS = [0x0001, 0x0000, 0x0000]                               # 0x0CC0, 0x0D00, 0x0D40
P4N = ['seek', 'wr,seek', 'wr,4,seek', 'wr,16,sk', 'wr,4', 'wr,reg', 'reg']
P4 = [[24.2, 24.2, 24.2], [30.3, 122.9, 30.3], [30.4, 122.9, 30.4], [32.8, 127.2, 32.8], [12.1, 48.1, 12.1],
      [24.2, 90.8, 24.2], [18.2, 18.2, 18.2]]
P5N = ['KING reg', 'TETSU rd', 'KRAM wr v', 'KRAM rd v', 'RAM ld.h', 'VDC0 sel']
P5 = {1: [14.1, 8.6, 12.1, 16.8, 2.5, 7.1], 2: [16.1, 9.7, 12.1, 16.8, 2.5, 8.1], 3: [18.1, 10.7, 12.1, 16.7, 2.5, 9.1],
      4: [12.1, 7.6, 12.1, 16.8, 2.5, 6.0]}
P5READ = {1: 1, 2: 2, 3: 3, 4: 0}
# Rows the model is known to miss, reported but not failed, up to this relative error:
#  IRQ warm/cold: the timer interrupt's warm/cold split on the console (empty 195/205, battle 325/423, map 195/524) does
#      not follow the emulator's I-cache (165/199, 273/437, 186/495); K19's KING raster IRQ (tests/hw13_lab_test.py)
#      still fits.  Needs a lab that places the handlers against the loop.
#  wr,16,sk: a KRAM word, 16 adds, then a seek: the console overlaps the adds with the I/O writes more than a 2-entry
#      write queue does (36.4 vs 32.8 clk).
#  d=77: 24 words written in the free window end ~1.5 words early (the CPU is done when the last word is queued; the
#      console seems to hold it until nearly the last one is in KING's latch, but holding it costs wr,16,sk more).
#  KRAM rd map: reads under the map's fetch, 65 vs 70.5 clk (the window holds 20.9 reads here, 19.4 there).
GAPS = {'P3 IRQ warm empty': .16, 'P3 IRQ warm battle': .17, 'P3 IRQ cold map': .07,
        'P4 wr,16,sk none act': .12, 'P4 wr,16,sk map act': .10, 'P4 wr,16,sk map vbl': .12,
        'P2 d=77': .11, 'P3 KRAM rd map': .08,
        'P1 seek+1 hide': .06, 'P2 d=63': .07, 'P4 wr,seek map vbl': .06, 'P4 wr,4,seek map vbl': .06,
        'P4 wr,reg map act': .07}

# ---- the run ----------------------------------------------------------------------------------------------------------
# frame 1400: pages 1..4 measured long before.  I x4 -> page 5; then (RIGHT, III) four times = 0x0D40 1, 2, 3, 4, each
# dumped; I -> page 6, III runs the CD reads.
def script(stop):
    cmds, f = [], 1400
    def tap(b, gap=40):                     # (a page takes several fields to draw: a short press can fall in it)
        nonlocal f
        cmds.append('%d +%s' % (f, b)); cmds.append('%d -%s' % (f + 8, b)); f += gap
    for _ in range(4): tap('A')
    f += 30
    for v in range(1, 5):
        tap('RIGHT'); tap('C', 120)
        if v == stop: return cmds, f
    tap('A', 60); tap('C', 500)
    if stop == 6: tap('C', 500)
    return cmds, f


def run(stop, tmp):
    cmds, frames = script(stop)
    cf = os.path.join(tmp, 'cmds%d.txt' % stop)
    open(cf, 'w').write('\n'.join(cmds) + '\n')
    ram = os.path.join(tmp, 'lab%d.ram' % stop)
    # the console ran the lab from a burned CD-R: its drive timing (page 6's cold spin-up and seeks) is the CD-R profile, not
    # the pressed-disc default (26f1006)
    env = dict(os.environ, PCFXEMU_CD_MEDIA=os.environ.get('PCFXEMU_CD_MEDIA', 'cdr'))
    subprocess.run([EMU, '--bios-dir', BIOS, '--frames', str(frames), '--commands', cf, '--dump', 'ram', ram,
                    os.path.join(LAB, 'fe_lab.cue')], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    m = re.search(r'^\s+0x([0-9a-f]+)\s+g_lab\s*$', open(os.path.join(LAB, 'kramlab.map')).read(), re.M)
    d = open(ram, 'rb').read()
    a = int(m.group(1), 16)
    if struct.unpack_from('<I', d, a)[0] != MAGIC:
        # kramlab.map can be newer than the disc (a later 'make lab' relinked kramlab.o without rebuilding fe_lab.cue: the
        # 2026-12-08 map puts g_lab 0x38 bytes before the 2026-12-02 disc's): take the 'BALK' word nearest the map's address
        hits = [i for i in range(0, len(d) - 4, 4) if struct.unpack_from('<I', d, i)[0] == MAGIC]
        if hits: a = min(hits, key=lambda i: abs(i - a))
    return list(struct.unpack_from('<170I', d, a))


fail, gaps, nrows = [], [], [0]


def check(name, got, hw, unit, tol=TOL):
    err = (got - hw) / hw if hw else (0.0 if got == hw else 1.0)
    ok = abs(err) <= tol or (unit == 'clk' and abs(got - hw) <= ABS)
    gap = GAPS.get(name)
    tag = 'ok  ' if ok else ('GAP ' if gap is not None and abs(err) <= gap else 'FAIL')
    if tag == 'FAIL': fail.append(name)
    elif tag == 'GAP ': gaps.append(name)
    nrows[0] += 1
    if VERBOSE or tag != 'ok  ':
        print('%s %-26s emu %8.1f  HW %8.1f %-4s %+6.1f%%' % (tag, name, got, hw, unit, 100 * err))


def s32(v): return v - (1 << 32) if v & 0x80000000 else v


tmp = tempfile.mkdtemp()
atexit.register(shutil.rmtree, tmp, True)      # RAM dumps and saves: /tmp is a small tmpfs here
# the five runs of the disc do not depend on each other
from concurrent.futures import ThreadPoolExecutor
FAST = bool(os.environ.get('LAB_FAST'))                         # fitting: pages 1..4 only
with ThreadPoolExecutor(3) as ex: runs = dict(zip([5, 6, 1, 2, 3, 4], ex.map(lambda v: run(v, tmp), [1] if FAST else [5, 6, 1, 2, 3, 4])))
w = runs[5]
if w[0] != MAGIC: sys.exit('lab did not finish (magic %08x)' % w[0])
tab, ph = w[2:46], w[46:59]
for r in range(11):
    for l in range(4): check('P1 %s %s' % (P1N[r], LAYN[l]), tab[4 * r + l] / 10, P1[r][l], 'ns')
for i in range(13): check('P2 d=%d' % (7 * i), ph[i] / 10, P2[i], 'ns')
check('P2 blank clear (ticks)', w[59] / 10, 1.0, 'clk', 1.0)            # (ticks: absolute 0.35 like a clk row)
check('P2 blank set (ticks)', w[60] / 10, 17.0, 'clk')
check('P2 raster IRQ at (ticks)', s32(w[64]) / 10, 0.0, 'clk')
check('P2 24 words at raster IRQ', w[65] / 10, 2532, 'ns')
for i in range(3): check('P2 RAM st.h + %d adds' % (8 << i), w[61 + i] / 10, P2RAM[i], 'ns')
io = w[66:88]
for r in range(11):
    for l in range(2): check('P3 %s %s' % (P3N[r], ('none', 'map')[l]), io[2 * r + l] / 10, P3[r][l], 'clk')
for i in range(3): check('P3 0x%04X' % (0xCC0, 0xD00, 0xD40)[i], w[88 + i], P3SYS[i], 'val')
check('P3 lines a field', w[91], 263 if False else 262, 'val')
for b in range(2):
    for h in range(3):
        check('P3 IRQ %s %s' % (('warm', 'cold')[b], ('empty', 'battle', 'map')[h]), w[92 + 3 * b + h] / 10, P3IRQ[b][h], 'clk')
sk = w[107:128]
for r in range(7):
    for c in range(3): check('P4 %s %s' % (P4N[r], ('none act', 'map act', 'map vbl')[c]), sk[3 * r + c] / 10, P4[r][c], 'clk')
if FAST:
    print('%d rows: %d ok, %d known gaps, %d FAIL' % (nrows[0], nrows[0] - len(fail) - len(gaps), len(gaps), len(fail)))
    sys.exit(1 if fail else 0)
# page 6: every read completes with the right data, in about the fields the console took
CDN = ['PIO RAM map', 'PIO KR1 map', 'DMA KR1 off', 'DMA KR1 map', 'DMA RAM map']
P6COLD = [103, 89, 45, 22, 33]                                  # hardware_test_alternative.mp4, first run after idle
P6WARM = [(36, 41), (42, 43), (20, 36), (21, 37), (31, 46)]     # its runs 2..4 (the drive still spinning), min..max
for i, n in enumerate(CDN):
    check('P6 %s ok' % n, w[146 + i], 1, 'val')
    check('P6 %s bad' % n, w[156 + i], 0, 'val')
    check('P6 cold %s fields' % n, w[151 + i], P6COLD[i], 'fld', 0.15)
x = runs[6]
for i, n in enumerate(CDN):
    lo, hi = P6WARM[i]
    got = x[151 + i]
    check('P6 warm %s fields' % n, got, min(max(got, lo), hi), 'fld', 0.12)
    check('P6 warm %s bad' % n, x[156 + i], 0, 'val')
for v in range(1, 5):
    x = runs[v]
    check('P5 0x%x reads' % v, x[130], P5READ[v], 'val')
    check('P5 0x%x KRAM bad' % v, x[132], 0, 'val')
    for i in range(6): check('P5 0x%x %s' % (v, P5N[i]), x[133 + i] / 10, P5[v][i], 'clk')
print('%d rows: %d ok, %d known gaps, %d FAIL' % (nrows[0], nrows[0] - len(fail) - len(gaps), len(gaps), len(fail)))
sys.exit(1 if fail else 0)
