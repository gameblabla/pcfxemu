/* Asynchronous, grant-fed HuC6271 block input, HBlank priority and FIFO test. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../mednafen/pcfx/pcfx_env.c"
#include "../mednafen/pcfx/king.c"
void PCFXIRQ_Assert(int source, bool value) {(void)source;(void)value;}
void SoundBox_ADPCMReceiveWord(int ch, uint16 value) {(void)ch;(void)value;}
void SoundBox_SetKINGADPCMControl(uint32 value) {(void)value;}
static unsigned decodes, bytecount, rle_starts, rle_ends, rle_runs;
static bool rainbow_enabled = true;
bool RAINBOW_IsEnabled(void) { return rainbow_enabled; }
static uint8 rle_image[8192];
void RAINBOW_RLEBegin(bool first) { (void)first; rle_starts++; }
void RAINBOW_RLEEmit(unsigned x, unsigned count, uint8 color)
{
 assert(x+count<=8192);
 memset(rle_image+x,color,count);
 rle_runs++;
}
void RAINBOW_RLEEnd(void) { rle_ends++; }

bool RAINBOW_TookMarker(void) { return false; }
void RAINBOW_DecodeBlock(bool first, bool skip)
{
 (void)first;(void)skip;
 decodes++;
 while(king->RBAsyncConsumeIndex<6u)
 {
  (void)KING_RB_Fetch();
  bytecount++;
 }
}
static king_t test;
int main(void)
{
 king=&test; king->KRAM_Mode=1;
 HPhase=HPHASE_HBLANK_PART1; HPhaseCounter=256; fx_vce.in_hblank=1;
 king->RAINBOWKRAMReadPos=0x80;
 king->RBAsyncProducerPos=0x80;
 /* 0xFF F0: palettized block, length=4, two literal bytes. */
 king->KRAM[0][0x40]=0xF0FF;
 king->KRAM[0][0x41]=0x0400;
 king->KRAM[0][0x42]=0x2211;
 /* Two inner dummy bytes and three zero guard words are captured too. */
 for(unsigned a=0x43;a<=0x46;a++) king->KRAM[0][a]=0;
 KING_RainbowAsyncStart(true,false,100);
 assert(king->RBAsyncPending && king->RBAsyncGrantAt==104);
 KING_KBusReserve(0,KBUS_REFRESH,100);
 assert(king->RBAsyncGrantAt>104);
 KING_RainbowAsyncCommit(104);
 assert(king->RBAsyncLength==0);
 const uint32 done=king->RBAsyncGrantAt;
 KING_RainbowAsyncCommit(done);
 assert(king->RBAsyncStage[0]==0xff && king->RBAsyncStage[1]==0xf0);
 assert(king->RBAsyncLength==2 && king->RBAsyncScanState==2);
 king->KRAM[0][0x40]=0xBEEF;
 /* Finish the captured block. No decoder byte is fetched from live KRAM. */
 for(unsigned i=0;i<25 && king->RBAsyncActive;i++)
 {
  assert(king->RBAsyncPending);
  KING_RainbowAsyncCommit(king->RBAsyncGrantAt);
  if(king->RBAsyncLength==6)
  {
   /* The first two RLE tokens have emitted before any dummy/guard bytes
    * arrived; this was impossible in v19. */
   assert(king->RBAsyncActive && rle_runs==2 && rle_ends==0);
   assert(rle_image[0]==1 && rle_image[1]==2 && rle_image[2]==2);
  }
 }
 assert(decodes==0 && rle_starts==1 && rle_ends==1 && rle_runs==2);
 assert(rle_image[0]==1 && rle_image[1]==2 && rle_image[2]==2);
 assert(king->RBAsyncUnderflows==0 && !king->RBAsyncActive);
 assert(king->RAINBOWKRAMReadPos==0x86);
 assert(king->RBAsyncWords==7 && king->RBAsyncLength==8);
 KING_RainbowAheadDiscard();
 /* A count token split across two separate K-BUS words cannot be emitted
  * until its stuffed count byte arrives.  F0 count=FF means 256 pixels. */
 memset(&test,0,sizeof(test));
 memset(rle_image,0,sizeof(rle_image));
 rle_starts=rle_ends=rle_runs=0;
 king->KRAM_Mode=1;
 HPhase=HPHASE_HBLANK_PART1; HPhaseCounter=256; fx_vce.in_hblank=1;
 king->RAINBOWKRAMReadPos=0x100;
 king->RBAsyncProducerPos=0x100;
 king->KRAM[0][0x80]=0xF0FF;
 king->KRAM[0][0x81]=0x0600; /* four payload bytes + two dummy */
 king->KRAM[0][0x82]=0xFF10; /* boot=10 count=FF */
 king->KRAM[0][0x83]=0x1200; /* stuffed 00, following boot=12 */
 KING_RainbowAsyncStart(true,false,200);
 for(unsigned i=0;i<3;i++)
 {
  assert(king->RBAsyncPending);
  KING_RainbowAsyncCommit(king->RBAsyncGrantAt);
 }
 assert(king->RBAsyncRLEActive && rle_runs==0);
 assert(king->RBAsyncRLECursor==4); /* split run is still pending */
 assert(king->RBAsyncPending);
 KING_RainbowAsyncCommit(king->RBAsyncGrantAt);
 assert(rle_runs==2 && rle_image[0]==1 && rle_image[255]==1);
 assert(rle_image[256]==1 && rle_image[257]==1);
 for(unsigned i=0;i<12 && king->RBAsyncActive;i++)
 {
  assert(king->RBAsyncPending);
  KING_RainbowAsyncCommit(king->RBAsyncGrantAt);
 }
 assert(!king->RBAsyncActive && rle_ends==1 && king->RBAsyncUnderflows==0);
 KING_RainbowAheadDiscard();
 /* HuC6271 disabled (Control bit 0 == 0): KING must not pull compressed words
  * from KRAM or emit RLE tokens into the back buffer. */
 memset(&test,0,sizeof(test));
 memset(rle_image,0,sizeof(rle_image));
 decodes=rle_starts=rle_ends=rle_runs=0;
 rainbow_enabled=false;
 king->KRAM_Mode=1;
 HPhase=HPHASE_HBLANK_PART1; HPhaseCounter=256; fx_vce.in_hblank=1;
 king->RAINBOWKRAMReadPos=0x80;
 king->RBAsyncProducerPos=0x80;
 king->KRAM[0][0x40]=0xF0FF;
 king->KRAM[0][0x41]=0x0400;
 king->KRAM[0][0x42]=0x2211;
 KING_RainbowAsyncStart(true,false,300);
 assert(!king->RBAsyncActive && !king->RBAsyncPending);
 assert(king->RAINBOWKRAMReadPos==0x80 && king->RBAsyncProducerPos==0x80);
 assert(decodes==0 && rle_starts==0 && rle_ends==0 && rle_runs==0);
 assert(rle_image[0]==0);
 /* Disabling HuC6271 mid-block cancels the in-flight async transfer cleanly. */
 rainbow_enabled=true;
 KING_RainbowAsyncStart(true,false,320);
 assert(king->RBAsyncActive && king->RBAsyncPending);
 rainbow_enabled=false;
 KING_RainbowAsyncCommit(king->RBAsyncGrantAt);
 assert(!king->RBAsyncActive && !king->RBAsyncPending);
 assert(rle_starts==0 && rle_ends==0 && rle_runs==0);
 rainbow_enabled=true;
 /* Physical KRAM bank isolation (HuC6272 §1.3 / AnimeFreak FX Vol. 2):
  * BG0 ROTATE occupying all 8 slots of Bank A (BGCGAddr[0] = 0 -> bit 17 == 0)
  * must NOT block RAINBOW on Page 0 Bank B (addr = 0x24000 -> bit 17 == 1),
  * while RAINBOW on Page 0 Bank A (addr = 0x04000 -> bit 17 == 0) IS preempted
  * by Bank A's active BG fetch. */
 memset(&test,0,sizeof(test));
 king->KRAM_Mode=1;
 king->PageSetting=0x0100; /* BG=page0, RAINBOW=page0 */
 king->MPROGControl=1;
 king->priority=0x101c; /* BG0 prio 4, rotate */
 king->bgmode=0x0003; /* BG0 256 colours: a plane in use (mode 0 fetches nothing) */
 king->BGCGAddr[0]=0x00; /* Bank A */
 for(unsigned i=0;i<8;i++) king->MPROGData[i]=0x020; /* BG0 ROTATE */
 for(unsigned i=8;i<16;i++) king->MPROGData[i]=0x100; /* NOP */
 HPhase=HPHASE_ACTIVE; HPhaseCounter=1024; fx_vce.in_hblank=0; fx_vce.raster_counter=60;
 /* Bank B (0x24000) on Page 0: immediate 4-clock grant during active line. */
 king->RAINBOWKRAMReadPos=0x24000u*2u;
 king->RBAsyncProducerPos=0x24000u*2u;
 king->KRAM[0][0x24000]=0xF8FF;
 KING_RainbowAsyncStart(true,false,400);
 assert(king->RBAsyncPending && king->RBAsyncGrantAt==404);
 /* Bank A (0x04000) on Page 0: blocked across the active BG fetch window. */
 KING_RainbowAsyncCancel();
 memset(king->KBusSlotSource,0,sizeof(king->KBusSlotSource));
 king->RAINBOWKRAMReadPos=0x04000u*2u;
 king->RBAsyncProducerPos=0x04000u*2u;
 king->KRAM[0][0x04000]=0xF8FF;
 KING_RainbowAsyncStart(true,false,400);
 assert(king->RBAsyncPending && king->RBAsyncGrantAt>404);
 puts("PASS v20: grant-fed partial RLE tokens, guarded completion, disable gating, bank A/B isolation, and refresh displacement");
 return 0;
}

/* v23 test-harness hooks: display IDCT is not part of a K-BUS unit test. */
void IDCT(int32 *c) { (void)c; }
void RAINBOW_CompareLuma(const uint8 *luma, const uint8 *valid, uint32 *count, uint32 *diff)
{ (void)luma;(void)valid;(void)count;(void)diff; }

void j_rev_dct(int32 *c) { (void)c; }
bool RAINBOW_IsFastBackend(void) { return false; }
