/* KRAM grant scheduler invariants (FE_game KRAM lab, 2026-11-29 console).  Run against the actual KING source. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../mednafen/pcfx/pcfx_env.c"
#include "../mednafen/pcfx/king.c"
void SoundBox_SetKINGADPCMControl(uint32 value) {(void)value;}
static king_t test;
/* put the line at `fp` clocks into KING's BG fetch period (fp 0: KING_FETCH_LEAD before the active picture) */
static void at_fetch(uint32 fp)
{
 const uint32 pos = (fp + KING_LINE_CLK - KING_FETCH_LEAD) % KING_LINE_CLK;
 if(pos < 1024) { HPhase = HPHASE_ACTIVE; HPhaseCounter = 1024 - pos; fx_vce.in_hblank = 0; }
 else { assert(pos >= KING_LINE_CLK - 128); HPhase = HPHASE_HBLANK_PART4; HPhaseCounter = KING_LINE_CLK - pos; fx_vce.in_hblank = 1; }
}
int main(void)
{
 king = &test;
 king->AR = 0x0e;
 king->priority = 1;
 king->bgmode = 3;		/* BG0 256 colours: a plane in use (mode 0 fetches nothing) */
 king->MPROGControl = 1;
 memset(king->MPROGData, 0xff, sizeof(king->MPROGData));
 fx_vce.raster_counter = 100;
 at_fetch(0);
 assert(KING_LinePos() == KING_LINE_CLK - KING_FETCH_LEAD);

 /* four free dots, no other clients */
 assert(KING_KBusGrantDeadline(100,100,0,4,0,false) == 116);
 /* a write: one free dot, then the recovery: 12 clk (566 ns dense) */
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0,false) == 112);
 /* bank A: slots 0-3 fetch a BG; the write waits for slot 4; bank B (address bit 17) unaffected */
 for(int i=0;i<4;i++) king->MPROGData[i] = 0;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0,false) == 128);
 assert(KING_KRAMSlotDrainDeadline(100,100,0,1,false) == 112);
 /* outside the fetch period, and in the vertical blanking lines, no slot is taken */
 at_fetch(KING_FETCH_CLK);
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0,false) == 112);
 at_fetch(0);
 fx_vce.raster_counter = 10;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0,false) == 112);
 fx_vce.raster_counter = 100;
 /* every slot busy (a 64K BG): a write waits for the end of the fetch period... */
 for(int i=4;i<8;i++) king->MPROGData[i]=0;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0,false) == 100 + KING_FETCH_CLK + 4 + KING_KRAM_LATCH_RECOVERY);
 /* ...unless the bus was idle before it (FITTED): one grant every KING_CPU_GRANT_DOTS dots */
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0,true) == 100 + (KING_CPU_GRANT_DOTS - 1) * 4 + 4 + KING_KRAM_LATCH_RECOVERY);
 /* a BG hidden by priority fetches nothing */
 king->priority = 0;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0,false) == 112);
 puts("PASS v12: free dots, 12-clk latch, A/B isolation, fetch period, VBlank, full occupancy, spaced grants, hidden BG");
 return 0;
}

/* v23 test-harness hooks: display IDCT is not part of a K-BUS unit test. */
void IDCT(int32 *c) { (void)c; }
void RAINBOW_CompareLuma(const uint8 *luma, const uint8 *valid, uint32 *count, uint32 *diff)
{ (void)luma;(void)valid;(void)count;(void)diff; }

void j_rev_dct(int32 *c) { (void)c; }
bool RAINBOW_IsFastBackend(void) { return false; }
