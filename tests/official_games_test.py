#!/usr/bin/env python3
"""Official PC-FX / PC-FXGA game regression suite.

Verifies real commercial discs boot past the BIOS and stay clear of known regressions:
  * Makeruna! Makendou Z     -- cold boot + START through title into new game; checks post-reset
                                SCSI recovery (no END OF VOLUME reset loop) and non-black dialogue scene.
  * Team Innocent            -- cold boot to FILE SELECT; plus optional slot1 (RAINBOW Control bit 0
                                blanking) and slot0 (single-frame dark monitor flash on A press).
  * Battle Heat              -- cold boot into anime intro; checks 0 16px RAINBOW strip glitches,
                                0 RAINBOW decoder underflows, and clean ADPCM audio (KING reg 0x61
                                32-bit write KRAM_Mode preservation).
  * Return to Zork           -- slot1 savestate in the opening FMV; checks 0 RAINBOW strips going
                                black (blocks whose codes end inside the inner dummy must decode).
  * Angelique Special        -- slot2 savestate in the throne room; checks the mid-picture palette
                                load over HuC6270 pixels draws no palette-write dots (console shows none).
  * AnimeFreak FX Vol. 6     -- cold boot into intro FMV + title screen; checks post-reset SCSI
                                recovery (no END OF VOLUME loop) and live intro FMV playback.
  * Miraculum                -- cold boot to title screen.
  * AJW Queen of Queens      -- cold boot + START to mode select menu.
  * N-nyuu (PC-FXGA)         -- cold boot (--pcfxga --auto-run) to title screen.
  * Same Game FX (PC-FXGA)   -- cold boot (--pcfxga) to 3D title screen.

Missing disc images or savestates are skipped cleanly so the script is safe on hosts without
the full retail library.

Usage: tests/run_official_games_test.sh [filter...]
Env:   PCFXEMU, PCFX_BIOS_DIR, PCFX_GAMES_DIR, PCFX_STATES_DIR
"""
import math
import os
import struct
import subprocess
import sys
import tempfile
import wave
import zlib

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
EMU = os.environ.get('PCFXEMU', os.path.join(ROOT, 'pcfx-headless'))
BIOS = os.environ.get('PCFX_BIOS_DIR', os.path.expanduser('~/.pcfxemu'))
GAMES = os.environ.get('PCFX_GAMES_DIR', '/home/anonymous/Documents/DEV/pc/Games')
STATES = os.environ.get('PCFX_STATES_DIR', os.path.expanduser('~/.pcfxemu/states'))


def read_png_rgba(path):
    """Decode an 8-bit RGBA non-interlaced PNG produced by pcfx-headless --screenshot."""
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', 'not a PNG: %s' % path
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
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    return w, h, rows


def png_stats(path):
    w, h, rows = read_png_rgba(path)
    total = w * h
    dark = white = 0
    colors = set()
    for row in rows:
        for x in range(0, w * 4, 4):
            r, g, b = row[x], row[x + 1], row[x + 2]
            s = r + g + b
            if s < 48:
                dark += 1
            elif s > 700:
                white += 1
            colors.add((r, g, b))
    return dark / total, white / total, len(colors)


def y4m_frame_lumas(path, y_fraction=1.0):
    lumas = []
    with open(path, 'rb') as fp:
        hdr = fp.readline().decode('ascii')
        w = int([t[1:] for t in hdr.split() if t.startswith('W')][0])
        h = int([t[1:] for t in hdr.split() if t.startswith('H')][0])
        fsz = w * h
        crop_len = int(h * y_fraction) * w
        while fp.readline():
            y = fp.read(fsz)
            fp.read(fsz * 2)
            if len(y) < fsz:
                break
            lumas.append(sum(y[:crop_len]) / crop_len)
    return lumas


def run_y4m(cmd, y4m, y_fraction=1.0, timeout=600, env=None):
    """Run cmd (which writes --y4m y4m) with y4m as a FIFO and return (returncode, per-frame lumas).  A full capture is
    ~1.5 MB a frame (600 frames: ~0.9 GB): written to a tmpfs /tmp it ran out of room and the emulator failed with
    'failed to write Y4M frame payload' (rc=1), so the frames are measured as they come and never stored."""
    os.mkfifo(y4m)
    try:
        with open(y4m + '.err', 'w') as err:
            proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=err, env=env)
            try:
                lumas = y4m_frame_lumas(y4m, y_fraction)
                rc = proc.wait(timeout=timeout)
            except BaseException:
                proc.kill(); proc.wait()
                raise
    finally:
        os.remove(y4m)
    return rc, lumas


