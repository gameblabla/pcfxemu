# A CD drive that stops answering

The drive keeps BSY and raises REQ no more. Only a bus reset (RST held for its hold time) ends it; a program that never
resets the bus waits for ever, or fails at every later command.

`PCFX_CD_HANG` says when:

* unset, or `starting`: **the default.** GET DIR INFO (DEh) sent while the drive starts up after a reset (about 1 s; the first command is
  still answered with UNIT ATTENTION) is never answered. A program that waits with TEST UNIT READY first is not concerned.
* `OP:N`: the N-th command OP (hex) since power-on or the loading of a state is never answered (`28:7`: the seventh READ(10); the BIOS's own
  count). `@LBA`: a read stops at that sector (decimal). Each happens once. Entries are separated by commas; a list without `starting`
  has only what it names.
* `off`: never. DEh is then answered with NOT READY.

`PCFX_CD_SUBQ_HANG=data|command|status` (off by default): the first DDh (READ SUB Q) after CD-DA has played to its end never finishes. The bus
stays half way through DATA IN, in COMMAND, or in STATUS.

Test: `tests/run_cd_hang_test.sh`. `PCFXEMU_CD_TRACE=1` prints the commands.

## Why the default is what it is

Night Slave (PC-98 port) loaded for ever on a console on 2026-12-27; its next disc (commit 51fe703) worked at once. Of what the two discs
send, this differs at boot: the first reset the bus and asked for the TOC with DEh until it was answered, the second does not reset. The
official games below reset the bus too, but send TEST UNIT READY until the drive is ready. With the default the first disc hangs here at boot,
and the second runs.

**This is inferred, not measured.** 51fe703 changed other things as well. The console's bus was not seen, nor at which command it stopped. The
commented firmware answers DEh with NOT READY here. And Night Slave's discs since 2026-12-21 did the same and are said to have
worked, so on a console it can only happen now and then; here it happens every time, so that it is found.

`PCFX_CD_SUBQ_HANG` is for pcfxengine with a disc of Dracula X: on a console the picture stays black after the title, and the sound that Run
started stops 4.73 s later. With `data` or `status` it does so here (4.70 s).

## Official games (2026-12-27)

None hangs with the default. `tests/run_official_games_test.sh` passes (14 checks, 10 games). Angelique Special, AnimeFreak 2, 3, 4 and 6, Blue
Breaker, Boundary Gate, Chip-chan Kick!, Return to Zork, Zeroigar, Makendou, Miraculum, Queen of Queens, Team Innocent and N-nyuu sent the
same drive commands as without it, 4000 to 5000 fields from power-on.
With a READ(10) hung by `28:N`, six of them sent no further command up to field 5000: they do not get over a hang either.
