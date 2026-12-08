#ifndef __PCFX_TIMER_H
#define __PCFX_TIMER_H

#ifdef __cplusplus
extern "C" {
#endif


void FXTIMER_Write16(uint32 A, uint16 V, const v810_timestamp_t timestamp);
uint16 FXTIMER_Read16(uint32 A, const v810_timestamp_t timestamp);
uint8 FXTIMER_Read8(uint32 A, const v810_timestamp_t timestamp);
v810_timestamp_t FXTIMER_Update(const v810_timestamp_t timestamp);
void FXTIMER_ResetTS(int32 ts_base);
int32 FXTIMER_LastFire(void);  /* the timestamp the counter last reached zero at */
void FXTIMER_Reset(void);

void FXTIMER_Init(void);
void PCFXTIMER_GetControlPeriod(unsigned *ctrl, unsigned *per);

int FXTIMER_StateAction(StateMem *sm, int load, int data_only);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif
