#ifndef __PCFX_KING_H
#define __PCFX_KING_H

#include "pcfx.h"

#ifdef __cplusplus
extern "C" {
#endif

void KING_StartFrame(VDC **, EmulateSpecStruct *espec);
void KING_SetPixelFormat(void);
/* Tunable VDC HSYNC-vs-KING phase. 18 is the historical uncalibrated default. */
void KING_SetVDCHSyncPhase(int ticks);
int KING_GetVDCHSyncPhase(void);
uint16 FXVCE_Read16(uint32 A);
void FXVCE_Write16(uint32 A, uint16 V);
void KING_VCEPaletteWriteAt(const v810_timestamp_t timestamp, v810_timestamp_t lands, uint16 V);

uint8 KING_Read8(const v810_timestamp_t timestamp, uint32 A);
uint16 KING_Read16(const v810_timestamp_t timestamp, uint32 A);

void KING_Write8(const v810_timestamp_t timestamp, uint32 A, uint8 V);
void KING_Write16(const v810_timestamp_t timestamp, uint32 A, uint16 V);
bool KING_IsKRAMDataWrite(uint32 A);
uint32 KING_KRAMWriteWaitCycles(const v810_timestamp_t timestamp, uint32 A);
uint16 FXVCE_ReadStatus16(const v810_timestamp_t timestamp, uint32 A);
uint32 KING_IOBusWrite(const v810_timestamp_t timestamp, uint32 A);
v810_timestamp_t KING_IOWriteLandsAt(void);
uint32 KING_IOBusRead(const v810_timestamp_t timestamp, uint32 A);
uint16 KING_SysWaitStatesRead(void);
uint32 KING_RasterAt(const v810_timestamp_t timestamp, uint32 *pos);
void KING_SysWaitStatesWrite(uint16 V);
uint32 KING_KRAMReadWaitCycles(v810_timestamp_t timestamp, uint32 A);
uint32 KING_DMAWedgeStallCycles(void);
bool KING_Init(void);
void KING_Close(void);
void KING_Reset(const v810_timestamp_t timestamp);

uint16 KING_GetADPCMHalfWord(int ch);
void KING_RequestADPCMHalfWord(int ch);
uint8 KING_MemPeek(uint32 A);
uint8 KING_RB_Fetch(void);
int KING_RB_Peek(void);
MDFN_Pixel FXVCE_GetPaletteNative(uint16 index);
void KING_SetLayerEnableMask(uint64 mask);
void KING_SetChromaFilter(bool on);
bool KING_GetChromaFilter(void);
#ifdef PCFX_HEADLESS
/* Colours on show whose red, green or blue is outside 0..255, since the last KING_TakeIllegalColors. */
typedef struct
{
 uint64 pixels;
 int excess;			/* the furthest one: how far outside, and what and where it is */
 uint32 yuv;			/* 0xYYUUVV */
 unsigned layer;		/* 0 backdrop, 1..4 KING BG0..3, 5 VDC BG, 6 VDC sprites, 7 RAINBOW */
 unsigned x, line, width;	/* x of width, line 0..239 of the field */
} KING_IllegalColors;
bool KING_SetIllegalColorCheck(bool on);	/* off by default; starts over; false: out of memory */
void KING_TakeIllegalColors(KING_IllegalColors *out);
const uint32 *KING_GetIllegalColorCounts(void);	/* pixels by 0xYYUUVV, NULL if off */
int KING_IllegalColorExcess(uint32 yuv, int rgb[3]);
#endif
int KING_StateAction(StateMem *sm, int load, int data_only);
void KING_NotifyOfBPE(bool read, bool write);
void KING_SetLogFunc(void (*logfunc)(const char *, const char *, ...));
void KING_EndFrame(v810_timestamp_t timestamp);
void KING_ResetTS(v810_timestamp_t ts_base);
v810_timestamp_t MDFN_FASTCALL KING_Update(const v810_timestamp_t timestamp);
uint32 KING_IOBusDrain(const v810_timestamp_t timestamp);
extern v810_timestamp_t KING_IOWriteIssued;

#ifdef __cplusplus
}
#endif

#endif
