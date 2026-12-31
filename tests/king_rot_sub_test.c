/* A rotated BG0 in BAT mode takes the sub screen (regs 0x22/0x23) outside its main area when reg 0x16 is set, and
 * nothing when the sub size is one the manual forbids (Sonic Advance 2's special stage on a real PC-FX).
 * Build/run: tests/run_king_rot_sub_test.sh */
#include <stdio.h>
#include <string.h>
#include "../mednafen/pcfx/pcfx_env.c"
#include "../mednafen/pcfx/king.c"
void SoundBox_SetKINGADPCMControl(uint32 value) {(void)value;}

enum { MAIN_BAT = 0x0000, MAIN_CG = 0x1000, SUB_BAT = 0x8000, SUB_CG = 0x9000 };
static const int row_words[5] = { 0, 1, 2, 4, 8 };
static int failures;

/* Character c of a set is one flat colour. */
static void characters(int base, int mode, unsigned c, unsigned v)
{
 static const uint16 spread[5] = { 0, 0x5555, 0x1111, 0x0101, 0x0100 };
 for(int i = 0; i < 8 * row_words[mode]; i++) king->KRAM[0][base + c * 8 * row_words[mode] + i] = spread[mode] * v;
}

static uint32 colour(int mode, unsigned v) { return mode == 4 ? v << 16 : 0x00200000u + v * 0x00010403u; }

/* Main 64x64 dots of colour 1, sub 32x32 dots whose left half is colour 2 and right half 3. */
static void check(int mode, unsigned sub_size, int sub_on, int start)
{
 uint32 line[280] = { 0 };
 memset(king, 0, sizeof(*king));
 for(unsigned i = 0; i < 1024; i++) vce_rendercache.palette_table_cache[i] = 0x00200000u + (i & 0x1FF) * 0x00010403u;
 king->MPROGControl = 1;
 king->bgmode = 8 | mode;
 king->priority = 0x1001;			/* rotation on */
 king->BGScrollMode = 1;
 king->BGSize[0] = sub_size << 8 | 0x66;
 king->BGBATAddr[0] = MAIN_BAT / 1024; king->BGCGAddr[0] = MAIN_CG / 1024;
 king->BG0SubBATAddr = SUB_BAT / 1024; king->BG0SubCGAddr = SUB_CG / 1024;
 king->BGAffinA = 0x100; king->BGAffinD = 0x100;
 king->BGXScroll[0] = start & 0x7FF;
 for(int i = 0; i < 64; i++) king->KRAM[0][MAIN_BAT + i] = 1;
 for(int i = 0; i < 16; i++) king->KRAM[0][SUB_BAT + i] = (i & 3) < 2 ? 0 : 1;
 characters(MAIN_CG, mode, 1, 1);
 characters(SUB_CG, mode, 0, 2);
 characters(SUB_CG, mode, 1, 3);
 rot_sub_on = sub_on;
 fx_vce.raster_counter = 22 + 5;
 DrawBG(line, 0);
 for(int x = 0; x < 256; x++)
 {
  const int sx = start + x;
  const int inside = sx >= 0 && sx < 64;
  const unsigned v = inside || !sub_on ? 1 : sub_size != 0x55 ? 0 : (sx & 31) < 16 ? 2 : 3;
  const uint32 want = v ? colour(mode, v) : 0, got = line[8 + x] & 0x0FFFFFFF;
  if(got != want)
  {
   printf("mode %d sub size %02x knob %d start %d: dot %d is %06x, not %06x\n", mode, sub_size, sub_on, start, x, got, want);
   failures++;
   return;
  }
 }
}

int main(void)
{
 king = calloc(1, sizeof(*king));
 for(int mode = 1; mode <= 4; mode++)
  for(int start = -100; start <= 100; start += 50)
  {
   check(mode, 0x55, 1, start);
   check(mode, 0x00, 1, start);
   check(mode, 0x05, 1, start);
   check(mode, 0x55, 0, start);
  }
 printf(failures ? "%d FAILED\n" : "rotated BAT sub screen: ok\n", failures);
 return failures != 0;
}
