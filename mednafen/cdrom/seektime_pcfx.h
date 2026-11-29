#ifndef __PCFX_SEEKTIME_PCFX_H
#define __PCFX_SEEKTIME_PCFX_H

#ifdef __cplusplus
extern "C" {
#endif

float PCFX_CDSeekMS(int start_sector, int target_sector);
int PCFX_CDSectorsPerRevolution(int sector);

#ifdef __cplusplus
}
#endif

#endif
