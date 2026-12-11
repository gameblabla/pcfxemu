#ifndef __PCFX_SEEKTIME_PCFX_H
#define __PCFX_SEEKTIME_PCFX_H

#ifdef __cplusplus
extern "C" {
#endif

float PCFX_CDSeekMS(int start_sector, int target_sector);
/* Disc media: drive timing differs a lot between pressed (retail) discs and burned CD-Rs. */
enum { PCFX_CD_MEDIA_PRESSED = 0, PCFX_CD_MEDIA_CDR = 1 };
void PCFX_SetCDMedia(int media);
int PCFX_GetCDMedia(void);
int PCFX_CDSectorsPerRevolution(int sector);

#ifdef __cplusplus
}
#endif

#endif
