# tank3d on the console (hwtest6)

`hwtest6/tank3d_pcfx.cue` is the 3D tank demo (built from `PCFX3D/maka_apple_pcfx_project_accuratefps_cd`).
`hwtest6/2026-12-12 21-06-51.mkv` films it on a console. Through the render loop the console shows a black
screen, the VDC "FPS:nn" text, and one RAINBOW strip (blue) at display lines 208-223, slot 13, in every field.
The 3D characters (KING BG0) never appear. The emulator used to show the 3D characters. Its RAINBOW strip was in
slot 12, and only in every second or third field.

## RAINBOW

The demo's stream is in KRAM page 1 at word 0: 15 blocks, 8681 bytes, followed by the cleared KRAM (`FF`).
REG 0x42 start raster = 6, REG 0x43 = 15 blocks. Its encoder declares each block's size as 128 quant bytes +
unstuffed entropy + 2, and writes neither the inner dummy nor the guard words.

* Blocks 0-10 and 13 are under-declared: their entropy runs 2-7 bytes past the size, so they are INVALID
  (`docs/rainbow-page9.md` rule 1).
* Blocks 11 and 12 are over-declared by 2. Their last two declared bytes are the next block's `FF FF` header,
  and both decode completely before it. Block 14's size runs 2 bytes past the stream.

The console shows only block 14, in slot 13. The emulator now gets this with two rules in `king.c`:

1. **Only one header restart per strip** (`KING_RainbowAsyncFinish`, `RBAsyncRestarted`). When a header inside the
   entropy starts a block for the same lines (page-9 rule 2) and that block meets a header too, the block is
   INVALID and the header starts the next strip. Without this, slot 11 ran 11 -> 12 -> 13 and slot 12 showed
   block 14. This rule is FITTED to this one capture; the mechanism is not known.
2. **No strip outlives the field** (`DrawActive`). Slot 14 reads the `FF FF FF FF` past the stream, a header
   declaring 65533 bytes. Holding that strip open until its input arrived carried it into the next field, whose
   start raster was then missed. On the transfer start raster, a strip still waiting for input is now dropped
   (transparent) and the KING starts the field's transfer again. The chip's own 16-raster deadline would drop it
   sooner, but the emulator's K-BUS grants are slower than the console's (Miraculum's RayForce logo needs the
   window held open), so that deadline is not applied.

`PCFX_RAINBOW_STATS=1` prints the count of strips dropped at the start raster. Across the retail discs and
savestates tested, the count is 0 everywhere except tank3d.

## BG0

The demo loads `ROT DIR CG0` (0x020) into all 16 BG microprogram slots and enables BG0 rotation (priority bit
12, A = 2.0, D = 1.0, 256 colours). C6272_2 3.6.7 4)(D), examples 35/36, gives only one form for a rotated plane:
its 8 rotated CG reads in one bank's half (8 slots), and the other half NOP (or, with an external BAT, the 8
rotated BAT reads). FE_game hwtests that do this show the plane on the console.

`DrawBG` now draws nothing for a rotated plane whose rotated CG reads sit in both halves. The slots still fetch.
`PCFXEMU_KING_ROT_BOTH_HALVES=draw` restores the old drawing.
