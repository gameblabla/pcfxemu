#!/usr/bin/env python3
"""DIAG12 hardware labs K16..K19 (RAINBOW player button VI / PCFV_LAB_ONLY=29..32), pinned to a real console's photos
(2026-11-13, StarSoldier3D/hwtests/16..19.png).  Builds one lab-only disc per page, runs it in pcfx-headless, reads the
result structs g_hx16..g_hx19 from RAM and compares every row with the console.  Every expectation is a HARDWARE number.
  K16 ICACHE  cache line fill, refill cost, DRAM page change on refill, +1 clk bit-1 branch target rule
  K17 DRAM    load/store page changes, posted writes, uncached fetch sharing the open page
  K18 KRAM    OUT.H / ST.H latch under the game's stage-1 microprogram, bank B, increment, ALU spacing
  K19 IRQ     KING raster IRQ cost, cache warm / cold / off
Usage: tests/run_hw13_lab_test.sh  (HW13_DISCS=DIR reuses discs built earlier; -v prints every row)"""
import os, struct, subprocess, sys, tempfile

PLAYER = os.environ.get('RAINBOW_PLAYER_DIR', '/mnt/file/RAINBOW_PLAYER')
TOOLKIT = os.environ.get('PCFX_TOOLKIT_ROOT', '/home/anonymous/Documents/DEV/pcfx_toolchain')
EMU = os.environ.get('PCFXEMU', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS', os.path.expanduser('~/.pcfxemu/pcfx.rom'))
STREAM = os.environ.get('RAINBOW_STREAM', os.path.join(PLAYER, 'stream/PCFX_8sector_stereo_form2.pcfv'))
TRACK1 = os.environ.get('RAINBOW_TRACK1', os.path.expanduser('~/Downloads/RAINBOW_FORM2_DIAG6/PCFX_RAINBOW_FORM2_DIAG6_Track01.bin'))
FRAMES = int(os.environ.get('HW13_FRAMES', '1500'))
VERBOSE = '-v' in sys.argv
PAGES = os.environ.get('HW13_PAGES', '16 17 18 19').split()   # subset while fitting

# ---- console values, as photographed (clk for K16/K17/K19, ns for K18) ----
HW16 = {'pass': [(74.0, 106.0), (74.0, 106.0), (187.0, 210.0)] + [(192.2, 217.1)] * 5,
        'ld': [(76.4, 189.0), (76.4, 201.2)],
        'br': [3.4, 4.3, 5.3, 4.3]}
HW17 = {'ld': [5.0, 5.0, 5.1, 5.0, 11.1, 11.1, 11.1, 11.1], 'uc': [6.3, 12.0], 'st': [4.8, 10.1],
        'sl': [8.0, 14.0, 11.1, 5.0], 'ss': [[4.8, 6.9, 11.0, 19.9, 36.0], [10.1, 10.4, 11.0, 19.9, 36.0]]}
HW18 = {'game': [[1606, 377, 1606, 377], [1606, 377, 1606, 377]], 'bslot': [[378] * 5, [378] * 5],
        'inc': [[378] * 5, [1606] * 5],
        'alu': [[275, 504, 881, 1699, 3213], [376, 510, 873, 1699, 3219], [1699, 1961, 2992, 4937, 7158]]}
HW19 = {'n': [213, 27, 122, 14, 79, 9], 't0': [40004, 40002, 20533, 20533, 13547, 13545],
        'clk': [153.0, 155.0, 432.7, 436.0, 194.6, 195.0]}
K19_NAMES = ['warm S2', 'warm S16', 'cold S2', 'cold S16', 'I$off S2', 'I$off S16']
TOL = 0.05          # relative
ABS = 0.35          # clk: photographed to 0.1, small rows
# Rows the model is known to miss, reported but not failed, up to this relative error:
#  KN +4: 5.75 clk of CPU work per 8-clk write; the console averages 8.07 clk/unit, the emulator 8.5 (the loop's
#         add/bne every 8 units makes one unit 11 clk here; the console seems to overlap it).
#  KG +16: the fitted 'one CPU grant per 64 dots of a busy line' is 7.5 % slow at this one spacing (others within 2.2 %).
#  K19 I$off: the cache-off handler is 180-182 clk here vs 195 (instruction fetch does not wait for posted stores, which
#         DIAG11 tank row H needs; with the wait it was 205).
GAPS = {'K18 KN +4 ALU': .07, 'K18 KG +16 ALU': .09, 'K19 I$off S2 clk/IRQ': .09, 'K19 I$off S16 clk/IRQ': .09}


def build(page, outdir):
    out = os.path.join(outdir, 'k%d' % (page - 13))
    elf = out + '.elf'
    if not (os.path.exists(out + '.cue') and os.path.exists(elf)):
        subprocess.run([sys.executable, os.path.join(PLAYER, 'native/build_audio_first.py'), '--form2', '--rainbow-lab',
                        '--stream', STREAM, '--warning', TRACK1, '--toolkit', TOOLKIT, '--define', 'PCFV_LAB_ONLY=%d' % page,
                        '--output', out], cwd=os.path.join(PLAYER, 'native'), check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(['cp', os.path.join(PLAYER, 'native/game.elf'), elf], check=True)
    syms = {}
    for line in subprocess.run([os.path.join(TOOLKIT, 'toolchain/v810-gcc/bin/v810-nm'), elf],
                               capture_output=True, text=True).stdout.splitlines():
        p = line.split()
        if len(p) == 3: syms[p[2]] = int(p[0], 16)
    ram = out + '.ram'
    subprocess.run([EMU, '--bios-dir', BIOS, '--frames', str(FRAMES), '--dump', 'ram', ram, out + '.cue'], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return open(ram, 'rb').read(), syms


fail, gaps, rows = [], [], []


def check(name, got, hw, unit):
    err = (got - hw) / hw if hw else 0.0
    ok = abs(err) <= TOL or (unit == 'clk' and abs(got - hw) <= ABS)
    gap = GAPS.get(name)
    tag = 'ok  ' if ok else ('GAP ' if gap is not None and abs(err) <= gap else 'FAIL')
    if tag == 'FAIL': fail.append(name)
    elif tag == 'GAP ': gaps.append(name)
    rows.append(tag)
    if VERBOSE or tag != 'ok  ':
        print('%s %-22s emu %8.1f  HW %8.1f %s  %+5.1f%%' % (tag, name, got, hw, unit, 100 * err))


outdir = os.environ.get('HW13_DISCS') or tempfile.mkdtemp()
os.makedirs(outdir, exist_ok=True)

if '16' in PAGES:
  d, s = build(29, outdir)
  u = struct.unpack_from('<25I', d, s['_g_hx16'])
  for i, nm in enumerate(['ctl', 'ctlF', '1K', '2K', '3K', '4K', '8K', '16K']):
      for t in range(2):
          check('K16 %s %s' % (nm, 'EB'[t]), u[i * 2 + t] / 10, HW16['pass'][i][t], 'clk')
  for f in range(2):
      for x in range(2):
          check('K16 ld %s %s' % (('same', 'far')[f], ('ctl', '1K')[x]), u[16 + f * 2 + x] / 10, HW16['ld'][f][x], 'clk')
  for i, nm in enumerate(['jr 4n', 'jr 4n+2', '2nop+jr 8n', 'nop+jr 8n+2']):
      check('K16 br %s' % nm, u[20 + i] / 10, HW16['br'][i], 'clk')

if '17' in PAGES:
  d, s = build(30, outdir)
  u = struct.unpack_from('<26I', d, s['_g_hx17'])
  for i, nm in enumerate(['0', '256', '512', '1K', '2K', '4K', '8K', '16K']):
      check('K17 ld pair %s' % nm, u[i] / 10, HW17['ld'][i], 'clk')
  check('K17 I$off code pg', u[8] / 10, HW17['uc'][0], 'clk')
  check('K17 I$off far pg', u[9] / 10, HW17['uc'][1], 'clk')
  check('K17 st pair 1pg', u[10] / 10, HW17['st'][0], 'clk')
  check('K17 st pair 2pg', u[11] / 10, HW17['st'][1], 'clk')
  for i, nm in enumerate(['stX ldX', 'stX ldY', 'ldX ldY', 'ldX ldX']):
      check('K17 %s' % nm, u[12 + i] / 10, HW17['sl'][i], 'clk')
  for p in range(2):
      for i, k in enumerate([0, 2, 4, 8, 16]):
          check('K17 st;%dnop %s' % (k, ('1pg', '8K')[p]), u[16 + p * 5 + i] / 10, HW17['ss'][p][i], 'clk')

if '18' in PAGES:
  d, s = build(31, outdir)
  u = struct.unpack_from('<43I', d, s['_g_hx18'])
  for w in range(2):
      for c, nm in enumerate(['A act', 'A vbl', 'B act', 'B vbl']):
          check('K18 game %s %s' % (('OUT.H', 'ST.H')[w], nm), u[w * 4 + c] / 10, HW18['game'][w][c], 'ns')
  for w in range(2):
      for i, n in enumerate([0, 1, 2, 4, 8]):
          check('K18 bankB %s %d slot' % (('OUT.H', 'ST.H')[w], n), u[8 + w * 5 + i] / 10, HW18['bslot'][w][i], 'ns')
  for g in range(2):
      for i, n in enumerate([1, 2, 128, 256, 512]):
          check('K18 inc %d %s' % (n, ('nofetch', 'game')[g]), u[18 + g * 5 + i] / 10, HW18['inc'][g][i], 'ns')
  for r in range(3):
      for i, k in enumerate([4, 8, 16, 32, 64]):
          check('K18 %s +%d ALU' % (('RM', 'KN', 'KG')[r], k), u[28 + r * 5 + i] / 10, HW18['alu'][r][i], 'ns')

if '19' in PAGES:
  d, s = build(32, outdir)
  u = struct.unpack_from('<25I', d, s['_g_hx19'])
  t0, t1, n = u[0:6], u[6:12], u[12:18]
  for i in range(6):
      clk = (t1[i] - t0[i]) * 15.0 / n[i] if n[i] else 0.0
      check('K19 %s clk/IRQ' % K19_NAMES[i], clk, HW19['clk'][i], 'clk')
      if VERBOSE: print('     %-22s IRQs emu %d HW %d, ticks emu %d HW %d' % (K19_NAMES[i], n[i], HW19['n'][i], t0[i], HW19['t0'][i]))

print('%d rows: %d ok, %d known gaps, %d fail' % (len(rows), rows.count('ok  '), len(gaps), len(fail)))
print('FAIL hw13_lab_test %s' % fail if fail else 'PASS hw13_lab_test')
sys.exit(1 if fail else 0)