def write_periodic_cmds(path, button, start, stop, step, hold=12):
    with open(path, 'w') as fp:
        for f in range(start, stop, step):
            fp.write('%d %s\n%d NONE\n' % (f, button, f + hold))


def find_state(filename):
    for base in (STATES, os.path.join(ROOT, 'savessaves')):
        p = os.path.join(base, filename)
        if os.path.exists(p):
            return p
    return None


def find_disc(*candidates):
    for p in candidates:
        if os.path.exists(p):
            return p
    return None


def main():
    if not os.path.exists(EMU):
        sys.exit('missing emulator binary: %s' % EMU)

    filters = [a.lower() for a in sys.argv[1:]]
    ran = skipped = 0
    failures = []

    def want(tag):
        return not filters or any(f in tag.lower() for f in filters)

    def check(name, detail, ok):
        print('%s  %-34s %s' % ('ok  ' if ok else 'FAIL', name, detail))
        if not ok:
            failures.append(name)

    with tempfile.TemporaryDirectory() as tmp:
        start_cmd = os.path.join(tmp, 'start.cmd')
        write_periodic_cmds(start_cmd, 'START', 300, 4800, 300, hold=12)

        # 1. Makeruna! Makendou Z: SCSI reset recovery + starting a new game
        if want('makendou'):
            disc = os.path.join(GAMES, 'Makeruna! Makendou Z (Japan).chd')
            if not os.path.exists(disc):
                print('SKIP  makendou (missing %s)' % disc)
                skipped += 1
            else:
                ran += 1
                png = os.path.join(tmp, 'makendou.png')
                env = os.environ.copy()
                env['PCFXEMU_CD_TRACE'] = '1'
                proc = subprocess.run(
                    [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'makendou'),
                     '--pcfx', '--commands', start_cmd, '--frames', '4500', '--screenshot', png, disc],
                    env=env, capture_output=True, text=True, timeout=600)
                eov_count = proc.stderr.count('END OF VOLUME')
                dark, white, uniq = png_stats(png)
                ok = (proc.returncode == 0 and eov_count == 0 and
                      dark < 0.50 and white < 0.30 and uniq >= 25)
                check('makendou new game (f4500)',
                      'rc=%d eov=%d dark=%.3f white=%.3f uniq=%d' % (proc.returncode, eov_count, dark, white, uniq),
                      ok)

        # 2. Team Innocent: cold boot + slot1 RAINBOW blanking + slot0 A-press flash
        ti_disc = os.path.join(GAMES, 'teaminnocent.chd')
        if want('teaminnocent'):
            if not os.path.exists(ti_disc):
                print('SKIP  teaminnocent (missing %s)' % ti_disc)
                skipped += 1
            else:
                ran += 1
                png = os.path.join(tmp, 'ti_boot.png')
                proc = subprocess.run(
                    [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'ti_boot'),
                     '--pcfx', '--commands', start_cmd, '--frames', '2400', '--screenshot', png, ti_disc],
                    capture_output=True, text=True, timeout=600)
                dark, white, uniq = png_stats(png)
                ok = (proc.returncode == 0 and dark < 0.50 and white < 0.30 and uniq >= 200)
                check('teaminnocent boot (f2400)',
                      'rc=%d dark=%.3f white=%.3f uniq=%d' % (proc.returncode, dark, white, uniq),
                      ok)

                s1 = find_state('teaminnocent_slot1.mcr')
                if s1:
                    ran += 1
                    y4m = os.path.join(tmp, 'ti_s1.y4m')
                    rc, lumas = run_y4m(
                        [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'ti_s1'),
                         '--pcfx', '--state-in', s1, '--frames', '600', '--y4m', y4m, ti_disc], y4m)
                    peak = max(lumas[120:]) if len(lumas) > 120 else 0.0
                    ok = (rc == 0 and peak > 18.0)
                    check('teaminnocent slot1 RAINBOW',
                          'rc=%d peak_luma=%.1f (want >18.0)' % (rc, peak),
                          ok)
                else:
                    print('SKIP  teaminnocent_slot1 (missing state)')
                    skipped += 1

                s0 = find_state('teaminnocent_slot0.mcr')
                if s0:
                    ran += 1
                    a_cmd = os.path.join(tmp, 'ti_a.cmd')
                    write_periodic_cmds(a_cmd, 'A', 30, 300, 60, hold=6)
                    y4m = os.path.join(tmp, 'ti_s0.y4m')
                    rc, lumas = run_y4m(
                        [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'ti_s0'),
                         '--pcfx', '--state-in', s0, '--commands', a_cmd,
                         '--frames', '320', '--y4m', y4m, ti_disc], y4m, y_fraction=0.70)
                    low = min(lumas) if lumas else 0.0
                    ok = (rc == 0 and low >= 25.0)
                    check('teaminnocent slot0 no flash',
                          'rc=%d min_top_luma=%.1f (want >=25.0)' % (rc, low),
                          ok)
                else:
                    print('SKIP  teaminnocent_slot0 (missing state)')
                    skipped += 1

        # 3. Battle Heat: anime intro FMV + ADPCM audio (KING reg 0x61 32-bit write regression)
        if want('battleheat'):
            disc = find_disc(
                os.path.join(GAMES, 'BattleHeat', 'Battle Heat (Japan).cue'),
                os.path.join(GAMES, 'Battle Heat (Japan).cue'),
                os.path.join(ROOT, 'BattleHeat', 'Battle Heat (Japan).cue'),
            )
            if not disc:
                print('SKIP  battleheat (missing Battle Heat (Japan).cue)')
                skipped += 1
            else:
                ran += 1
                fifo = os.path.join(tmp, 'battleheat.y4m')
                wav = os.path.join(tmp, 'battleheat.wav')
                os.mkfifo(fifo)
                env = os.environ.copy()
                env['PCFX_RAINBOW_STATS'] = '1'
                proc = subprocess.Popen(
                    [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'battleheat'),
                     '--pcfx', '--frames', '2600', '--y4m', fifo, '--wav', wav, disc],
                    env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                strip_glitches = 0
                frames_seen = 0
                with open(fifo, 'rb') as fp:
                    hdr = fp.readline().decode('ascii')
                    w = int([t[1:] for t in hdr.split() if t.startswith('W')][0])
                    h = int([t[1:] for t in hdr.split() if t.startswith('H')][0])
                    fsz = w * h
                    while fp.readline():
                        y = fp.read(fsz)
                        fp.read(fsz * 2)
                        if len(y) < fsz:
                            break
                        if frames_seen >= 1550:
                            max_spike = 0.0
                            for row in range(58, 187, 16):
                                rm2 = y[(row - 2) * w:(row - 2) * w + 256]
                                rm1 = y[(row - 1) * w:(row - 1) * w + 256]
                                r0 = y[row * w:row * w + 256]
                                rp1 = y[(row + 1) * w:(row + 1) * w + 256]
                                d_seam = sum(abs(a - b) for a, b in zip(rm1, r0)) / 256.0
                                d_prev = sum(abs(a - b) for a, b in zip(rm2, rm1)) / 256.0
                                d_next = sum(abs(a - b) for a, b in zip(r0, rp1)) / 256.0
                                sp = d_seam - max(d_prev, d_next)
                                if sp > max_spike:
                                    max_spike = sp
                            if max_spike > 20.0:
                                strip_glitches += 1
                        frames_seen += 1
                err = proc.stderr.read().decode('utf-8', errors='replace')
                proc.wait(timeout=600)
                underflows = 0 if 'decoder-underflows=0 ' in err else 1
                sil_frames = loud_frames = 0
                with wave.open(wav, 'rb') as wf:
                    sr = wf.getframerate()
                    nch = wf.getnchannels()
                    spf = int(round(sr / 60.0))
                    wf.setpos(1650 * spf)
                    for _ in range(1650, 2600):
                        raw = wf.readframes(spf)
                        if len(raw) < spf * nch * 2:
                            break
                        s = struct.unpack('<%dh' % (len(raw) // 2), raw)
                        rms = math.sqrt(sum(v * v for v in s) / len(s))
                        if rms < 5.0:
                            sil_frames += 1
                        elif rms > 5500.0:
                            loud_frames += 1
                ok = (proc.returncode == 0 and frames_seen == 2600 and
                      strip_glitches == 0 and underflows == 0 and
                      sil_frames == 0 and loud_frames == 0)
                check('battleheat intro FMV+ADPCM',
                      'rc=%d glitches=%d underflow=%d sil=%d loud=%d' % (
                          proc.returncode, strip_glitches, underflows, sil_frames, loud_frames),
                      ok)

        # 3b. Return to Zork: opening FMV strips whose last Huffman codes end inside the
        #     block's two-byte inner dummy must decode, not go transparent (black bars).
        if want('zork'):
            disc = find_disc(
                os.path.join(GAMES, 'ReturnToZork', 'Return to Zork (Japan).cue'),
                os.path.join(GAMES, 'Return to Zork (Japan).cue'),
                '/mnt/nfs/PCFX/ReturnToZork/Return to Zork (Japan).cue',
            )
            state = find_state('Return_to_Zork__Japan__slot1.mcr')
            if not state and disc:
                p = os.path.join(os.path.dirname(disc), 'before', 'Return_to_Zork__Japan__slot1.mcr')
                state = p if os.path.exists(p) else None
            if not disc or not state:
                print('SKIP  zork (missing Return to Zork (Japan).cue or slot1 state)')
                skipped += 1
            else:
                ran += 1
                fifo = os.path.join(tmp, 'zork.y4m')
                os.mkfifo(fifo)
                proc = subprocess.Popen(
                    [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'zork'),
                     '--pcfx', '--state-in', state, '--frames', '700', '--y4m', fifo, disc],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                bars = frames_seen = 0
                prev_black = None
                with open(fifo, 'rb') as fp:
                    hdr = fp.readline().decode('ascii')
                    w = int([t[1:] for t in hdr.split() if t.startswith('W')][0])
                    h = int([t[1:] for t in hdr.split() if t.startswith('H')][0])
                    fsz = w * h
                    while fp.readline():
                        y = fp.read(fsz)
                        fp.read(fsz * 2)
                        if len(y) < fsz:
                            break
                        # The 256x240 picture: rows that are black across the whole width.
                        black = [sum(y[r * w:r * w + 256]) <= 17 * 256 for r in range(240)]
                        if prev_black is not None and sum(black) < 216:
                            new = sum(1 for r in range(240) if black[r] and not prev_black[r])
                            if new >= 6:
                                bars += 1
                        prev_black = black
                        frames_seen += 1
                proc.wait(timeout=600)
                check('zork opening FMV strips',
                      'rc=%d frames=%d black_bars=%d' % (proc.returncode, frames_seen, bars),
                      proc.returncode == 0 and frames_seen == 700 and bars == 0)

        # 3c. Angelique Special: the throne-room scene loads palette entries 0x108..0x10F mid-picture
        #     (line ~92) over HuC6270 pixels; the console shows no palette-write dots there, so the
        #     picture must match a run with PCFX_PALETTE_DOTS=0 frame for frame.  The writes land within a few clk of line 93's
        #     horizontal blank (no dot there either), so both kinds count as the scene's mid-picture writes ([PALDOT], [PALHBL]).
        if want('angelique'):
            disc = find_disc(
                os.path.join(GAMES, 'AngeliqueSpecial', 'Angelique Special (Japan).cue'),
                os.path.join(GAMES, 'Angelique Special (Japan).cue'),
                '/mnt/nfs/PCFX/AngeliqueSpecial/Angelique Special (Japan).cue',
            )
            state = find_state('Angelique_Special__Japan__slot2.mcr')
            if not state:
                p = os.path.join(ROOT, 'angelique_special_line_glitch_brief', 'Angelique_Special__Japan__slot2.mcr')
                state = p if os.path.exists(p) else None
            if not disc or not state:
                print('SKIP  angelique (missing Angelique Special (Japan).cue or slot2 state)')
                skipped += 1
            else:
                ran += 1
                runs = {}
                for tag, dots in (('on', None), ('off', '0')):
                    env = dict(os.environ, PCFX_PALETTE_DOTS_LOG='1')
                    env.pop('PCFX_PALETTE_DOTS', None)
                    if dots is not None:
                        env['PCFX_PALETTE_DOTS'] = dots
                    csv = os.path.join(tmp, 'angelique_%s.csv' % tag)
                    proc = subprocess.run(
                        [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'angelique'),
                         '--pcfx', '--state-in', state, '--frames', '60', '--frame-csv', csv, disc],
                        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env, timeout=600)
                    with open(csv) as fp:
                        hashes = [line.rsplit(',', 1)[-1] for line in fp.read().splitlines()[1:]]
                    err = proc.stderr.decode('latin-1')
                    runs[tag] = (proc.returncode, hashes, err.count('[PALDOT]') + err.count('[PALHBL]'))
                writes = runs['on'][2]
                same = runs['on'][1] == runs['off'][1] and len(runs['on'][1]) == 60
                check('angelique no VDC palette dots',
                      'rc=%d/%d mid-picture_writes=%d same_as_dots_off=%s' % (runs['on'][0], runs['off'][0], writes, same),
                      runs['on'][0] == 0 and runs['off'][0] == 0 and writes >= 8 and same)

        # 4. AnimeFreak FX Vol. 6: SCSI reset recovery + intro FMV playback + title screen
        if want('animefreak'):
            disc = find_disc(
                os.path.join(GAMES, 'ANIMEFREAK', 'AnimeFreak FX Vol. 6 (Japan) (Disc 1).cue'),
                os.path.join(GAMES, 'AnimeFreak FX Vol. 6 (Japan) (Disc 1).cue'),
                os.path.join(ROOT, 'ANIMEFREAK', 'AnimeFreak FX Vol. 6 (Japan) (Disc 1).cue'),
            )
            if not disc:
                print('SKIP  animefreak (missing AnimeFreak FX Vol. 6 (Japan) (Disc 1).cue)')
                skipped += 1
            else:
                ran += 1
                fifo = os.path.join(tmp, 'animefreak.y4m')
                png = os.path.join(tmp, 'animefreak.png')
                os.mkfifo(fifo)
                env = os.environ.copy()
                env['PCFXEMU_CD_TRACE'] = '1'
                proc = subprocess.Popen(
                    [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'animefreak'),
                     '--pcfx', '--frames', '3400', '--y4m', fifo, '--screenshot', png, disc],
                    env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                lumas = []
                with open(fifo, 'rb') as fp:
                    hdr = fp.readline().decode('ascii')
                    w = int([t[1:] for t in hdr.split() if t.startswith('W')][0])
                    h = int([t[1:] for t in hdr.split() if t.startswith('H')][0])
                    fsz = w * h
                    while fp.readline():
                        y = fp.read(fsz)
                        fp.read(fsz * 2)
                        if len(y) < fsz:
                            break
                        lumas.append(sum(y) / fsz)
                err = proc.stderr.read().decode('utf-8', errors='replace')
                proc.wait(timeout=600)
                eov_count = err.count('END OF VOLUME')
                intro = lumas[1200:2600]
                peak = max(intro) if intro else 0.0
                span = (peak - min(intro)) if intro else 0.0
                dark, white, uniq = png_stats(png)
                ok = (proc.returncode == 0 and eov_count == 0 and
                      peak > 35.0 and span > 15.0 and
                      dark < 0.85 and white < 0.30 and uniq >= 40)
                check('animefreak intro+title (f3400)',
                      'rc=%d eov=%d peak=%.1f span=%.1f dark=%.3f uniq=%d' % (
                          proc.returncode, eov_count, peak, span, dark, uniq),
                      ok)

        # 4b. AnimeFreak FX Vol. 2: Bank-B RAINBOW vs Bank-A BG0 ROTATE (title & menu)
        if want('animefreak2') or want('animefreak'):
            disc = find_disc(
                os.path.join(GAMES, 'ANIMEFREAKVOL2', 'AnimeFreak FX Vol. 2 (Japan).cue'),
                os.path.join(GAMES, 'AnimeFreak FX Vol. 2 (Japan).cue'),
                '/mnt/nfs/PCFX/ANIMEFREAKVOL2/AnimeFreak FX Vol. 2 (Japan).cue',
            )
            if not disc:
                print('SKIP  animefreak2 (missing AnimeFreak FX Vol. 2 (Japan).cue)')
                skipped += 1
            else:
                ran += 1
                af2_cmd = os.path.join(tmp, 'af2.cmd')
                with open(af2_cmd, 'w') as fp:
                    fp.write('1750 START\n1762 NONE\n2100 START\n2112 NONE\n')
                fifo = os.path.join(tmp, 'af2.y4m')
                os.mkfifo(fifo)
                env = os.environ.copy()
                env['PCFX_RAINBOW_STATS'] = '1'
                proc = subprocess.Popen(
                    [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, 'af2'),
                     '--pcfx', '--commands', af2_cmd, '--frames', '2350', '--y4m', fifo, disc],
                    env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                title_black = menu_black = -1
                frames_seen = 0
                with open(fifo, 'rb') as fp:
                    hdr = fp.readline().decode('ascii')
                    w = int([t[1:] for t in hdr.split() if t.startswith('W')][0])
                    h = int([t[1:] for t in hdr.split() if t.startswith('H')][0])
                    fsz = w * h
                    while fp.readline():
                        y = fp.read(fsz)
                        fp.read(fsz * 2)
                        if len(y) < fsz:
                            break
                        if frames_seen == 1950:
                            title_black = sum(1 for row in range(4, 236)
                                              if max(y[row * w:row * w + 256]) < 16)
                        elif frames_seen == 2320:
                            menu_black = sum(1 for row in range(4, 236)
                                             if max(y[row * w + 200:row * w + 252]) < 16)
                        frames_seen += 1
                err = proc.stderr.read().decode('utf-8', errors='replace')
                proc.wait(timeout=600)
                underflows = 0 if 'decoder-underflows=0 ' in err else 1
                ok = (proc.returncode == 0 and frames_seen == 2350 and
                      title_black == 0 and menu_black == 0 and underflows == 0)
                check('animefreak2 title+menu (f2350)',
                      'rc=%d title_blk=%d menu_blk=%d underflow=%d' % (
                          proc.returncode, title_black, menu_black, underflows),
                      ok)

        # 5-8. Other official PC-FX / PC-FXGA discs: boot past BIOS to title/menu
        boot_cases = [
            ('miraculum', 'Miraculum - The Last Revelation (Japan).cue',
             ['--pcfx'], 3400, 0.50, 0.30, 50),
            ('queenofqueens', 'AJW Queen of Queens (Disc A) [Paul Daniel English Patch v1.7].chd',
             ['--pcfx', '--commands', start_cmd], 2700, 0.60, 0.30, 20),
            ('nnyuu', 'N-nyuu_pcfxga.chd',
             ['--pcfxga', '--auto-run'], 2600, 0.50, 0.30, 20),
            ('samegame', os.path.join('Same Game FX', 'samegame.chd'),
             ['--pcfxga', '--commands', start_cmd], 1800, 0.60, 0.30, 500),
        ]
        for tag, relpath, extra, frames, max_dark, max_white, min_uniq in boot_cases:
            if not want(tag):
                continue
            disc = os.path.join(GAMES, relpath)
            if not os.path.exists(disc):
                print('SKIP  %s (missing %s)' % (tag, disc))
                skipped += 1
                continue
            ran += 1
            png = os.path.join(tmp, '%s.png' % tag)
            proc = subprocess.run(
                [EMU, '--bios-dir', BIOS, '--save-dir', os.path.join(tmp, tag),
                 '--frames', str(frames), '--screenshot', png] + extra + [disc],
                capture_output=True, text=True, timeout=600)
            dark, white, uniq = png_stats(png)
            ok = (proc.returncode == 0 and dark < max_dark and white < max_white and uniq >= min_uniq)
            check('%s boot (f%d)' % (tag, frames),
                  'rc=%d dark=%.3f white=%.3f uniq=%d' % (proc.returncode, dark, white, uniq),
                  ok)

    print('official_games_test: ran=%d skipped=%d failed=%d' % (ran, skipped, len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
