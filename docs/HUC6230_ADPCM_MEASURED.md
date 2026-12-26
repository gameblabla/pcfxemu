# HuC6230 ADPCM as a console plays it

Source: `2026-12-26 06-45-39.mkv`, a PC-FX playing the probe disc `adpcm_test.cue` (first pass after power on, 48 kHz capture), against an exact decoder
of the disc's data. The recorder's clock is 35.97 ppm off the console's; with that taken out a clip's start is known to .04 of a line.

## Order of the nibbles

Every voice clip played with interpolation sounded muffled and hoarse, the same clip without it mostly right. The cause is not the interpolation: those clips
had each 16-bit word's four nibbles rotated. Fraction of the energy an exact decode with that rotation explains: r > .998, any other: .89 to .95.

| Clip | rate | words begin at nibble |
|---|---|---|
| sync beeps 1, 3, 5 to 11 | 15.73 kHz | 2 |
| sync beeps 2, 4 | 15.73 kHz | 0 |
| voice, interpolation on (1, 3, 11) | 15.73 kHz | 2 |
| voice, interpolation off (2, 4) | 15.73 kHz | 0 |
| voice, both ways (5, 6) | 31.47 kHz | 3 |
| triad, both ways (7, 8) | 15.73 kHz | 2 |

Model (`soundbox.c`), which gives all of these from the disc's register writes alone:

- One nibble count for both channels, in 31.47 kHz ticks divided by R10's rate. It never stops: not in holds, not in a reset of one channel, not at a change of
  rate.
- KING's words come every 2 << rate lines, counted from the last transfer. A rate written before a -HSYNC on which a transfer is due lets that one still end the
  cycle.
- Only a reset of both channels (R10 = 30h) ends both; the first word after it begins the cycle and is nibble 0. (HuC6230 manual, 4.2 items 2 and 6. The first
  beep after power on, which would show it by itself, is in a gap of the capture; the later ones follow from it.)
- A change of rate (the disc goes to 31.47 kHz between clips) puts the two out of step. From then on every word is rotated until the next 30h.
- Order on a -HSYNC: R10 is taken, then the tick, then KING sends. A word is first heard half a line later.

A capture of a game that reset channel 0 alone before each voice (`2026-12-26 06-25-10.mkv`, 15.73 kHz) has all of its five voices at nibble 3, over 32 s.

## Interpolation

- With it the level goes half a delta on each of the two ticks and arrives at the whole delta: nothing is lost to rounding. (Adding `delta >> 1` twice loses the
  odd bit and drifts; the D/A converter's rounding error, found in the capture with coefficient 1.03 under the first rule, is found with .17 to .31 under the
  second.)
- Without it the level changes on the nibble's second tick, half a line later than the first half step with it.
- Measured at 15.73 kHz only. At 7.87 and 3.93 kHz the same is assumed.

## Output

- The D/A converter has the upper 10 of the level's 15 bits, cut, not rounded (coefficient .98 and 1.02 for a 10-bit error; 9 bits: .15 to .19, where a
  10-bit converter should give .25).
- Low-pass behind it, the same with and without interpolation and at both rates: 0 dB to 5 kHz, -.5 at 7, -1.0 at 8, -2.8 at 10, -6.3 at 12, -12.4 at 15 kHz.
  Two second-order sections, 11805 Hz Q .503 and 10460 Hz Q 1.186, within .15 dB rms to 17.5 kHz. Whether PSG and CD-DA pass it too is not measured; the
  emulator applies it to ADPCM alone.
- Low corner about 4 Hz (was 20 here). Console and recorder together: the console's own can only be lower.

## How near the emulator is

Its recording of the disc taken from the console's, gain alone fitted: residual in dB, clip by clip (before: without any of this; the lerp clips were -7).

| | voice, lerp on | lerp off | plain, on | plain, off | 31 kHz, on | off |
|---|---|---|---|---|---|---|
| before | -7.3 | -20.5 | -7.6 | -20.8 | -12.5 | -12.6 |
| nibble count alone | -17.9 | -20.3 | -18.1 | -20.8 | -12.5 | -12.6 |
| now | -31.4 | -33.3 | -30.9 | -31.4 | -32.2 | -33.8 |

`tests/soundbox_v6_capture_test.c` holds the table of nibbles.
