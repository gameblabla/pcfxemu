#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../mednafen/pcfx/soundbox.c"
static unsigned fetches[2];
v810_timestamp_t KING_Update(const v810_timestamp_t t) { return t + 1000; }
void PCFX_SetEvent(const int type, const v810_timestamp_t timestamp) {(void)type;(void)timestamp;}
void PCE_PSG_Write(PCE_PSG *p, int32 timestamp, uint8 address, uint8 value)
{(void)p;(void)timestamp;(void)address;(void)value;}
void SCSICD_SetCDDAVolume(float l,float r) {(void)l;(void)r;}
uint16 KING_GetADPCMHalfWord(int ch) { return (uint16)(0x3210 + (fetches[ch]++ << 8) + ch); }
void KING_RequestADPCMHalfWord(int ch) { SoundBox_ADPCMReceiveWord(ch, KING_GetADPCMHalfWord(ch)); }
void PCFX_RawAudio_AddDeltaADPCM(PCFX_RawAudioMixer *m, uint32 t, int32 l, int32 r)
{(void)m;(void)t;(void)l;(void)r;}
void PCE_PSG_Power(PCE_PSG *p, const int32 timestamp) {(void)p;(void)timestamp;}
void PCFX_RawAudio_ResetLevels(PCFX_RawAudioMixer *m) {(void)m;}
/* -HSYNC as king.c has it: R10 and a tick, then KING's word for this edge. */
static v810_timestamp_t now;
static void lines(unsigned n)
{
 while(n--)
 {
  now += 1365;
  SoundBox_HSync(now);
  SoundBox_ADPCMTransferHSync();
 }
}
static void control(uint16 v) { psg.ADPCMPendingControl = v; psg.ADPCMPendingValid = true; }
/* The nibble a playing channel begins its next word with. */
static unsigned rotation(void)
{
 for(unsigned n = 0; n < 40; n++)
 {
  const unsigned had = psg.ADPCMNibblesLeft[0];
  SoundBox_ADPCMUpdate(now + 700); /* the mid-line tick */
  if(psg.ADPCMNibblesLeft[0] == 3 && had != 3) return psg.ADPCMNibble;
  lines(1);
  if(psg.ADPCMNibblesLeft[0] == 3 && had == 0) return psg.ADPCMNibble;
 }
 assert(!"nothing plays");
 return 9;
}
/* The probe disc's way: channel 0 alone reset, KING's rate and R10's at once. */
static void play(unsigned rate)
{
 SoundBox_SetKINGADPCMControl(rate << 2);
 control(rate | 0x0C | 0x10); lines(2);
 control(rate | 0x0C); SoundBox_SetKINGADPCMControl(rate << 2 | 1);
}
static void stop(void) { SoundBox_SetKINGADPCMControl(0); control(0x10); lines(2); control(0); }
/* One clip of the probe: fields of sound, 30 of rest at rate 0. */
static unsigned clip(unsigned rate, unsigned fields)
{
 play(rate); lines(1);
 const unsigned before = now / 1365, r = rotation();
 lines(fields * 262 - 3 - (now / 1365 - before));
 stop(); lines(30 * 262 - 2);
 return r;
}
int main(void)
{
 SoundBox_Reset(0);
 SoundBox_SetKINGADPCMControl(3);  /* both ch, 31.47 kHz */
 assert(fetches[0] == 0 && fetches[1] == 0);
 lines(1); /* first common cycle starts on -HSYNC */
 assert(fetches[0] == 1 && fetches[1] == 1);
 assert(psg.ADPCMInputValid[0] && psg.ADPCMInputValid[1]); /* the edge's own tick came first */
 lines(1);
 assert(fetches[0] == 1 && fetches[1] == 1);
 assert(psg.ADPCMHalfWord[0] == 0x3210 && !psg.ADPCMInputValid[0]);
 assert(psg.ADPCMNibblesLeft[0] == 2); /* mid-line and this edge */
 lines(1); /* 2-HSYNC period at fastest rate */
 assert(fetches[0] == 2 && fetches[1] == 2);
 /* Last captured two bytes replace older unused bytes. */
 assert(psg.ADPCMInputWord[0] == 0x3310);
 /* Disabling one channel does not rephase the other. */
 SoundBox_SetKINGADPCMControl(2);
 lines(2);
 assert(fetches[0] == 2 && fetches[1] == 3);
 /* Both channels share a slower cycle when KING's rate asks for one: four
    lines from the last transfer on. */
 SoundBox_SetKINGADPCMControl(0x6); control(1);
 lines(3);
 assert(fetches[1] == 3);
 lines(1);
 assert(fetches[1] == 4);
 /* A simultaneous R10 reset re-establishes the common HSYNC phase. */
 psg.ADPCMHaveDelta[0] = 1; psg.ADPCMDelta[0] = 123; psg.ADPCMNibblesLeft[0] = 2;
 control(0x30); lines(1);
 assert(!psg.ADPCMTransferEstablished && psg.ADPCMNibbleWaiting);
 assert(!psg.ADPCMInputValid[0] && !psg.ADPCMInputValid[1]);
 assert(psg.ADPCMHaveDelta[0] == 0 && psg.ADPCMDelta[0] == 0 && !psg.ADPCMNibblesLeft[0]);
 lines(3);
 assert(!psg.ADPCMTransferEstablished); /* reset is still asserted */
 control(0); lines(1);
 assert(psg.ADPCMTransferEstablished);
 puts("HuC6230 shared HSYNC capture, last-word latch, rate and reset: PASS");

 /* What a console did with adpcm_test.cue, first pass, clip after clip from
    its 0x30: {rate, fields, nibble each word begins with; 9: not recorded}. */
 static const struct { unsigned rate, fields, first; } probe[] = {
  {1,18,9}, {1,120,9}, {1,18,2}, {1,459,2}, {1,18,0}, {1,459,0}, {1,18,2}, {1,459,2}, {1,18,0}, {1,459,0},
  {1,18,2}, {0,458,3}, {1,18,2}, {0,458,3}, {1,18,2}, {1,128,2}, {1,18,2}, {1,128,2}, {1,18,2} };
 SoundBox_SetKINGADPCMControl(0); control(0x30); lines(2); control(0); lines(1000);
 for(unsigned i = 0; i < sizeof(probe) / sizeof(*probe); i++)
 {
  const unsigned r = clip(probe[i].rate, probe[i].fields);
  if(probe[i].first != 9 && r != probe[i].first)
  { printf("clip %u begins words at nibble %u, a console at %u\n", i, r, probe[i].first); return 1; }
 }
 /* At one rate throughout nothing slips, whatever a channel alone does. */
 SoundBox_SetKINGADPCMControl(4); control(0x3D); lines(2); control(0x0D);
 for(unsigned i = 0; i < 50; i++)
 {
  SoundBox_SetKINGADPCMControl(4); control(0x1D); lines(2 + i % 7);
  control(0x0D); SoundBox_SetKINGADPCMControl(5); lines(1);
  assert(rotation() == 0);
  lines(i * 37 + 5);
 }
 puts("HuC6230 nibble count against the transfer cycle, as on a console: PASS");

 /* 15.73 kHz: the level gets all of a nibble's delta, half of it a tick
    early with interpolation, and changes on the second tick without. */
 for(unsigned lerp = 0; lerp < 2; lerp++)
 {
  memset(psg.ADPCMNibblesLeft, 0, 2); psg.ADPCMNibbleWaiting = false;
  psg.ADPCMControl = 1 | lerp << 2; psg.ADPCMPredictor[0] = 0; psg.StepSizeIndex[0] = 1;
  psg.ADPCMInputWord[0] = 0x0008; psg.ADPCMInputValid[0] = true; /* -17 */
  psg.ADPCMNibble = 3; psg.ADPCMNibbleTick = 1;
  psg.bigdiv = 0; SoundBox_ADPCMUpdate(now);
  assert(psg.ADPCMPredictor[0] == (lerp ? -8 : 0));
  psg.bigdiv = 0; SoundBox_ADPCMUpdate(now);
  assert(psg.ADPCMPredictor[0] == -17);
 }
 puts("HuC6230 interpolation keeps the odd bit: PASS");
 return 0;
}
