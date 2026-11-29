# DIAG12 hardware fit (2026-11-13)

Console photos: StarSoldier3D `hwtests/16.png`..`19.png` (RAINBOW player DIAG12 disc, button VI, pages K16-K19).
Lab source: `/mnt/file/RAINBOW_PLAYER/native/pcfv_lab_hw13.inc`. Regression: `tests/run_hw13_lab_test.sh`
(`HW13_DISCS=DIR` reuses built discs, `HW13_PAGES="16 17"` runs a subset, `-v` prints every row).

Result: 95 of 99 rows within 5 % of the console; 4 known gaps up to 7.7 % (listed in the test).
Before: 27 of 99.

## Model changes (all constants, no env knobs)
| what | console | before | now |
|---|---|---|---|
| I-cache miss | fills the whole 8-byte line: 6.2 clk/line (1st word only) vs 5.7 (both words) | 7 clk per WORD | `V810_REFILL` 6 per line + page change |
| branch to 4n+2 | +1 only if the target instruction is 32-bit (nop at 8n+2: 4.3 = no penalty) | +1 for any 4n+2 target | deferred check at the next fetch |
| cache-off fetch | 'add; bne' loop 8.13 clk (6 base); (ld.w; nop) 6.3 | free (6.0, 4.7) | `V810_UNC_WORD` 1 per new code word, `V810_UNC_BRANCH` 1 per taken branch |
| DRAM page | 2 KB, change 3 clk (2.6-3.55 in the photos) | 4 clk | `RAM_PAGE_PEN` 3; code and data share one open page |
| DRAM stores | posted, 2 clk on the bus (+3 with a page change), a store moves the open page, a 2nd store waits for the 1st, a load waits for it + 2 clk | free, moved the page | `RAM_WRITE_CLK` 2, `RAM_TURN_CLK` 2; instruction fetch does NOT wait for a posted store (DIAG11 tank row H) |
| IRQ, cache on | warm 153 clk, cold 433 | 101 / 373 | `V810_IRQ_ENTRY_CACHED` 52 (FITTED: K19 cannot split acceptance, ROM vector, KING register I/O) |
| IRQ, cache off | 195 | 159 | 180-182 without the constant (-7 %) |
| KRAM write latch | 8 clk (378 ns dense, any increment, vblank, unread bank) | 12 clk (567 ns) | `KING_KRAM_LATCH_RECOVERY` 4 after the grant dot |
| OUT.H / ST.H CPU side | same as a RAM st.h (K18 KN = RM from 8 ALU up) | +2 clk I/O | +0 for KRAM data-port writes |
| stage-1 program, every slot busy | 1606 ns dense; 'write + k ALU' 1699/1961/2992/4937/7158 | hblank only: 2547; 2722..12672 | hblank + one CPU grant every `KING_CPU_GRANT_DOTS` (64) dots (FITTED) |

## SETTLED (2026-11-29): KRAM write cost
The FE_game KRAM lab (`docs/FE_LAB_HW_FIT.md`) read 566 ns dense in the vertical blank on a console, as DIAG7/9/11 did:
the model is back to a 12-clk latch, K18's KRAM rows are no longer checked, and the 64-dot grant is replaced by the lab's
fetch window.  The original note follows.

### (was) OPEN CONFLICT: KRAM write cost
K18 (DIAG12) reads exactly 1.5x faster than every older console photo of the same operation:
DIAG7 K1 dense OUT.H 567.4 ns, DIAG7 K2 blanking 566.7, DIAG9 K11/K12 ST.H 567.2, DIAG11 tank row J
("KingClear only, microprogram off", 30720 dense OUT.H) 17.45 ms = 568 ns/write. Same kernels, same 5 MHz dot clock,
same entry path. CPU-only rows of K18 (RAM st.h + ALU) match the emulator to 3 %, so the stopwatch is right.
The user chose DIAG12 (2026-11-13) before the DIAG11 row J agreement with DIAG7/9 was found.
Consequence: `tests/run_king_width_lab_test.sh` (DIAG9) and the KRAM-bound rows of `tests/run_tank_speed_lab_test.sh`
(DIAG11 A/D/I/J clear, 17-31 % fast) now fail. To settle it: on the DIAG12 disc, photograph IV:KING K1 + K2 and
V:TANK in the same session as VI (K18). If they read ~378 / ~11.6 ms, the old photos are superseded; if ~567, K18's
state differs and the 12-clk latch is the game's reality (`KING_KRAM_LATCH_RECOVERY` 8, drop the 64-dot grant).

## Other DIAG11 tank residuals
Cache-on raster rows are 5-11 % fast (G raster 8.83 vs 9.90 ms, L 9.94 vs 10.81): the old fit's 7 clk per word refill
covered a cost K16 does not show. Not the page cost (4: -7.4 %), not a 9-clk refill (-6.9 %), not the branch rule, not
fill-to-end-of-line, not refills waiting for posted stores. Cache-off rows: C raster +13.5 %, H xform/raster +6 %.

## Removed (old-model opt-outs)
`PCFXEMU_V810_UNC1/UNC2/REFILL`, `PCFXEMU_RAM_PAGE_PEN/SPLIT/WRITE_PEN/WRITE_SETS`, `-DV810_NO_FLAG_STALL`,
`PCFXEMU_KRAM_BG_TAIL`, `PCFXEMU_KRAM_DRAIN_GRANTS`, `PCFXEMU_KRAM_MAPPED_OLD/FAST`, `PCFXEMU_KING_BATCG_LATENCY`.
Fast RAINBOW backend: build option only (`make FAST_VIDEO=YES`); `--fast-video`, the SDL3 config key and menu toggle
are gone. Kept: CD legacy switches (`PCFXEMU_CD_LEGACY`, `CD_SEEK_OLD`, `KING_SCSIIRQ_CLEAR_ON_MODE`), errata opt-ins.

## What the BIOS source says (BIOS v1.01 reconstruction, ~/CD/BIOS_Source, 2026-11-13)
- IRQ path: `vec_int_13` (FFFFFED0, asm/dbg/vector.s) is one `jr` into the RAM slot IRQVEC_TOP+4*2 = 0x7FC8; a raw
  handler (K19, the game) runs no BIOS code. So the fitted 52 clk is not BIOS software. (Handlers installed through the
  BIOS go via `irq_king_entry`, asm/sys/intking.s: ~20 st.w + 20 ld.w + ldsr/stsr around a C call: far dearer.)
- Boot leaves the I-cache ON (asm/boot/start.s: CHCW clear, then ICE), matching K16 "I$ on entry: ON".
- KING reg 0x61 KRAM_MODE (bit 0 = 4 Mbit DRAM) is written only by the debugger cold start; the RAINBOW player sets 1
  in setup_video (already in the DIAG4/5 sources), so a mode difference between DIAG7/9/11 and DIAG12 is unlikely.
  pcfxemu uses the mode for page addressing only, not timing.
- System-board registers 0x0D00 (refresh mask) and 0x0D40 (I/O wait states, include/sysboard.h) exist; the BIOS never
  writes them and pcfxemu does not model them. Untested candidates for the cache-on IRQ constant (the K19 handler makes
  7 KING/VCE I/O accesses: ~7 clk extra each would give the 52) and for the KRAM 1.5x. Next lab: print 0x0D00/0x0D40,
  and time K19 with an I/O-free handler and K18 dense OUT.H after writing other 0x0D40 values.
