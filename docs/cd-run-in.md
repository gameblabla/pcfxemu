# A data track the drive cannot find: the end of its pregap

`PCFX_CD_RUN_IN=off` turns this off. Test: `tests/run_cd_drive_mode_test.sh`.

A READ or READ HEADER for the first sectors of a data track behind an audio track looks at the 4 sectors before the one asked for, as far as they lie in the
pregap. If one cannot be read, has a bad EDC, or is unscrambled, the drive retries and then reports a medium error (3/16h). The BIOS shows
its "no disc" side, as on the console; nothing hangs.

*Unscrambled*: the payload reads as the scrambler's own sequence (`00 28 00 1e 80 08 60 06` ...), with a correct EDC. On the disc itself it is all 00.
A PC drive reads such a sector without an error.

## Where it comes from

cdrecord's `pad_track()` in raw mode (`-raw96r`, which the PC Engine / PC-FX Disc Burner uses for pregaps) cleared its buffer once, but `encsectors()`
scrambles in place, so every second transfer of 26 sectors was scrambled twice. Fixed in the burner on 2026-12-28.

| disc | pregap | its last transfer | on a console |
|---|---|---|---|
| RAINBOW, 2026-10-31 | 225 sectors | 17 good sectors | the BIOS starts it (one burn, after cleaning) |
| Rusty, 2026-12-27 | 150 sectors | 20 unscrambled sectors, LBA 557..576 | the BIOS sees no disc |

Both have unreadable sectors at the *start* of the pregap, so those are not what matters. Rusty's data track is identical to its image.

## What is not known

**The rule is inferred, not measured.** The console's drive was not seen refusing a sector, 4 is a guess (at most 17 fits), and Night Slave, with the
same layout, is said to work; its disc was not examined. Earlier discs of Rusty worked too. On a console this may happen now and then; here it
happens every time, so that it is found.

## A disc in the computer's drive

`pcfx-headless cdrom:/dev/sr0` (Linux) runs a real disc. An image does not show this fault: its pregap is right, the burner writes its own.
