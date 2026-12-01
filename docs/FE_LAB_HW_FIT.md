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

## FE_game hardware test disc (2026-11-30)
Console photos: `FE_game/tests_rs/` (page 1 of `make -C pcfx hwtest`, `src/prog/hwtest.c`; two power-ons, identical but
for T8 by one tick).  Regression: `tests/run_fe_hwt_test.sh` (`FE_HWT_DIR` = the folder with `fe_hwtest.cue`, `-v`).
No check found a wrong word on the console (T1..T6 errors 0, KING select readback 0, VDC random reads 0), so these
are timing fits only.

| what | console | before | now |
|---|---|---|---|
| T3/T5: a KRAM word every ~14 clk of loop work under the map's fetch | 2466 ns | 2340: the "spaced write" grant (`KING_SPACED_WRITE_CLK` 14) let it in | spacing 18 clk: this loop gets no grant, like a dense one (2438); the lab's 'write + 16 / 32 adds' still get theirs |
| T6: VDC 0 VRAM data writes (VWR) during the display, BG on | 839 ns per word (18.0 clk) | 792: a plain 6-clk posted write | `VDC_VRAM_WRITE_CLK` 18: the write's bus cycle while the VDC fetches for the picture (`VDC_VRAMWriteSlotted`: VDW phase, not burst mode); 838. Selects and writes in the blank stay 6 |
| T1: raster read twice back to back, pairs that see the line change | 4298 of 400000 | 1227 | FITTED, mechanism unknown: a TETSU read within 12 clk of the previous one sees the next line 16 clk early (`FXVCE_ReadStatus16`); 4354. Pairs never show another value, on the console or here. A lag on the first read instead fitted T1 too but moved the lab's page 2 (it finds the line change with such pairs) |

Known gaps (in the test): T1 / T2 ns (ALU loops around TETSU reads run 3 % / 6.5 % fast; a 1-clk load-use interlock on
RAM loads fitted T2 and the lab, but made DIAG11 tank rows C and H, already slower than the console, fail), T5's
interrupt count (1174 vs 1200: the timer interrupt is cheap, P3 IRQ).  The emulator is ~1.5 % fast on almost every lab
row, too; T4 (KRAM seek + read under the fetch) is 1 % slow.

## FE_game hardware test disc, page 7 (KING fuzz, console photos 2026-12-01)

- A microprogram slot holds the KRAM bank its BG's data is in (CG address, BAT address for a BAT code), not the bank of
  its microprogram half: BG2-CG slots (BG2 in bank B) leave bank A writes at the NOP cost and hold bank B; BG0/BG1/BG3,
  BAT and ROTATE slots hold bank A only.  Fixes WA cg2 (3.85 -> 1.2 us), WB under bank-A codes (2.49 -> 0.54 us) and
  W32 (4.78 -> 1.09 us).
- KING registers 0x10..0x15 (and the 0x90.. aliases) all read the BG mode register in both halves; 0x0F's high half
  reads 0.  This also explains the page's "mode effect" on reads: the test restores 0x15 from a read, so in an even BG
  mode (16, 64K, 64K BAT) it turns the microprogram off for RR/RS/W32/VB.
- tests/run_fe_hwt_page7_test.sh pins passes A-C (81 rows, 0 FAIL).  Known gap: loops with no fetch in the way (NOP,
  the blank, microprogram off) are 5-10 % fast, the same CPU loop-speed gap as page 1's T1/T2 and page 5's L1-L4.
