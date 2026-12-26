/* The PSG hands its output on as differences.  Each used to be scaled and cut
   to a whole number by itself, and what was cut added up: a song of the PC-FX
   had an offset of up to a sixth of full scale.  Whatever was played, with all
   channels off the level must be 0 again. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mednafen/mednafen.h"
#include "mednafen/sound/raw_audio.h"
#include "mednafen/hw_sound/pce_psg/pce_psg.h"

int main(void)
{
    static PCFX_RawAudioMixer mixer;                       /* not enabled: adds the differences up at once */
    static const uint8 wave[32] = { 31, 31, 28, 24, 19, 17, 16, 9, 3, 0, 0, 2, 5, 9, 12, 14, 15, 18, 21, 25, 30, 31, 27, 13, 7, 4, 1, 0, 6, 11, 22, 29 };
    PCE_PSG *psg = PCE_PSG_Create(&mixer, PCE_PSG_REVISION_HUC6280A);
    int32 at = 0, worst = 0;
    unsigned ch, i, step;

    PCE_PSG_Write(psg, at, 1, 0xFF);
    for(ch = 0; ch < 6; ch++)
    {
        PCE_PSG_Write(psg, at, 0, ch);
        PCE_PSG_Write(psg, at, 4, 0x40);
        PCE_PSG_Write(psg, at, 4, 0);
        for(i = 0; i < 32; i++)
            PCE_PSG_Write(psg, at, 6, wave[(i + 5 * ch) & 31]);
        PCE_PSG_Write(psg, at, 2, 60 + 37 * ch);
        PCE_PSG_Write(psg, at, 3, 0);
        PCE_PSG_Write(psg, at, 5, ch & 1 ? 0xFC : 0xDF);
        if(ch == 5)
            PCE_PSG_Write(psg, at, 7, 0x80 | 20);
        PCE_PSG_Write(psg, at, 4, 0x80 | (31 - ch));
    }
    for(step = 0; step < 600; step++)
    {
        at += 11931;
        PCE_PSG_Write(psg, at, 8, 0);                      /* (runs it until then) */
        for(i = 0; i < 2; i++)
            if(abs(mixer.current[i]) > worst)
                worst = abs(mixer.current[i]);
    }
    for(ch = 0; ch < 6; ch++)
    {
        PCE_PSG_Write(psg, at, 0, ch);
        PCE_PSG_Write(psg, at, 4, 0);
    }
    PCE_PSG_Write(psg, at + 20000, 8, 0);
    printf("PSG level after 1 s: highest %d, all off %d %d\n", (int)worst, (int)mixer.current[0], (int)mixer.current[1]);
    if(mixer.current[0] || mixer.current[1] || worst > 6 * 31 * 128 / 6)
    {
        printf("FAIL: it should be 0, and never above %d\n", 6 * 31 * 128 / 6);
        return 1;
    }
    puts("ok");
    return 0;
}
