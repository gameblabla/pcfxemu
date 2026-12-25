# PC-FX Hardware Parity Investigation (MiSTer Core Cross-Reference)

Status as of 2026-12-25. This document captures what was fixed, what was verified across all 7 hardware suites plus the official game regression suite, what clues [PC-FX_MiSTer](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer) provides, and the prioritized plan to close the remaining failures for good.

## What was fixed in this session

- **Root cause:** In [v810_oploop.inc](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/mednafen/hw_cpu/v810/v810_oploop.inc), `IN_B` and `IN_H` execute `ADDCLOCK(3)` *before* calling the port read handler, whereas `OUT_B` and `OUT_H` execute `ADDCLOCK(1)`. In [core.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/shell/emu/core.c), `BUSHOLD_R` called `IO_WQWAIT` (`*timestamp < RAM_WrDone`), so a glue read (such as `in.h 0xFC0`) immediately after a RAM store (`st.h`) checked the posted DRAM write queue 2 clocks too late and completely missed the wait.
- **MiSTer evidence:** In [necv810_bus_engine.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/necv810_bus_engine.sv) and [ga_bus.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/upd65641/ga_bus.sv), every non-store cycle drains the posted write buffer at **T1** (`!wb0_q && !push_i`), and glue registers (`K_GLUE`: `0x000`, `0x700`, `0xC00`–`0xF00`) complete with zero extra wait states once `st.busy || wb_v || ref_hold` clears.
- **Fix:** Added `IO_WQWAIT_R` in [core.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/shell/emu/core.c) for non-HuC (`K_GLUE`) reads in `BUSHOLD_R`: check `(*timestamp) - 2 < RAM_WrDone` and wait until `RAM_WrDone + 2 + (IOWQ - 1)`. HuC I/O bus reads (`0x300`–`0x6FF` and `>= 0xA0000000`) keep `IO_WQWAIT` and `kswitch_r = 3` so `tets`/`ksta`/`vdc` stay at `29.4` (HW `29.5`/`29.5`/`29.4`) and `fe_lab` `P2 raster IRQ at` stays at `0.0`.
- **Effect:** `fe_hwt_p11` `tmr clk` moved from `20.3` to **`21.3` (exact HW match `21.3`)**, and `stw A /100` moved from `27` (FAIL) to **`72` (HW `82`, ok)**. Overall `fe_hwt_p11` count stayed `48 ok, 15 FAIL` because `tmr B /100` phase-locked to `100` vs `56`. Zero regressions across all other suites.

### Why earlier variants were rejected

1. Moving `ADDCLOCK(2)` after `IORead16` in `IN_H` with `PCFX_IODRAIN=1 PCFX_KSWITCH_R=2` gave `49/63` ok on `p11` (`tmr clk` `21.3`, `tets` `29.4`, `ksta` `29.5`, `vdc` `29.4`, `kwr` `24.4`, `tsel` `14.2`) and `hw13_lab` stayed at 4 fail, **but** `fe_lab` `P2 raster IRQ at` regressed from `0.0` to `-4.8` ticks.
2. Keeping `IN_H` reverted with `IO_WQWAIT_R` and `kswitch_r = 2` still regressed `fe_lab` `P2 raster IRQ at` to `-4.6` ticks (proving `kswitch_r = 2` caused the `fe_lab` shift).
3. Keeping `IN_H` reverted with `IO_WQWAIT_R` on *both* glue and HuC reads plus `kswitch_r = 3` bumped `tets`/`ksta`/`vdc` from `29.4` to `30.5` (+1.0 clk) and dropped `p11` to `47/63` ok.

## Verified test suite status (after this fix)

