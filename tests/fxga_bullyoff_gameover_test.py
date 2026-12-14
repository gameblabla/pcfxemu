#!/usr/bin/env python3
"""PC-FXGA HuEXE regression: Bully Off must survive its game over and get back to the title.

The game is started by START.BAT, "fxdb ysound;ybullyoff;rg": the debugger loads SOUND.EX, then BULLYOFF.EX, then
runs.  SOUND.EX is data only, one segment (sound_dseg) at 30000h holding the PSG driver's song and effect tables.
The emulator loaded only BULLYOFF.EX, so 30000h stayed zero.  When the game started a tune after the first round
(the YOU LOST / GAME OVER jingle), the PSG driver followed a NULL table pointer into the BIOS ROM at F0000000h,
read A800h as a command, indexed past its 6-entry switch table and jumped to 026E0240h; the screen froze on YOU LOST.
The loader now reads START.BAT and loads every other HuEXE it names ("y<name>") before the program.

Play: START at the title, B (accelerate) held from 1200 to 2500 drives off the arena edge, A at 3000.
Checks:  RAM 30000h holds SOUND.EX's sound_dseg;
         frame 3600 differs from frame 3300 (YOU LOST moves on to GAME OVER; frozen before the fix);
         frame 5000 is the title again (mostly black), not the frozen arena.

Usage: tests/fxga_bullyoff_gameover_test.py   (env: PCFXEMU, PCFX_BIOS_DIR, BULLYOFF_ZIP)
"""
import os, struct, subprocess, sys, tempfile, zipfile
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fxga_bullyoff_test import EMU, BIOS, ZIP, read_png_rgba, dark_fraction

COMMANDS = '1000 START\n1010 NONE\n1200 B\n2500 NONE\n3000 A\n3010 NONE\n'


def sound_dseg(path):
    """The single segment of SOUND.EX: (load address, bytes)."""
    d = open(path, 'rb').read()
    assert d[:8] == b'HuEXE001'
    be = lambda o: struct.unpack_from('>I', d, o)[0]
    assert be(0x0C) == 1, 'SOUND.EX should have one segment'
    file_off, size, load = be(0x50), be(0x54), be(0x64)
    return load, d[file_off:file_off + size]


def main():
    for need in (EMU, ZIP):
        if not os.path.exists(need):
            print('SKIP: missing %s' % need)
            return 0
    failures = []

    def check(name, got, ok):
        print('%s  %s: %s' % ('ok  ' if ok else 'FAIL', name, got))
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory() as tmp:
        zipfile.ZipFile(ZIP).extractall(tmp)
        game = os.path.join(tmp, 'GAME')
        ex = os.path.join(game, 'BULLYOFF.EX')
        cmd = os.path.join(tmp, 'cmd.txt')
        open(cmd, 'w').write(COMMANDS)

        def run(frames):
            png = os.path.join(tmp, 'f%d.png' % frames)
            ram = os.path.join(tmp, 'ram%d.bin' % frames)
            subprocess.run([EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'save%d' % frames), '--pcfxga',
                            '--frames', str(frames), '--commands', cmd, '--screenshot', png, '--dump', 'ram', ram, ex],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=600)
            return png, ram

        with ThreadPoolExecutor(3) as pool:
            shots = dict(zip((3300, 3600, 5000), pool.map(run, (3300, 3600, 5000))))

        load, seg = sound_dseg(os.path.join(game, 'SOUND.EX'))
        ram = open(shots[3600][1], 'rb').read()
        check('RAM %05Xh holds SOUND.EX sound_dseg (%d bytes)' % (load, len(seg)),
              ram[load:load + len(seg)] == seg, ram[load:load + len(seg)] == seg)

        pixels = {f: read_png_rgba(shots[f][0])[2] for f in shots}
        moved = pixels[3300] != pixels[3600]
        check('frame 3600 differs from 3300 (not frozen on YOU LOST)', moved, moved)
        back = pixels[5000] != pixels[3600]
        check('frame 5000 differs from 3600', back, back)
        title = dark_fraction(shots[5000][0], 0.0, 1.0)
        check('frame 5000 is the title, mostly black', '%.2f' % title, title > 0.70)
    print('PASS' if not failures else 'FAILED: %s' % ', '.join(failures))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
