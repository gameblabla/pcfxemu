# The once-a-line bus hold and the I/O write queue (default since 2026-12-13)

Code: `shell/emu/core.c` (`PCFX_BusHoldAt`, `BUSHOLD_*`, `KBUS_*`, `IO_WQWAIT`), `mednafen/pcfx/king.c` (`KING_IOHold`, now off).
Earlier status: `docs/HWTEST_P11_REPORT.md`.

## The model

| Piece | Default | Knob | Console evidence |
|---|---|---|---|
| Bus hold, once a line, at KING line position R for W clk | R 1115, W 22 | `PCFX_BUSHOLD_R`, `PCFX_BUSHOLD_W` (0 = off) | hwtest page 11: held passes end at line position 1260–1320 with +23..32 clk, in the display and in the vertical blank |
| What the hold stops | mask 0x14C | `PCFX_BUSHOLD_MASK` | page 11: RAM stores (DRAM side), cache-off fetches, 0xFC0 timer reads, KING-bus read data return; not RAM loads (ldw), not posted KING writes (kwr) |
| KING_IOHold window at line position 330 | off | `PCFX_IOHOLD_B=28` restores it | page 11 shows no hold there (tets/ksta/vdc would be held at ~500) |
| Timer (0xFC0) read | 3 clk, 4 right behind another bus access | `PCFX_TIMER_EXTRA` (1) | page 11 '-' 12.1, 'tmr' 21.3 |
| Taken branch, cache on, if a load, store, port access or MUL ran since the last taken one | +1 clk | `PCFXEMU_FIT_BUSY` (1) | pcfxengine's hardware tests C03 to C11, K03, K04 (2026-12-27); all 13 loop times of page 11 |
| KING-bus read right after a RAM / board access | +3 clk | `PCFX_KSWITCH_R` (3) | page 11 tets / ksta / vdc 29.5 |
| KING-bus read after >= 16 clk of I/O-bus idle | off since 2026-12-27: it stood for the taken branch's clock | `PCFX_KREAD_FIRST` (0; 1 = data 1 clk late), `PCFX_KREAD_IDLE` (16) | hwtest6 page 1 TORN: clk a pair within 0.35 clk for d = 0..10 |
| **New:** an I/O cycle waits for the posted DRAM writes | wait, +0 clk | `PCFX_IO_WQ` (1 = wait + 0; 0 = off) | page 11 tsel 13.0 → 14.2 (console 14.2), wsk 35.0 → 36.3 (37.6) |

### What the hold probably is

