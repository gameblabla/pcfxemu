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

## The retry count, and sectors that never read

The drive rereads a failing sector at most as often as its retry count
allows (vendor MODE SELECT, PF = 0, byte 9; 15 after power-on or a bus
reset; SCSICMD 4). The measured ~4.5 s before DATA FIELD UNCORRECT at 15
(the first try and 15 rereads) gives 16.875 fields a reread. A stall
longer than the count allows (`fields > retry x 16.875`) now ends at
`(retry + 1) x 16.875` fields with CHECK CONDITION, MEDIUM ERROR,
unrecovered read error (11h), the sector in the sense information; at the
default count that is any stall over 253 fields. The Mode 2 sector read
through an error-correcting window gives up after the same time.

`PCFX_CD_BAD=lba,...` (up to 32 decimal LBAs) lists sectors no reread
gets, as on a defective burned disc: every READ that reaches one fails
that way. [assume] Every kind of reread costs the same and obeys the
count; the console has not been timed at counts other than 15.
