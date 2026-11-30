#!/usr/bin/env python3
"""FE_game hardware test disc (FE_game/pcfx: make -C pcfx hwtest -> build/pcfx_hwtest/fe_hwtest.cue, src/prog/hwtest.c),
pinned to a real console's photos (2026-11-30, FE_game/tests_rs: two runs, which differ only in T8 by one tick).
Runs the disc in pcfx-headless, reads g_hwt from RAM and compares page 1 with the console.  Every expectation is a
HARDWARE number.  The CD-DA / ADPCM page (page 2) is not checked.
Usage: tests/run_fe_hwt_test.sh [-v]   (FE_HWT_DIR = the folder with fe_hwtest.cue and hwtest.map)"""
import os, re, struct, subprocess, sys, tempfile

HWT = os.environ.get('FE_HWT_DIR', '/home/anonymous/Documents/DEV/FE_game/build/pcfx_hwtest')
EMU = os.environ.get('PCFXEMU', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS', os.path.expanduser('~/.pcfxemu/pcfx.rom'))
VERBOSE = '-v' in sys.argv

# console, page 1: errors (all 0), ns per operation of each check's loop, and the extra numbers
HW_NS = [1737, 1750, 2466, 10956, 2466, 839]
HW_TORN, HW_TICKS, HW_LINES, HW_LPF, HW_IRQS = 4298, 1430420, 1000000, 262, 1200
# Rows the model is known to miss, reported but not failed, up to this relative error:
#  T1, T2: TETSU reads in a loop with ALU work between them run 3-7 % faster than on the console (dense reads: 2.6 %);
#      a 1-clk RAM load-use interlock fits T2 but makes the DIAG11 tank's transform rows slower than the console.
#  T5 irqs: line-timer interrupts taken during the T5 stream (the handler's cost: the timer IRQ is ~15 % cheap, P3 IRQ).
GAPS = {'T1 ns': .05, 'T2 ns': .08, 'T5 irqs': .04}

tmp = tempfile.mkdtemp()
ram = os.path.join(tmp, 'hwt.ram')
subprocess.run([EMU, '--pcfx', '--bios-dir', BIOS, '--frames', '1500', '--save-dir', tmp, '--dump', 'ram', ram,
                os.path.join(HWT, 'fe_hwtest.cue')], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
a = int(re.search(r'^\s+0x([0-9a-f]+)\s+g_hwt\s*$', open(os.path.join(HWT, 'hwtest.map')).read(), re.M).group(1), 16)
w = struct.unpack_from('<43I', open(ram, 'rb').read(), a)
if w[0] != 0x31545748: sys.exit('hwtest did not finish (magic %08x)' % w[0])
val, aux, ns, lpf = w[2:10], w[10:18], w[26:34], w[34]

fail, gaps, n = [], [], [0]
def check(name, got, hw, tol):
    err = (got - hw) / hw if hw else (0.0 if got == hw else 1.0)
    ok = abs(err) <= tol
    gap = GAPS.get(name)
    tag = 'ok  ' if ok else ('GAP ' if gap is not None and abs(err) <= gap else 'FAIL')
    if tag == 'FAIL': fail.append(name)
    elif tag == 'GAP ': gaps.append(name)
    n[0] += 1
    if VERBOSE or tag != 'ok  ': print('%s %-10s emu %9d  HW %9d  %+6.2f%%' % (tag, name, got, hw, 100 * err))

for i in range(6):
    check('T%d errs' % (i + 1), val[i], 0, 0)
    check('T%d ns' % (i + 1), ns[i], HW_NS[i], .03)
check('T5 sel bad', aux[4], 0, 0)
check('T6 rd bad', aux[5], 0, 0)
check('T1 torn', aux[0], HW_TORN, .05)
check('T5 irqs', aux[6], HW_IRQS, .01)
check('T7 lines', val[6], HW_LINES, .0002)
check('T8 ticks', val[7], HW_TICKS, .0001)
check('lpf', lpf, HW_LPF, 0)
print('%d rows: %d ok, %d known gaps, %d FAIL' % (n[0], n[0] - len(fail) - len(gaps), len(gaps), len(fail)))
sys.exit(1 if fail else 0)
