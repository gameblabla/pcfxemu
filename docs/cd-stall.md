# Testing drive retries

Set `PCFX_CD_STALL` to a comma-separated list of up to 32 `LBA:FIELDS`
pairs (decimal; FIELDS at most 3600). The first time a PC-FX READ reaches
a listed sector, the drive holds DATA IN with REQ low for that many
fields (1/59.94 s each) before it delivers the sector. Nothing is lost:
the data arrives intact, only late. Repeat an LBA with another entry to
stall successive reads of it. Power resets the list and save states track
which entries have fired. Use the same list when restoring a state.

This stands for what a console's drive does with a marginal sector, which
pcfxemu otherwise never does: it retries in place for a while. On burned
discs this costs 70 to 156 fields now and then (cd-drive-model.md); a
pressed disc does it more rarely. A player that gives up on a transfer
sooner than the drive takes turns each such retry into a failed read, a
re-seek and sometimes a bus reset. The stall is a synthetic stimulus:
the timing of real retries and which sectors suffer them depend on the
disc and the pickup. Leave the variable unset for normal emulation.

For the December 17 Time Gal build (movie track INDEX 01 at LBA 1087),
LBA 3933 falls in the opening's chunk 30, around 20 s in. Run from the
repository root with a fresh save directory and no input:

```sh
PCFX_CD_STALL=3933:156 ./pcfx-headless --pcfx --bios-dir pit/bios \
  --save-dir /tmp/stall-test --frames 4200 --screenshot /tmp/stall.png game.cue
```

The build before the fix shows one failed read and a picture held 182
fields; the fixed one holds it 138 fields with no failed read. Four stalls
in a row (`3933:156,3940:120,3950:120,3960:150`) held the old player's
picture for good.
