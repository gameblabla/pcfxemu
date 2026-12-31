/* The LFO of the HuC6230 PSG against its manual (2.2.1 R08/R09, 7.2.1, 7.2.4, 7.2.7).  Periods are in clocks of the
   7.16 MHz the PSG is run with: a step of a wave takes 2 * frequency of them. */
#include <stdio.h>
#include <string.h>
#include "mednafen/mednafen.h"
#include "mednafen/sound/raw_audio.h"
#include "mednafen/hw_sound/pce_psg/pce_psg.h"

static PCE_PSG *psg;
static int32 at;
static int bad;

static void W(unsigned a, unsigned v) { PCE_PSG_Write(psg, at, a, v); }
static void run(int32 clocks) { at += clocks; W(1, 0xFF); }
static void check(const char *what, int got, int want)
{
    printf("%-4s %s: %d (want %d)\n", got == want ? "ok" : "FAIL", what, got, want);
    bad |= got != want;
}
/* wave[i] = first + i, written from address 0 as in 7.2.4 */
static void wave(unsigned ch, unsigned first)
{
    W(0, ch); W(4, 0x40); W(4, 0);
    for(unsigned i = 0; i < 32; i++) W(6, (first + i) & 31);
}
static void freq(unsigned ch, unsigned f) { W(0, ch); W(2, f & 255); W(3, f >> 8); }
static void on(unsigned ch, unsigned v) { W(0, ch); W(4, v); }
static void reset(void) { PCE_PSG_Power(psg, at); }
static int steps(unsigned ch, int32 clocks)
{
    int n = 0, last = psg->channel[ch].waveform_index;
    for(int32 i = 0; i < clocks; i++)
    {
        run(1);
        n += psg->channel[ch].waveform_index != last;
        last = psg->channel[ch].waveform_index;
    }
    return n;
}

int main(void)
{
    static PCFX_RawAudioMixer mixer;
    static const unsigned mul[4] = { 0, 1, 4, 16 };
    char what[80];

    psg = PCE_PSG_Create(&mixer, PCE_PSG_REVISION_HUC6280A);

    /* A program that never writes R09 */
    reset(); wave(1, 3); freq(1, 100); on(1, 0x9F);
    check("after a reset channel 2 stands still", steps(1, 6400), 0);
    check("and its wave was not written", psg->channel[1].waveform[0] | psg->channel[1].waveform[5], 0);
    on(0, 0); wave(0, 0); freq(0, 100); on(0, 0x9F);
    run(20000);
    check("channel 1 plays", steps(0, 6400), 32);

    /* One that clears it */
    reset(); W(9, 0); wave(1, 3); freq(1, 100); on(1, 0x9F);
    run(20000);
    check("R09 = 0: channel 2 is a tone", steps(1, 6400), 32);

    /* Held: address 0, wave protected, then a whole period */
    W(9, 0x80);
    check("LF TRG: address 0", psg->channel[1].waveform_index, 0);
    check("LF TRG: its datum", psg->channel[1].dda, 3);
    on(1, 0); W(6, 31); on(1, 0x9F);
    check("LF TRG: the wave is protected", psg->channel[1].waveform[0], 3);
    check("LF TRG: key on leaves address 0", psg->channel[1].waveform_index, 0);
    W(4, 0xDF); W(6, 9);
    check("LF TRG: direct D/A still works", psg->channel[1].dda, 9);
    W(4, 0x9F);
    freq(1, 200); W(8, 3); W(9, 1);
    check("let go: nothing before a whole step", steps(1, 2 * 200 * 3 - 1), 0);
    check("let go: then address 1", steps(1, 1), 1);
    W(8, 5); run(2 * 200 * 3);
    check("R08 counts from the next step on", steps(1, 2 * 200 * 5 * 4), 4);

    /* Depth: every datum, by the length of a step of channel 1 */
    for(unsigned ctl = 1; ctl < 4; ctl++)
        for(unsigned d = 0; d < 32; d += d == 15 || d == 16 ? 1 : 15)
        {
            reset(); W(9, 0); wave(0, 0); wave(1, d); freq(0, 1000); freq(1, 4095); W(8, 255);
            on(1, 0x80); W(9, 0x80 | ctl); on(0, 0x9F);
            run(20000);
            sprintf(what, "LF CTL %u, held datum %u: period", ctl, d);
            check(what, psg->channel[0].freq_cache / 2, 1000 + ((int)d - 16) * (int)mul[ctl]);
        }

    /* "valid only when channels 1 and 2 are both on" */
    on(1, 0); run(20000);
    check("channel 2 off: no modulation", psg->channel[0].freq_cache / 2, 1000);

    /* A whole wave of channel 2 raises and lowers channel 1 */
    reset(); W(9, 0); wave(0, 0); wave(1, 0); freq(0, 100); freq(1, 50); W(8, 4); on(1, 0x80); on(0, 0x9F); W(9, 1);
    { int lo = 9999, hi = 0;
      for(int i = 0; i < 2 * 50 * 4 * 32; i++) { run(1); int p = psg->channel[0].freq_cache / 2; if(p < lo) lo = p; if(p > hi) hi = p; }
      check("sweep: shortest period", lo, 84); check("sweep: longest", hi, 115); }

    /* Channel 1 keeps its pace however short the period */
    reset(); W(9, 0); wave(0, 0); wave(1, 16); freq(0, 2); freq(1, 4095); W(8, 255); on(1, 0x80); W(9, 0x81); W(9, 1); on(0, 0x9F);
    run(1000);
    check("period 2: every step taken", steps(0, 400), 100);

    puts(bad ? "FAIL" : "ok");
    return bad;
}
