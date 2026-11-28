#include "sdl3/pcfx_interlace.h"
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
/* Bob keeps each field at its own height: the field on the even rows covers 2k and 2k + 1, the field on the odd rows 2k + 1 and
   2k + 2 (its top line also row 0). Raw keeps the field's rows and blacks the others. Pair lock publishes odd + even. */
int main(void) {
  uint8_t src[8] = {11,11,22,22,33,33,44,44}, dst[8];
  PCFXInterlaceState st;
  pcfx_bob_field(dst, src, 2, 4, 0);
  assert(dst[0]==11 && dst[2]==11 && dst[4]==33 && dst[6]==33);
  pcfx_bob_field(dst, src, 2, 4, 1);
  assert(dst[0]==22 && dst[2]==22 && dst[4]==22 && dst[6]==44);
  assert(pcfx_interlace_init(&st, 2, 4));
  pcfx_interlace_present(&st, dst, src, 2, 4, 2, 1, 0, PCFX_INTERLACE_RAW);
  assert(dst[0]==0 && dst[2]==22 && dst[4]==0 && dst[6]==44);
  /* pair lock: before a complete pair, bob; an odd field then an even field publishes the woven pair */
  {
    uint8_t a[8] = {1,0,2,0,3,0,4,0}, b[8] = {5,0,6,0,7,0,8,0};
    pcfx_interlace_reset(&st);
    pcfx_interlace_present(&st, dst, a, 2, 4, 2, 1, 1, PCFX_INTERLACE_PAIR_LOCK);     /* odd field on the odd rows */
    assert(dst[2]==2 && dst[4]==2);
    pcfx_interlace_present(&st, dst, b, 2, 4, 2, 0, 0, PCFX_INTERLACE_PAIR_LOCK);     /* even field on the even rows */
    assert(dst[0]==5 && dst[2]==2 && dst[4]==7 && dst[6]==4);
  }
  pcfx_interlace_destroy(&st);
  puts("bob field height, raw rows, pair lock: PASS");
  return 0;
}
