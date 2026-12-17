# Testing XA Form 2 read failures

Set `PCFX_XA_DROPOUT` to a comma-separated list of up to 32 decimal
disc LBAs. At each listed LBA, the first PC-FX READ through the
2324-byte XA Form 2 window delivers zeros in place of the user bytes.
The drive still completes the command normally. The next read delivers
the image data. Repeat an LBA to fail successive reads. Power resets the
list and save states track which entries have fired. Use the same list
when restoring a state.

This is an opt-in test of a player's response to an unchecked payload.
SCSICMD.TXT section 3 and the DIAG5 measurements in scsicd.c describe
the XA read windows. A clean BIN cannot tell us which physical reads
failed or what bytes the pickup returned. Zero fill is a synthetic fault.
The source file, headers, subchannel, seek timing and other read windows
remain unchanged. Leave the variable unset for normal emulation.

For the December 17 Time Gal build with movie track INDEX 01 at LBA 1036,
the opening's chunk 36 starts 3332 sectors into the movie track.
Sectors 27 and 32 of that chunk intersect the logo around field 1420.
Run from the repository root with a fresh save directory and no input.

```sh
PCFX_XA_DROPOUT=4395,4400 ./pcfx-headless --pcfx --bios-dir pit/bios \
  --save-dir /tmp/xa-test --frames 2896 --screenshot /tmp/drop.png game.cue
```

Compare with the same command without the variable. The old player
shows a broken horizontal band. For a relinked build, add 3359 and 3364
to the new movie track LBA if the movie layout is unchanged. Boot time
can change too. Compare at the same movie field.
