# PC-FX Hardware Parity Investigation (MiSTer Core Cross-Reference)

Status as of 2026-12-25. This document captures what was fixed, what was verified across all 7 hardware suites plus the official game regression suite, what clues [PC-FX_MiSTer](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer) provides, and the prioritized plan to close the remaining failures for good.

## What was fixed in this session

1. **Glue read posted-DRAM-write check (`IO_WQWAIT_R`)** — [core.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/shell/emu/core.c):
   - In [v810_oploop.inc](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/mednafen/hw_cpu/v810/v810_oploop.inc), `IN_B`/`IN_H` execute `ADDCLOCK(3)` *before* calling the port read handler, whereas `OUT_B`/`OUT_H` execute `ADDCLOCK(1)`.
   - Added `IO_WQWAIT_R` for non-HuC (`K_GLUE`) reads in `BUSHOLD_R` (`(*timestamp) - 2 < RAM_WrDone`, wait until `RAM_WrDone + 2 + (IOWQ - 1)`), matching MiSTer's [necv810_bus_engine.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/necv810_bus_engine.sv) and [ga_bus.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/upd65641/ga_bus.sv).
   - Effect: `fe_hwt_p11` `tmr clk` moved `20.3 → 21.3` (exact HW match `21.3`), `stw A /100` moved `27 → 72` (HW `82`, ok).
