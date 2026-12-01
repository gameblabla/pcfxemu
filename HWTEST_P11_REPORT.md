# Open: the once-a-line bus hold (FE_game hwtest page 11), status 2026-12-01

Capture: `/mnt/file/2026-12-01 12-14-46.mkv`, page 11 "I/O stalls off" table at 03:37 (frame 217 s).
Disc: FE_game `build/hwtest_20261201c` (built at FE_game 6656df4). Test: `tests/run_fe_hwt_p11_test.sh` (63 rows, no allowances).

## Console table (KING fetch off)

| body | clk | A /100 | +clk | pos | B /100 | +clk |
|---|---|---|---|---|---|---|
| `-` (timer read + st.h) | 12.1 | 0 | 0 | 0 | 0 | 0 |
| nop | 16.2 | 1 | 28 | 45 | 4 | 28 |
| ldw | 26.2 | 0 | 0 | 0 | 0 | 0 |
| stw | 19.3 | 82 | 25 | 1275 | 110 | 26 |
| tets | 29.5 | 35 | 30 | 1320 | 34 | 30 |
| ksta | 29.5 | 36 | 30 | 1275 | 38 | 30 |
| vdc | 29.4 | 36 | 30 | 1290 | 36 | 30 |
| kwr | 24.4 | 0 | 0 | 0 | 0 | 0 |
| krd | 44.7 | 54 | 30 | 1305 | 71 | 30 |
| tsel | 14.2 | 1 | 30 | 45 | 4 | 30 |
| tmr | 21.3 | 76 | 23 | 1260 | 56 | 23 |
| wsk | 37.6 | 103 | 23 | 1290 | 110 | 23 |
| nc | 28.4 | 91 | 32 | 1260 | 75 | 32 |

`pos` is measured from the raster counter's change (sync_edge reads TETSU).

## Where the emulator stands

| build | page 11 | fe_hwt | page 7 | page 12/13 | KRAM lab | hw13 (DIAG12) |
|---|---|---|---|---|---|---|
| before (81129a1) | not tested | 1 FAIL | 2 FAIL | 2 FAIL | 9 FAIL | pass |
| **committed default** (2-deep DRAM write queue) | 16/63 ok | 1 FAIL | 2 FAIL | 2 FAIL | **7 FAIL** | pass |
| hold model on (see below) | **46/63 ok** | 1 FAIL | 6 FAIL | 8 FAIL | 7 FAIL | 1 fail |

"Hold model on" = `PCFX_BUSHOLD_W=29 PCFX_IOHOLD_B=0 PCFX_TIMER_EXTRA=1 PCFX_KSWITCH_R=3` (mask default 0x14C).
Note: hw13_lab_test works when run alone. The earlier `KeyError: '_g_hx16'` came from running it in parallel
with tank_speed_lab_test, which shares RAINBOW_PLAYER/native as its build directory.

## What is established

1. **The hold is on the CPU's system bus at KING line position ~1100 (R=1100, W=29), not at 330.** With the model on,
   every held row's `pos` and `+clk` match the console within one tick. It is present in the blank too, so it is not KING's fetch.
   It holds RAM stores (on the DRAM side), cache-off fetches, the 0xFC0 timer and KING-bus reads. It does **not** hold RAM loads
   (ldw 0) or posted KING-bus writes (kwr 0, tsel 1). Mask bits are in `shell/emu/core.c`.
2. **The old `KING_IOHold` window at 330 is not on the console.** With both holds on, the emulator holds tets/ksta/vdc at
   pos ~500, which the console never shows. The old window was fitted to page 8 and lab P2, so those rows carry some other effect.
   Turning the old window off without replacing that effect loses page 7 `WB cg2` (−16%) and lab P2 d=21..70 (−5..−12%).
3. **A 2-deep DRAM write queue** fixes stw's direction and lab P3 "IRQ warm". It is committed as the default.
4. Page 11 base costs that fit the console but move older rows. They are off by default and each has an environment knob:
   - `PCFX_TIMER_EXTRA=1`: a timer read costs 4 clk ('-' 12.1, tmr 21.3).
   - `PCFX_KSWITCH_R=3`: a KING-bus read right after a RAM or system-board access costs 3 more (tets/ksta/vdc 29.5 exact).
   - `PCFX_IODRAIN=4`: an I/O read waits for the posted I/O writes to drain (wsk 37.6, and page 15's reads after
     palette writes). It breaks lab P2 d=56/70 and P6's CD field counts.

## Still open (in order)

1. **What the 330 window stood for.** Find the mechanism behind page 8's 1365/k loop periods, lab P2 d-rows and page 7 WB cg2
   that does not hold page 11's KING reads at ~500. Then turn `KING_IOHold` off and the bus hold on.
2. **KRAM reads in the blank vs the hold.** If a KRAM read is held before issue, T4 is +15%. The hblank KRAM read window
   (reads under the map fetch are served from line position ~964 until ~1300) ends at a cliff, so one held read per line
   loses an op. The `0x100` variant (the read samples, and only the data return waits) keeps T4. Check the window's real end.
3. **Lock-sensitive rows.** T1 torn (28..10811 for a 20-clk move of R), page 12 gap torn, page 11 held counts, lab P2 d=84
   and page 7 WB cg2 all follow the loop's exact period. Fix clk per pass first, then judge these.
4. **Cache-off fetch has no prefetch.** Page 12 K6 (64 nops) is +39% while page 11 nc is −7%. A V810 prefetch model
   (the fetch overlaps execution, F≈2 clk per word, and data accesses and page changes interrupt it) is needed.
   Keep DIAG12 K16/K17/K19 passing.
5. Page 11 wsk (−17% without IODRAIN), krd/stw/wsk held counts in B.

## Tools used

- Fast loop: save a state at page 11 (`--state-out` after RUN ×10). Then run 800 frames with `10 A` and `--dump ram`
  (3.7 s). Read `g_hws` at the map address (layout: 4 u32 header, then `ShRes[6][13][2]` of 6 u16).
- Console frames: `ffmpeg -ss 217 -i "...12-14-46.mkv" -frames:v 1 -vf scale=1280:-1`.
