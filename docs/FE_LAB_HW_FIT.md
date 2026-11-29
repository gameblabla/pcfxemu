# FE_game KRAM lab hardware fit (2026-11-29)

Console photos: `FE_game/hw_results/` (pages 1-6 of `make -C pcfx lab` in FE_game, `src/prog/kramlab.c`) and the video
`hardware_test_alternative.mp4` (page 5 values 4..F, four more page-6 runs).  Regression: `tests/run_fe_lab_test.sh`
(`FE_LAB_DIR` = the folder with `fe_lab.cue` and `kramlab.map`, `-v` prints every row).  It drives pages 5 and 6 with
a pad script.

Result: 162 of 174 rows within tolerance (5 %; page 6 15 % cold, 12 % around the warm envelope), 11 known gaps (listed in the test).
Before: 43 of 159.  The older console suites still pass: DIAG12 (K16, K17, K19, K18's RAM rows), DIAG9 width (27
failures before, 1 documented gap now), DIAG11 tank (21 failures before, the 9 known cache/raster residuals now).

## What the console said, and the model now
| what | console | before | now |
|---|---|---|---|
| KRAM write latch | 566 ns = 12 clk dense with no fetch, in the vertical blank, any bank | 8 clk (DIAG12 K18) | `KING_KRAM_LATCH_RECOVERY` 8 after the grant dot. **Settles the DIAG12 conflict**: K18 (378 ns) was the outlier; DIAG7/9/11 and this lab read 566 |
| I/O writes (KING, TETSU, VDC) | 6.0 clk each back to back; select + data 12.1; write-address set (select, out.w, select) 24.2 | 2 clk, no bus | a 6-clk bus cycle, posted into a 2-entry write queue (`KING_IOBusWrite`); the CPU waits only for room |
| I/O reads | 7.5-7.6 | 4 + loop | wait for queued writes, then 4 clk (`KING_IOBusRead`) |
| system board 0x0D40 | bits 0-1 kept (4 reads 0, F reads 3); each step +1 clk per I/O cycle (KING reg 12.1/14.1/16.1/18.1); KRAM rows unchanged | not modelled, read 0 | `SysWaitStates`, added to every video-chip bus cycle; the BIOS leaves 0, already the fastest |
| 0x0CC0 | reads 0001 | 0 | 0001 |
| KING's BG fetch | with every slot of a bank busy (64K BG, or 8 ROTATE) a dense write gets through only in a window: 2289 ns per word; 24 words from d ticks after the counter changes all wait for one window | the 1024-clk active picture + a 60-clk tail, plus a grant every 64 dots for anyone | the fetch runs `KING_FETCH_CLK` (1032) clk starting `KING_FETCH_LEAD` (73, fitted to page 2) before the picture; outside it, free |
| writes between ALU work | 'write + 16 / 32 adds' 2990 / 4940 ns (more than the window allows) | (the 64-dot grant for everyone) | a write issued `KING_SPACED_WRITE_CLK` after the previous KRAM write with no I/O between gets a grant every `KING_CPU_GRANT_DOTS` (160) dots. FITTED, mechanism unknown |
| a KING register behind a KRAM word | 'wr,reg' 90.8 clk under the map's fetch, 24.2 without | not held | a data-port access other than KRAM data is held until the latch drains (C6272_1 says so for register 0x0D; the console holds 0x38 too) |
| raster counter | the active picture starts 255 clk after it changes; KING's raster IRQ at the change | 293 clk; TETSU reads returned a counter stale by up to a KING chunk (the IRQ looked 2.5 ticks early) | `KING_COUNTER_DELAY` 38: the counter and raster IRQ change 38 clk into the horizontal blank; a TETSU read syncs KING first |

The lab's `raster()` reads 0x300 twice and compares, as the TETSU erratum requires; the torn read itself is not modelled.

## CD (page 6), EXPERIMENTAL
Rotation phase, READ latency, spin-up, REQ delay and read-ahead: see `docs/cd-drive-model.md`, "Timing".  The test pins
the cold run to the video's first run (+-15 %) and a warm run to the envelope of its runs 2..4.

## Known gaps
In `tests/fe_lab_test.py` (GAPS): the timer interrupt's warm/cold costs (console 195/205 empty, 325/423 battle floor,
195/524 map floor; the emulator's I-cache gives 165/199, 273/437, 186/495, while K19's raster IRQ still fits), 'a word,
16 adds, a seek' (36.4 vs 32.8 clk: the console overlaps more than a 2-entry queue), KRAM reads under the map's fetch
(65 vs 70.5 clk), page 2's d = 77 (the burst ends ~1.5 words early).