2. **V810 cache-off prefetch queue & posted-store priority** — [v810_cpu.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/mednafen/hw_cpu/v810/v810_cpu.c), [core.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/shell/emu/core.c):
   - Cleared `v810_bus_data = 0` on cache-off prefetch queue hits in `V810_RDOP_Slow` (previously it persisted across hits and stalled prefetching after any data access).
   - Marked cache-off demand instruction fetches with `v810_ifetch_flag = 2` and waited for `RAM_WrDone` (no turnaround) in `RAMLPCHECK`, matching MiSTer's `necv810_bus_engine.sv` bus priority (`due posted store > data/system cycle > fetch`) without perturbing cached `V810_IFill` (`v810_ifetch_flag = 1`).
   - Added sequential launch-ahead (up to `qlen < 3` on a sequential miss in `V810_RDOP_Slow`) and guarded speculative prefetch (`v810_ifetch_flag = 3`) in `RAMLPCHECK` so in-flight posted DRAM writes are not preempted into the future (`RAM_LPA` stays on the store's DRAM page until the store completes).
   - Effect:
     - `hw13_lab` dropped from **4 FAIL, 2 gaps** to **2 FAIL, 0 gaps**: `K17 I$off code pg` `8.1 → 6.0` (HW `6.3`, ok), `K17 I$off far pg` `14.2 → 12.1` (HW `12.0`, ok), `K19 I$off S2` `207.0 → 194.8` (HW `194.6`, ok, +0.1%), `K19 I$off S16` `205.0 → 193.3` (HW `195.0`, ok, -0.9%). `K16`/`K18` stay `29/29 ok`.
     - `tank_speed_lab` dropped from **4 FAIL** to **2 FAIL**: **every cache-off row (`C` and `H`) is now `ok`** — `H clear` `17.25 → 10.19 ms` (HW `9.80 ms`, +4.0%), `H total` `33.90 → 26.52 ms` (HW `26.85 ms`, -1.2%), `H xform` `3.20 ms` (HW `3.20 ms`, +0.1%), `H raster` `13.12 ms` (HW `13.70 ms`, -4.2%), `C total` `36.65 ms` (HW `37.70 ms`, -2.8%). Only cache-on `G total` / `G raster` remain.
     - `fe_lab` dropped from **9 gaps** to **8 gaps** (`P2 d=77` fixed; `P3 IRQ cold battle` stayed `450.8`, not `477.9`).
     - `fe_hwt_p11` `nc clk` moved `24.3 → 26.3` (HW `28.4`, error halved); `nc A/B` hold counts shifted (`46/63 ok` on savestate).
     - `fe_hwt_p12` `gap 0 torn/clk10` improved slightly (`590/80 → 570/77`, still `69/73 ok, 4 FAIL`).
     - `fe_hwt` (`16/19 ok, 1 gap, 2 FAIL`) and `fe_hwt_page7` (`110/126 ok, 14 gaps, 2 FAIL`) stayed unchanged.

### Why earlier variants were rejected

1. Moving `ADDCLOCK(2)` after `IORead16` in `IN_H` with `PCFX_IODRAIN=1 PCFX_KSWITCH_R=2` gave `49/63` ok on `p11` (`tmr clk` `21.3`, `tets` `29.4`, `ksta` `29.5`, `vdc` `29.4`, `kwr` `24.4`, `tsel` `14.2`) and `hw13_lab` stayed at 4 fail, **but** `fe_lab` `P2 raster IRQ at` regressed from `0.0` to `-4.8` ticks.
2. Keeping `IN_H` reverted with `IO_WQWAIT_R` and `kswitch_r = 2` still regressed `fe_lab` `P2 raster IRQ at` to `-4.6` ticks (proving `kswitch_r = 2` caused the `fe_lab` shift).
3. Keeping `IN_H` reverted with `IO_WQWAIT_R` on *both* glue and HuC reads plus `kswitch_r = 3` bumped `tets`/`ksta`/`vdc` from `29.4` to `30.5` (+1.0 clk) and dropped `p11` to `47/63` ok.

## Verified test suite status (after this fix)

| Suite | Result | Failing rows |
|---|---|---|
| `fe_hwt_p11` | **47/63 ok, 16 FAIL** | `- A /100` (64 vs 0), `nop A/B /100` (98/62 vs 1/4), `stw clk` (18.2 vs 19.3), `stw B /100` (55 vs 110), `ksta B /100` (2 vs 38), `krd B /100` (24 vs 71), `tsel A/B /100` (93/75 vs 1/4), `tmr B /100` (100 vs 56), `wsk A/B /100` (36/29 vs 103/110), `nc clk` (26.3 vs 28.4), `nc A/B /100` (50/0 vs 91/75), `nc B +clk` (0 vs 32) |
| `fe_hwt` | **16/19 ok, 1 gap, 2 FAIL** | `T1 torn` (5465 vs 4298, +27.2%), `T5 irqs` (1335 vs 1200, +11.3%) |
| `fe_hwt_page7` | **110/126 ok, 14 gaps, 2 FAIL** | `B RR n=5 256` (4227 vs 3610, +17.1%), `P1 T5 irqs` (1335 vs 1552, -14.0%) |
| `fe_hwt_p12` | **69/73 ok, 4 FAIL** | `gap 0 torn/clk10` (590/80 vs 486/66, +21.4%), `gap 2 torn/clk10` (782/106 vs 660/90, +18.5%) |
| `fe_lab` | **162/174 ok, 8 gaps, 4 FAIL** | `P2 blank set` (16.0 vs 17.0), `P3 IRQ warm empty` (162.6 vs 195.0), `P3 IRQ cold battle` (450.8 vs 422.8), `P6 cold DMA KR1 off fields` (36.0 vs 45.0) |
| `hw13_lab` | **59/61 ok, 0 gaps, 2 FAIL** | `K19 warm S2` (162.8 vs 153.0, +6.4%), `K19 warm S16` (166.7 vs 155.0, +7.5%) |
| `tank_speed_lab` | **2 FAIL** | `G total` (14.75 vs 16.10), `G raster` (8.79 vs 9.90) — **all cache-off rows (`C`, `H`) now `ok`** |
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

Measured with `PCFX_BUSHOLD_W=0` using a saved `p11` pre-run state (`--state-in`, ~4 s per run vs ~2m42s cold):

| Body | Addr (`hwtest.elf`) | Emu `base` | HW `base` | Diff | Loop body (`hwtest.elf`) |
|---|---|---:|---:|---:|---|
| `stw` | `0x17080` | 18.0 | ~19.0 | -1.0 | `in.h 0xFC0; st.h; st.w; st.w; add; add; bne` |
| `krd` | `0x170b0` | 43.0 | ~44.0 | -1.0 | `in.h 0xFC0; st.h; in.h 0x604; in.h 0x604; add; add; bne` |
| `wsk` | `0x17110` | 36.0 | ~37.0 | -1.0 | `in.h 0xFC0; st.h; out.h 0x604; movea; out.h 0x600; out.w 0x604; movea; out.h 0x600` |
| `nc` | `0x16f08` | 26.0 | ~28.0 | -2.0 | `in.h 0xFC0; st.h; 4x nop; add; add; bne` (cache off) |

All other 9 `p11` bodies are exact integers with `PCFX_BUSHOLD_W=0`: `-` `12.0`, `nop` `16.0`, `ldw` `26.0`, `tets` `29.0`, `ksta` `29.0`, `vdc` `29.0`, `kwr` `24.1`, `tsel` `14.0`, `tmr` `21.0`.

## Session findings (2026-12-25 continuation)

- **Root cause of `tank_speed_lab` `H clear` (`17.25 ms` vs HW `9.80 ms`)**:
  - `_g_sink` is at `0x23acc` (DRAM page `0x23800`), separate from code (`0x14xxx`, page `0x14800`).
  - `_f_demo` (`0x140ee`) shows the 8x-unrolled `KingClear` loop body is `4n+2`-aligned, so each 4-byte `st.h` straddles two 32-bit fetch words.
  - In [v810_cpu.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/mednafen/hw_cpu/v810/v810_cpu.c), `V810_RDOP_Slow`'s `while(qlen < 4 && busfree <= *timestamp)` stops after 1 word (never bursting ahead). The second halfword of every `st.h` therefore triggers a demand miss (`v810_ifetch_flag = 2`) that waits for `RAM_WrDone` and flips `RAM_LPA` back to the code page, forcing double DRAM page misses (`12.1 clk/store`) instead of posted-store priority batching (`5+2` fetch + `5+2` store = `14 clk/pair = 7.0 clk/store = 10.0 ms`, within 2% of HW `9.80 ms`).
- **Why `PCFXEMU_FIT_UNC_IO=10` / `UNC_DATA=10` / `UNC_SEQ=10` do not move `p11` `nc clk` (`26.0`)**:
  - At `0x16f08` (`in.h 0xFC0`, 4 bytes), fetching the second halfword `0x16f0a` runs `while(qlen < 4 && busfree <= *timestamp)` *before* `in.h` executes, prefetching `0x16f0c` (`st.h`) ahead of the `in.h` bus cycle. `st.h` then hits in the queue and clears `v810_bus_data`, so `V810_UNC_WORD` never fires in `nc`.
- **Knob sensitivity on `p11` base clk (`PCFX_BUSHOLD_W=0`)**:
  - `PCFX_IO_WQ=2`: `wsk` `36.0 → 37.1` (exact), but regresses `tsel` (`14.0 → 15.0`), `tmr` (`21.0 → 22.0`), `kwr` (`24.1 → 25.0`).
  - `PCFX_IODRAIN=4`: `wsk` `36.0 → 37.1` (exact), `tsel`/`tmr` unchanged, `kwr` `24.1 → 25.0`.
  - `PCFX_KSWITCH_R=4`: `krd` `43.0 → 44.0` (exact), but bumps `tets`/`ksta`/`vdc` `29.0 → 30.0`.
  - `PCFX_KREAD_FIRST=2`: no effect on `krd` (`43.0`).
  - `PCFXEMU_FIT_IOW=7`: `wsk` `36.0 → 41.0` (too slow).
- **Ruled out & reverted cleanly (tree matches `47c1653`)**:
  - Strict `<` in `V810_RDOP_Slow`'s `while` prefetch loop: broke `nc` (`26.3 → 31.4`), `K17 I$off` (`6.0 → 7.6`, `12.1 → 13.6`), and `K19 I$off` (`194.8 → 219.1`, `193.3 → 218.3`).
  - Aborting speculative prefetch (`v810_ifetch_flag = 3`) when `t < RAM_WrDone`: left `H clear` at `17.26 ms` (because the `4n+2` second halfword triggers a demand miss), hurt `H xform` (`3.25 → 3.37`), and dropped `p11` `48 → 46 ok`.
  - `PCFX_BUSHOLD_R=1104 W=20 mask=0xFF` on current base periods: fixes `-` (`64/0 → 1/5`), `nop` (`82/0 → 1/4`), and `stw`/`tmr`/`wsk` positions, but drops `p11` to `43/63 ok` while `stw`/`krd`/`wsk`/`nc` base periods remain off (`W=21` → `40/63`, `W=22` → `34/63`).

## Session findings (2026-12-26 continuation)

- **Kept fix: cache-on `V810_IFill` waits for `RAM_WrDone` (`fill_hold_i`)** — [core.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/shell/emu/core.c#L627):
  - Matches MiSTer's [necv810_fetch.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/necv810_fetch.sv#L40-L42) and [NECv810.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/cpu/v810/NECv810.sv#L306) (`fill_hold_i(data_busy_w || data_busy_q)`), where cache fill word launches wait while posted DRAM stores are buffered.
  - Motivated by `tank_speed_lab` diagnostics (`g_tank_cnt = (quads=20, rows=308, spans=275, pairs=2135)`): `PCFXEMU_FIT_FILL_LAT=14` moved `G raster` (`+0.25 ms`) 2.5× more than `A raster` (`+0.10 ms`).
  - Verified across 5 suites (rebuilt cleanly into `pcfx-headless`):
    - `tank_speed_lab`: `2 FAIL` → **`PASS` (0 FAIL)** (`A`/`D` raster now `ok` at `8.09` vs `8.50 ms`; `G` total/raster `FAIL → GAP` at `14.81`/`8.85 ms`; `F`/`L` improved to `8.43`/`10.01 ms`).
    - `fe_hwt`: `16 ok, 1 gap, 2 FAIL` → **`16 ok, 2 gaps, 1 FAIL`** (`T5 irqs` `1343 (+11.9%, FAIL) → 1163 (-3.1%, GAP)` vs HW `1200`; `T4 ns` unchanged at `11079`).
    - `fe_lab`: `162/174 ok, 8 gaps, 4 FAIL` → **`163/174 ok, 8 gaps, 3 FAIL`** (`P3 IRQ warm empty` **now passes**; `P3 IRQ warm battle` error halved `281.8 → 303.5` vs HW `325.0`; `P2 blank set` `15.0 → 16.0` vs HW `17.0`; `P3 IRQ cold battle` shifted `450.8 → 477.9` vs HW `422.8`).
    - `fe_hwt_page7`: unchanged (`110/126 ok, 14 gaps, 2 FAIL`).
    - `hw13_lab`: unchanged (`59/61 ok, 0 gaps, 2 FAIL`: `K19 warm S2` `162.8`, `K19 warm S16` `166.7 → 167.2`).
- **Ruled out: removing `KRAMReadBusyUntil = ready + 16` in `king.c`** — [king.c](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/mednafen/pcfx/king.c#L3681-L3684):
  - Testing MiSTer's [king_cpu_kram.sv](file:///home/anonymous/Documents/DEV/DoomPCFX/pcfxemu/PC-FX_MiSTer/rtl/chips/huc6272/king_cpu_kram.sv) read path (no `ready + 16` hold + `+2` return) did not fix `fe_hwt T4 ns` (`12754`, `+16.4%`) or `T5 irqs` (`1446`), and regressed `fe_lab P3 KRAM rd none` (`13.7` vs `16.8 clk`, `-18.5%`).
  - `T4` jumps from `11079 ns` (~5.73 reads/line) to `12754 ns` (`1365 / 5 = 273 clk = 12711 ns`, exactly 5.0 reads/line) solely from the 1-clock `+1 → +2` shift pushing the 6th read past the 333-clk active-line free window. Reverted to `+1` with `ready + 16`.
- **Remaining `MODE_SINK` delta in `tank_speed_lab`**:
  - `G - A = 0.74 ms` emu vs `1.40 ms` HW (`-0.66 ms`); `H - C = 0.38 ms` emu vs `1.10 ms` HW (`-0.72 ms`). Both cache-on and cache-off are ~`0.70 ms` fast on `st.h` → `ld.h` across the `2,135` pairs / `275` spans.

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
