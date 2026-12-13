/* HuC6261 register readback regression (commit 6a49317 made every register read 0xFFFF).
 *
 * Software does read-modify-write on these registers.  Team Innocent clears the layer-enable bits of R00 one at a
 * time starting from a READ of R00: with an open-bus 0xFFFF the sequence started from "all layers on", so the VDC
 * "PUSH RUN BUTTON" prompt and background layers stayed visible on top of the FMV (doubled text, wrong picture).
 * Uses the actual KING source. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../mednafen/pcfx/pcfx_env.c"
#include "../mednafen/pcfx/king.c"
void SoundBox_SetKINGADPCMControl(uint32 value) {(void)value;}

static void vce_write(unsigned reg, uint16 v)
{
 FXVCE_Write16(0x0, reg);	/* A bit 2 clear: register select */
 FXVCE_Write16(0x4, v);
}

static uint16 vce_read(unsigned reg)
{
 FXVCE_Write16(0x0, reg);
 return FXVCE_Read16(0x4);
}

int main(void)
{
 /* R00 picture mode: the exact read-modify-write Team Innocent performs. */
 vce_write(0x00, 0x4700);
 assert(vce_read(0x00) == 0x4700);
 {
  uint16 cr = vce_read(0x00);
  cr &= (uint16)~0x0100u;			/* clear one layer-enable bit */
  vce_write(0x00, cr);
  assert(vce_read(0x00) == 0x4600);
  assert(fx_vce.picture_mode == 0x4600);
 }

 /* The other stored registers. */
 vce_write(0x08, 0x0123); assert(vce_read(0x08) == 0x0123);	/* priority 0 */
 vce_write(0x09, 0x1234); assert(vce_read(0x09) == 0x1234);	/* priority 1 */
 vce_write(0x0e, 0x00A5); assert(vce_read(0x0e) == 0x00A5);	/* BLE */
 vce_write(0x10, 0x0F0F); assert(vce_read(0x10) == 0x0F0F);	/* coefficient 0 */

 /* R03 is the palette read port: writing the offset in R01 then reading R03 yields the stored entry and advances. */
 fx_vce.palette_table[5] = 0x1234; fx_vce.palette_table[6] = 0x5678;
 vce_write(0x01, 5);
 assert(vce_read(0x01) == 5);
 fx_vce.palette_rw_latch = fx_vce.palette_table[5];
 assert(vce_read(0x03) == 0x1234);
 assert(vce_read(0x03) == 0x5678);

 /* R02 (CPW) is write-only: real console reads 0x0000 before and after writes of 5555/AAAA (hwtest4 REGS(a), 2026-12-12). */
 assert(vce_read(0x02) == 0x0000);

 /* Status bit 14 (O/E) follows field length: 1 in 262-line fields, 0 in 263-line fields across all 4 scan modes (hwtest4 REGS(b)).
    In interlace modes (2 and 3), odd_field == true IS the 262-line O/E=1 field (lower rows) and odd_field == false IS the 263-line O/E=0 field (upper rows),
    so SR bit 14 and MixLayers/deinterlacer vertical field parity never diverge. */
 fx_vce.active_picture_mode = 0; fx_vce.odd_field = false; assert(FXVCE_FieldLines(0, false) == 263u && (FXVCE_Read16(0) & 0x4000u) == 0x0000u); /* 263p */
 fx_vce.active_picture_mode = 1; fx_vce.odd_field = false; assert(FXVCE_FieldLines(1, false) == 262u && (FXVCE_Read16(0) & 0x4000u) == 0x4000u); /* 262p */
 fx_vce.active_picture_mode = 2; fx_vce.odd_field = true;  assert(FXVCE_FieldLines(2, true)  == 262u && (FXVCE_Read16(0) & 0x4000u) == 0x4000u); /* 480i odd (262-line) field */
 fx_vce.active_picture_mode = 2; fx_vce.odd_field = false; assert(FXVCE_FieldLines(2, false) == 263u && (FXVCE_Read16(0) & 0x4000u) == 0x0000u); /* 480i even (263-line) field */
 fx_vce.active_picture_mode = 3; fx_vce.odd_field = true;  assert(FXVCE_FieldLines(3, true)  == 262u && (FXVCE_Read16(0) & 0x4000u) == 0x4000u); /* 480i+half odd (262-line) field */
 fx_vce.active_picture_mode = 3; fx_vce.odd_field = false; assert(FXVCE_FieldLines(3, false) == 263u && (FXVCE_Read16(0) & 0x4000u) == 0x0000u); /* 480i+half even (263-line) field */

 /* Mode 3 half-dot shift: shifted lines shift right +0.5 dot with black left half-dot; unshifted lines mask leftmost 0.5 dot. */
 {
  MDFN_Pixel line[8];
  const MDFN_Pixel W = MAKECOLOR(200, 200, 200, 255), B = MAKECOLOR(0, 0, 0, 255);
  for(int i = 0; i < 8; i++) line[i] = (i == 0 || i == 4) ? W : B;
  VCE_ApplyHalfDotShift(line, 8, false, false); /* unshifted: only pixel 0 halved */
  assert(((line[0] >> RED_SHIFT) & 255) == 100);
  assert(((line[4] >> RED_SHIFT) & 255) == 200);
  assert(((line[5] >> RED_SHIFT) & 255) == 0);
  for(int i = 0; i < 8; i++) line[i] = (i == 0 || i == 4) ? W : B;
  VCE_ApplyHalfDotShift(line, 8, false, true);  /* shifted +0.5 right: pixel 0 -> 100/100 at 0/1, pixel 4 -> 100/100 at 4/5 */
  assert(((line[0] >> RED_SHIFT) & 255) == 100);
  assert(((line[1] >> RED_SHIFT) & 255) == 100);
  assert(((line[4] >> RED_SHIFT) & 255) == 100);
  assert(((line[5] >> RED_SHIFT) & 255) == 100);
 }

 puts("PASS vce_readback_test");
 return 0;
}