| Suite | Result | Failing rows |
|---|---|---|
| `fe_hwt_p11` | **48/63 ok, 15 FAIL** | `- A /100` (64 vs 0), `nop A/B /100` (98/62 vs 1/4), `stw clk` (18.2 vs 19.3), `stw B /100` (55 vs 110), `ksta B /100` (2 vs 38), `krd B /100` (24 vs 71), `tsel A/B /100` (93/75 vs 1/4), `tmr B /100` (100 vs 56), `wsk A/B /100` (36/29 vs 103/110), `nc clk` (24.3 vs 28.4), `nc A/B /100` (10/44 vs 91/75) |
| `fe_hwt` | **16/19 ok, 1 gap, 2 FAIL** | `T1 torn` (5470 vs 4298, +27.3%), `T5 irqs` (1335 vs 1200, +11.3%) |
| `fe_hwt_page7` | **110/126 ok, 14 gaps, 2 FAIL** | `B RR n=5 256` (4227 vs 3610, +17.1%), `P1 T5 irqs` (1335 vs 1552, -14.0%) |
| `fe_hwt_p12` | **69/73 ok, 4 FAIL** | `gap 0 torn/clk10` (583/79 vs 486/66, +19.7%), `gap 2 torn/clk10` (787/107 vs 660/90, +19.1%) |
| `fe_lab` | **161/174 ok, 9 gaps, 4 FAIL** | `P2 blank set` (16.0 vs 17.0), `P3 IRQ warm empty` (162.6 vs 195.0), `P3 IRQ cold battle` (450.8 vs 422.8), `P6 cold DMA KR1 off fields` (36.0 vs 45.0) |
| `hw13_lab` | **55/61 ok, 2 gaps, 4 FAIL** | `K17 I$off code pg` (8.1 vs 6.3, +28.6%), `K17 I$off far pg` (14.2 vs 12.0, +18.3%), `K19 warm S2` (162.8 vs 153.0, +6.4%), `K19 warm S16` (166.1 vs 155.0, +7.2%) |
| `tank_speed_lab` | **4 FAIL** | `G total` (14.75 vs 16.10), `G raster` (8.80 vs 9.90), `H total` (30.10 vs 26.85), `H clear` (12.87 vs 9.80) |
| `official_games_test` | **13/13 ok, 0 FAIL** | All 13 games pass (Makendou, Team Innocent x3, Battle Heat, Zork, Angelique, Anime Freak 1/2, Miraculum, Queen of Queens, N'Nyuu, SameGame) |

## Key clues from `PC-FX_MiSTer`

1. **DRAM refresh burst (`ref_hold`)** — [ga_mmc.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/upd65641/ga_mmc.sv), [huc6261_pkg.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/huc6261/huc6261_pkg.sv), [pcfx_clocks.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/mainboard/pcfx_clocks.sv):
   - Starts on the first `ce_sck` (21.477 MHz CPU clock) after `-HSYNC` falls (**`hc = 1104`**, vs `pcfxemu` `bushold_r = 1115`) with `bus_quiet`.
   - Runs **`REF_ROWS = 5`** CBR cycles back-to-back. Each cycle is 8 `ce_sys` (42.954 MHz) edges = **4 CPU clocks**, so **5 × 4 = 20 CPU clocks** (vs `pcfxemu` `bushold_w = 22`).
   - Closes the open DRAM page (`page_ok <= 0`).
   - Holds **all** CPU cycles that start during refresh (RAM, I/O, glue, ROM), not a selective bitmask. In a quick `p11` sweep, `PCFX_BUSHOLD_R=1104 PCFX_BUSHOLD_W=20 PCFX_BUSHOLD_MASK=0xFF` still gave `ldw = 0/0` and `kwr = 0/0` (never held), exact `pos` on `stw` (`1275`), `vdc` (`1290`), `tmr` (`1260`), and `ksta` (`1290` vs `1275`), and dropped `p11` fails from 29 to 23 from the savestate.
2. **HuC I/O bus write buffer & glue waits** — [ga_bus.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/upd65641/ga_bus.sv):
   - 1-deep write buffer behind the active 6-clock I/O cycle. Writes see READY in 2 clocks unless the buffer is full or `ref_hold` is active.
   - Reads wait for both active cycle and write buffer to finish, then latch data at step 4 and see READY at step 5 (6 clocks total).
   - `K_GLUE` waits for `st.busy || wb_v || ref_hold` with zero extra wait states.
   - Note: `p11` `IO_WQ` sweep confirmed `PCFX_IO_WQ=1` is exact (`tsel` `14.2` vs HW `14.2`; `IO_WQ=0` gives `13.0`, `IO_WQ=2` gives `15.1`).
3. **V810 cache-off fetch stream** — [necv810_fetch_stream.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/necv810_fetch_stream.sv) and [necv810_bus_engine.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/necv810_bus_engine.sv):
   - 4-word uncached prefetch queue (`DEPTH = 4`) with `REDIRECT_WINDOW = 2` CPU clocks.
   - Full bus priority at cycle boundary: due posted store > data/system cycle > fetch.
   - In `pcfxemu` ([v810_cpu.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/mednafen/hw_cpu/v810/v810_cpu.c) lines 530–588), `v810_bus_data` stays non-zero across prefetch-queue hits, so prefetch stops after a data access until the next queue miss, and that miss unconditionally pays `V810_UNC_WORD` + `V810_FILLWORD` + `2`.
4. **CPU KRAM read vs write recovery** — [king_cpu_kram.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/huc6272/king_cpu_kram.sv):
   - `0x0E` reads start once no write is buffered (`recovery_busy` does **not** hold `rd_start`), and read data reaches the port mid-dot (`ph == 4`) after capture.
   - Writes and `0x0D` wait for both the write buffer and the 8-tick recovery counter.

## Remaining `p11` base `clk/pass` gaps (deterministic targets)

| Body | Emu `base` | HW | Diff | Loop body (`hwtest.c`) |
|---|---:|---:|---:|---|
| `stw` | 18.1 | 19.3 | -1.2 | `in.h 0xFC0; st.h; st.w; st.w; add; add; bne` |
| `krd` | 43.6 | 44.7 | -1.1 | `in.h 0xFC0; st.h; in.h 0x604; in.h 0x604; add; add; bne` |
| `wsk` | 36.1 | 37.6 | -1.5 | `in.h 0xFC0; st.h; out.h 0x604; movea; out.h 0x600; out.w 0x604; movea; out.h 0x600` |
| `nc` | 24.2 | 28.4 | -4.2 | `in.h 0xFC0; st.h; 4x nop; add; add; bne` (cache off) |

All other 9 `p11` bodies (`-`, `nop`, `ldw`, `tets`, `ksta`, `vdc`, `kwr`, `tsel`, `tmr`) are now within **0.1 clk** of real hardware.

## Prioritized next steps to reach parity

1. **Fix V810 cache-off prefetch queue (`nc` -4.2 clk, `K17 I$off` +18..29%, `K19 I$off` gap, `tank` cache-off):**
   - Port the cycle-level rules from [necv810_fetch_stream.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/necv810_fetch_stream.sv) into [v810_cpu.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/mednafen/hw_cpu/v810/v810_cpu.c): separate `bus_free` from `v810_bus_data` persistence across hits, model `in_time_w` (`REDIRECT_WINDOW = 2`), and stop charging `t += 2` + `V810_UNC_WORD` on top of an already-idle bus.
   - Verify simultaneously against: `fe_hwt_p11` (`nc clk` 28.4), `fe_hwt_p12` (`K6` 753), `hw13_lab` (`K17 I$off` 6.3 / 12.0, `K19 I$off` 194.6 / 195.0), and `hwtest6` `QOFF` / `TANK` cache-off (see [BUS_HOLD_MODEL.md](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/docs/BUS_HOLD_MODEL.md)).
2. **Fix the remaining 3 `p11` base gaps (`stw` -1.2, `krd` -1.1, `wsk` -1.5):**
   - `stw`: check posted-store timing of `st.h; st.w; st.w` against [necv810_bus_engine.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/necv810_bus_engine.sv) (`store_first_w`, `wb0_q`, `full_word_handoff_w`) and `ga_mmc.sv` (2-clk hit / 5-clk miss).
   - `krd`: compare `KING_KRAMReadWaitCycles` against [king_cpu_kram.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/huc6272/king_cpu_kram.sv) (mid-dot data return, no recovery wait on reads).
   - `wsk`: check the interaction between `out.h 0x604`, `out.h 0x600`, and `IO_WQWAIT` / `KING_IOBusDrain` against `ga_bus.sv`'s 1-deep write buffer.
3. **Switch DRAM refresh (`ref_hold`) to MiSTer's `R=1104, W=20` once base periods are exact:**
   - Because phase-locked `/100` counts in `p11` (`-`, `nop`, `tsel`, `stw`, `ksta`, `krd`, `tmr`, `wsk`, `nc`), `fe_hwt` (`T1 torn`, `T5 irqs`), `fe_hwt_page7` (`B RR n=5 256`, `P1 T5 irqs`), and `fe_hwt_p12` (`gap 0`, `gap 2`) all follow `j = ceil((1365 - W) / P)`, judge those only after step 1 & step 2 fix the deterministic `clk/pass` values.
   - Re-evaluate `PCFX_BUSHOLD_R=1104`, `PCFX_BUSHOLD_W=20`, and `PCFX_BUSHOLD_MASK=0xFF` (all cycles held, matching `ga_mmc.sv` + `ga_bus.sv`) together with the `0xFC0` / `K_IOR` timing.
4. **Fix `fe_hwt_p12` `gap 0` / `gap 2` (`7.9 vs 6.6`, `10.7 vs 9.0`):**
   - Check why back-to-back `in.h 0x300` reads run ~1.3 clk slower than hardware (likely `KING_IOBusRead` + `KREAD_FIRST` vs MiSTer's 6-clock `K_IOR` cycle in `ga_bus.sv`).
5. **Fix `hw13_lab` `K19 warm S2/S16` (+6..7%), `fe_lab` remaining 4 rows, and `tank_speed_lab` `G`/`H`:**
   - `K19 warm S2/S16`: investigate `KingSwitchR` and `TimerExtra` interaction with the cached IRQ handler (was `155.8 / 159.1` before the hold/base costs).
   - `fe_lab`: `P2 blank set` (16.0 vs 17.0), `P3 IRQ warm empty` (-16.6%), `P3 IRQ cold battle` (+6.6%), `P6 cold DMA KR1 off fields` (-20%).
   - `tank_speed_lab`: rows `G` (`raster` -11.2%) and `H` (`clear` +31.4%).
6. **Re-run all 7 hardware suites + `official_games_test.py` (13/13)** after every change. Use a savestate at `p11` (`--state-in`) for fast ~4s parameter sweeps, then always verify cold boot before committing. Remember not to run `hw13_lab_test.py` and `tank_speed_lab_test.py` in parallel (they share `RAINBOW_PLAYER/native` as build dir).