The hold sits inside the horizontal blank (the picture is line positions 0–1023 of 1365) and lasts about 1 µs. It comes on
every line, the vertical blank included. The HuC6272 manual (C6272_2 §3.2.3) has KING refreshing KRAM 5 times in every
horizontal blank. The main-RAM DRAM controller (the board's gate array, FXGABOAD §1.1) most likely does the same thing off the
same HSYNC: a short CAS-before-RAS burst of about 4 rows a line. 263 lines × 4 = 1052 rows a frame, which covers the 1024
rows a 4 Mbit DRAM needs every 16 ms. **This is an inference from the timing; no document states it.** Two things in the data
don't fit plain refresh: RAM loads are not held, and the 0xFC0 timer is. So the hold is better described as "the board's bus
controller is busy" than as "DRAM is busy".

### The write queue

The FXGA board manual (FXGABOAD §2.10) describes a one-entry write buffer in front of the video chips and requires software
to preserve ordering. In the model, a KING-bus or system-board cycle waits until the posted main-RAM writes have finished. It
adds nothing after that (`PCFX_IO_WQ=2` adds 1 clk and is worse). This is the only new mechanism in this change.

### Phase lock: why the held counts are fragile

A loop that touches the bus every pass locks to the hold. After a hold, the access that waited starts at the hold's end, so
every line is j passes plus one wait of `1365 − j·P`. The hold's width W then decides which j the loop settles on:
`j = ceil((1365 − W) / P)`. Examples:

- '-' (P = 12): W ≤ 20 gives j = 113 and a 9-clk wait, so it is never held, as on the console. W = 22 gives j = 112 and a
  21-clk wait, so it is held on most lines.
- nop (P = 16) and tsel (P = 14) behave the same way.
- tmr needs W ≥ 21 to show its +23 clk.

So page 11's held counts, the T1 and page 12 'gap' torn counts, and the T5 irq counts all depend on each loop's exact period
to the clock, as well as on W. One loop can even settle differently from a different starting phase: page 11 from a saved
state and from a cold boot give '-' 0 and 64 held per 100 lines with the same settings. The deterministic `clk` columns are
the reliable target, and the held counts follow once those are exact.

## Results (7 hardware suites; failing rows, no allowances)

| Suite | Old default (KING_IOHold 330, hold off) | B: hold + base costs | **B1 = B + I/O write queue (new default)** | B2 = B1, KSWITCH_R 2, no KREAD_FIRST |
|---|---|---|---|---|
| fe_hwt | 2 | 2 | **2** | 2 |
| fe_hwt_page7 | 3 | 2 | **2** | 4 |
| fe_hwt_p11 | 49 | 18 | **15** | 25 |
| fe_hwt_p12 | 4 | 4 | **4** | 4 |
| fe_lab | 9 | 4 | **4** | 3 |
| hw13_lab | 3 | 4 | **4** | 4 |
| tank_speed_lab | 4 | 4 | **4** | 4 |
| **total** | **74** | **38** | **35** | **46** |

Hold width sweep with B1, page 11 alone: W 18 → 30 fail, 19 → 23, 20 → 35, 21 → 19, **22 → 15**.

Official games (`tests/official_games_test.py`): 13/13 with B and 13/13 with B1 (the final build). Chip-chan Kick! is not in that suite and was not checked.

## Still failing with the new default (35 rows)

- **p11 (15):**
  - The held counts of '-', nop and tsel, which W ≤ 20 would fix but which then cost the stw / tmr / krd / nc held rows.
  - stw clk 18.1 against 19.3, and nc clk 24.3 against 28.4 (the cache-off fetch).
  - Held counts of stw, krd, wsk and nc.
- **p12 (4):** gap 0 and gap 2 torn / clk10, +19 %. These are phase-locked rows.
- **fe_hwt / page 7 (4):**
  - T1 torn +27 %.
  - T5 irqs: +11 % on the Nov 30 disc and −14 % on the Dec 1 disc, so they pull opposite ways.
  - B RR n=5 256 +17 %.
- **fe_lab (4):**
  - P2 blank set 16.0 against 17.0.
  - P3 IRQ warm empty −17 %.
  - P3 IRQ cold battle +7 %.
  - P6 cold DMA KR1 off fields −20 %.
- **hw13 (4):**
  - K19 warm S2 / S16, +6..7 %. The hold, the timer and KSWITCH_R each add to the handler; it was 155.8 / 159.1 with the old
    default.
  - K17 I$off ×2, +18..29 %. These are the cache-off prefetch queue from 41ae47b, not the hold.
- **tank (4):** rows G and H, unchanged by any of this.

### Tried and rejected this session

- **Cache-off fetch right after a data access without the queue's 2 clk** (`t += 0` after a load). K17 ×2 and K19 I$off ×2
  land on the console (6.0 / 12.0, 193.8 / 193.5). But hwtest6 TANK cache-off falls from 512175 to 402645 (console 533070).
  Console QOFF ld.w rows (capture at 28 s): 4B 21.4, 8B 28.5, 16B 38.7, 32B 65.1, about 6.6 clk a load at any alignment.
  The emulator gives 11 a load at @0 and 6.5 at @2. That alignment split is the real defect.
- **Two DRAM banks with their own open rows** (bank bit 15 / 16 / 19). This fits why QOFF's far loads (0xa8e10 against
  code at 0x112c0) pay no page change while K17's do. But QOFF's loads come out too fast (3.4 clk a load) and TANK cache-off
  falls to 300720. Rejected.
