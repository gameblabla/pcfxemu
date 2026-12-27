# A CD drive that stops answering

The drive keeps BSY and raises REQ no more. Only a bus reset (RST held for its hold time) ends it; a program that never
resets the bus waits for ever, or fails at every later command.

* `PCFX_CD_SUBQ_HANG=data|command|status|off`: the first DDh (READ SUB Q) after CD-DA has played to its end never finishes. The bus
  stays half way through DATA IN, in COMMAND, or in STATUS. **On by default (`data`)**; `off` gives the old drive. It happens each time a
  song has run out and the position is asked for; a DDh while music plays, or after a DAh, D8h or reset, is answered.
* `PCFX_CD_HANG=OP:N,@LBA,...`: the N-th command OP (hex) since power-on or the loading of a state is never answered; a read stops
  at sector LBA (decimal). `28:7` is the seventh READ(10) (the BIOS's own reads count). Each entry happens once. Off unless given.

`PCFXEMU_CD_TRACE=1` prints the commands and `READ SUB Q after the audio's end`. Test: `tests/run_cd_hang_test.sh`.

## Why

* pcfxengine on a console, with a disc of Dracula X (2026-12-27): the picture stays black after the title, and the sound that Run started
  stops 4.73 s later. With `data` or `status` the same program does this here (4.70 s). With `command` it comes back after ten seconds.
* Night Slave on a console (2026-12-27) loaded for ever. Its disc of that evening does so here with
  `PCFX_CD_HANG=de:5`, `dd:2`, `28:2` or a read that stops half way; the one that resets the bus (its commit 51fe703) goes on.
  It does **not** hang with the default alone: it did not ask for the position after a song's end in what was run.

## Official games (2026-12-27)

* `tests/run_official_games_test.sh` passes with the default (14 checks, 10 games).
* Angelique Special, AnimeFreak 2, 3, 4 and 6, Blue Breaker, Boundary Gate, Chip-chan Kick!, Return to Zork and Zeroigar, 4000 fields
  from power-on: the same drive commands and the same last picture as with `off`.
* **None sent a DDh after its music had run out**, nor did Makendou, Miraculum, Queen of Queens, Team Innocent and N-nyuu in 5000 fields.
  So the default does not disturb them that far; whether a real drive would hang there, they do not show. Angelique and Team Innocent
  do send DDh; Boundary Gate asks with 42h; Chip-chan's song repeats (D9h mode 4).
* With a READ(10) hung by `PCFX_CD_HANG`, Angelique, Blue Breaker, Boundary Gate, Chip-chan, Return to Zork and Zeroigar sent
  no further command up to field 5000.

## What is not known

Neither console recording shows the bus, so the phase and the reason of a hang are not measured. The commented
firmware (0EA7) waits for a fresh Q frame before it replies to DDh, and that wait looks bounded. A logic
analyzer on the bus, or a program that shows REG.602 when it gives up, would tell.
