/* Opt-in KRAM grant scheduler invariants. Run against the actual KING source. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../mednafen/pcfx/king.c"
void SoundBox_SetKINGADPCMControl(uint32 value) {(void)value;}
static king_t test;
int main(void)
{
 king = &test;
 king->AR = 0x0e;
 king->priority = 1;
 king->MPROGControl = 1;
 memset(king->MPROGData, 0xff, sizeof(king->MPROGData));
 HPhase = HPHASE_ACTIVE;
 HPhaseCounter = 1024;
 fx_vce.in_hblank = 0;
 fx_vce.raster_counter = 100;		/* BG fetch only steals slots in raster 22..261 (DIAG7 K2) */

 /* ---- memory-mapped (ST.H / ST.W to 0xBC000000) path: the original 4-grant model, kept until DIAG9 K12 measures it ---- */
 king_kram_write_mapped = 1;
 /* Four dot grants at 4 clocks each, no other clients. */
 assert(KING_KBusGrantDeadline(100,100,0,4,0) == 116);
 assert(KING_KBusGrantDeadline(100,100,1,4,1) == 116);
 /* Bank A: four BG requests, then four slots available for CPU. */
 for(int i=0;i<4;i++) king->MPROGData[i] = 0;
 assert(KING_KBusGrantDeadline(100,100,0,4,0) == 132);
 /* Bank B is independent; unoccupied A slots do not burden B. */
 assert(KING_KBusGrantDeadline(100,100,0,4,1) == 116);
 /* Putting ALU work between writes hides the latch drain. */
 HPhaseCounter = 988;
 assert(KING_KBusGrantDeadline(136,136,0,4,0) == 164);
 HPhaseCounter = 1024;
 /* No BG consumption in horizontal blanking, nor in the vertical blanking lines. */
 fx_vce.in_hblank=1;
 assert(KING_KBusGrantDeadline(100,100,0,4,0) == 116);
 fx_vce.in_hblank=0;
 fx_vce.raster_counter = 10;
 assert(KING_KBusGrantDeadline(100,100,0,4,0) == 116);
 fx_vce.raster_counter = 100;
 /* Full BG occupancy: only the fitted CPU grant every KING_CPU_GRANT_DOTS (64) dots gets through (DIAG12 K18). */
 for(int i=4;i<8;i++) king->MPROGData[i]=0;
 assert(KING_KBusGrantDeadline(100,100,0,4,0) == 100 + 255 * 4 + 4);	/* grants at dots 63, 127, 191, 255 */

 /* ---- OUT.H path (DIAG12 K18 on a console): ONE free dot grant to start, then KING_KRAM_LATCH_RECOVERY (4) clocks:
  *      dense OUT.H 378 ns = 8 clk, 100 -> 108 with no BG. ---- */
 king_kram_write_mapped = 0;
 memset(king->MPROGData, 0xff, sizeof(king->MPROGData));
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0) == 108);
 assert(KING_KRAMSlotDrainDeadline(100,100,1,1) == 108);
 for(int i=0;i<4;i++) king->MPROGData[i] = 0;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0) == 124);	/* four busy slots, then the grant, then the recovery */
 assert(KING_KRAMSlotDrainDeadline(100,100,0,1) == 108);	/* bank B (address bit 17) unaffected */
 HPhaseCounter = 988;
 assert(KING_KRAMSlotDrainDeadline(136,136,0,0) == 156);
 HPhaseCounter = 1024;
 fx_vce.in_hblank=1;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0) == 108);
 fx_vce.in_hblank=0;
 fx_vce.raster_counter = 10;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0) == 108);
 fx_vce.raster_counter = 100;
 for(int i=4;i<8;i++) king->MPROGData[i]=0;
 assert(KING_KRAMSlotDrainDeadline(100,100,0,0) == 100 + 63 * 4 + 4 + KING_KRAM_LATCH_RECOVERY);	/* grant at dot 63 */
 puts("PASS v12: slot grant / A-B isolation / overlap / HBlank / VBlank / full occupancy (4-grant scheduler and OUT.H 1-grant+4)");
 return 0;
}

/* v23 test-harness hooks: display IDCT is not part of a K-BUS unit test. */
void IDCT(int32 *c) { (void)c; }
void RAINBOW_CompareLuma(const uint8 *luma, const uint8 *valid, uint32 *count, uint32 *diff)
{ (void)luma;(void)valid;(void)count;(void)diff; }

void j_rev_dct(int32 *c) { (void)c; }
bool RAINBOW_IsFastBackend(void) { return false; }
