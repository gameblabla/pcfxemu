# RAINBOW: broken blocks, as the console shows them

Fitted to the FE_game hardware test disc's page 9 (FE_game `pcfx/src/prog/hwtest.c`, streams from
`pcfx/tools/mkrbtest.py`), filmed on a console on 2026-12-01 (`FE_game/vids/RAINBOW_retest.mkv`). Page 9 plays one
15-strip RAINBOW picture (a strip is 16 lines, one block) with strip K = 5 broken in one of seven ways. The
streams sit back to back in KRAM, each padded to 16 KB.

## What the console does

1. **A block whose entropy runs out before its 16 columns are decoded is INVALID** (HuC6271 manual: the strip is
   transparent and the layer below shows). The size field decides where the entropy ends: the chip does not decode
   on into the next block's bytes. The entropy ends at the declared size *including* the two-byte inner
   dummy (`docs/rainbow-block-boundaries.md`): codes that end inside it are complete (Return to Zork, 2026-12-13).
2. **An `FF` followed by anything but `00` inside the entropy is the next block's header, not stuffing.** The chip
   drops the block it was decoding and decodes the block that header starts, for the same 16 lines. Everything
   after it moves up one strip.
3. **The rest of a block's declared size is skipped**, even when it is not needed: 1024 extra zero bytes inside the
   size ("long") cost nothing.
4. **The header scan reaches across the 16 KB padding:** with strip K left out ("gone"), the last slot shows
   strip 0 of the *next* stream in KRAM, 2824 bytes of zeros further on. The real reach is not known; the emulator
   scans 16 KB (`RAINBOW_HEADER_SCAN`, and the async stage's scan limit in `king.c`).

## The emulator now (all 15 filmed states agree with the console)

Each row: the stream, the under-layer setting (II), the arm setting (III), then what each of the 15 slots shows.
A number is that strip of the picture, `k` is transparent over the black under-layer, `m`/`g` are the other
under-layers, `N` is noise.

```
good   u0 a0  0  1  2  3  4  5  6  7  8  9 10 11 12 13 14
short  u0 a0  0  1  2  3  4  k  6  7  8  9 10 11 12 13 14   rule 1
cut    u0 a0  0  1  2  3  4  6  7  8  9 10 11 12 13 14  0   rule 2 (+4)
gone   u0 a0  0  1  2  3  4  6  7  8  9 10 11 12 13 14  0   rule 4
zeros  u0 a0  0  1  2  3  4  k  6  7  8  9 10 11 12 13 14   rule 1
long   u0 a0  0  1  2  3  4  5  6  7  8  9 10 11 12 13 14   rule 3
big    u0 a0  0  1  2  3  4  N  6  7  8  9 10 11 12 13 14
cpu    u0 a0  0  1  2  3  4  5  6  7  8  9 10 11 12 13 14
gone   u1 a1  0  1  2  3  4  6  7  8  m  m  m  m  m  m  m
zeros  u1 a1  0  1  2  3  4  m  6  7  m  m  m  m  m  m  m
zeros  u2 a1  0  1  2  3  4  g  6  7  g  g  g  g  g  g  g
zeros  u2 a2  g  0  1  2  3  4  g  6  7  8  9 10 11 12 13
long   u3 a2  g  0  1  2  3  4  5  6  7  8  9 10 11 12 13
big    u0 a1  0  1  2  3  4  N  6  7  k  k  k  k  k  k  k
long   u3 a0  0  1  2  3  4  5  6  7  8  9 10 11 12 13 14
```

Before this change, "short" and "zeros" showed noise or black instead of a transparent strip, "cut" decoded
strip 5's broken entropy and read on into strip 6, "long" overflowed the next header scan, and the last slot of
"gone" and "cut" was black.

## Where it is

* `rainbow_accurate.c`: `bits_overrun` (a block that took more bits than its size holds goes INVALID),
  `bits_marker` (an `FF` that `KING_RB_Peek()` shows is not stuffing ends the block), the skip over the rest of
  the declared size, and `RAINBOW_HEADER_SCAN`.
* `king.c`, `KING_RainbowAsyncFinish()`: when the decoder stopped on a header (`RAINBOW_TookMarker()`), the `FF`
  is handed back and the block that header starts is decoded for the same lines.
* The fast backend (`rainbow_fast.c`) is unchanged: `RAINBOW_TookMarker()` is false there.

The chip's 16-line decode deadline is modelled (`DrawActive` in `king.c`): a strip whose input has not all arrived
when its window ends is dropped (transparent).  Page 9 does not test it ("big" decodes in time on the console too).
It needs the K-BUS to grant RAINBOW what the console does: a BG plane set to mode 0 ("plane not used") no longer
holds its bank, which had starved the RayForce logo at Miraculum's boot (see `docs/tank3d-hwtest6.md`).

A header met by a block that a header already started is not followed again: that block is INVALID and the
header starts the next strip's block (tank3d, `docs/tank3d-hwtest6.md`).  Page 9 has one such header per
stream, so its table above is unchanged.
