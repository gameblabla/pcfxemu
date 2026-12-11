/*
 * PC-FX CD-ROM seek delay.  Two disc media profiles: pressed (retail, default) and CD-R (burned discs, the lab model);
 * see PCFX_GetCDMedia().  The PCE spiral/zone model supplies the head-travel curve for both.
 */
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
#include "seektime_pcfx.h"

typedef struct
{
    int sec_per_revolution;
    int sec_start;
    int sec_end;
    float rotation_ms_1x;
} PCFXSectorGroup;

#define PCFX_NUM_SECTOR_GROUPS 14
#define PCFX_HARDWARE_CALIBRATION 0.60f

static const PCFXSectorGroup pcfx_sector_groups[PCFX_NUM_SECTOR_GROUPS] =
{
    { 10,      0,  12572, 133.47f },
    { 11,  12573,  30244, 146.82f },
    { 12,  30245,  49523, 160.17f },
    { 13,  49524,  70408, 173.51f },
    { 14,  70409,  92900, 186.86f },
    { 15,  92901, 116998, 200.21f },
    { 16, 116999, 142703, 213.56f },
    { 17, 142704, 170014, 226.90f },
    { 18, 170015, 198932, 240.25f },
    { 19, 198933, 229456, 253.60f },
    { 20, 229457, 261587, 266.95f },
    { 21, 261588, 295324, 280.29f },
    { 22, 295325, 330668, 293.64f },
    { 23, 330669, 333012, 306.99f }
};

static int pcfx_find_sector_group(int sector_num)
{
    if(sector_num < 0)
        sector_num = 0;

    for(int i = 0; i < PCFX_NUM_SECTOR_GROUPS; i++)
        if(sector_num >= pcfx_sector_groups[i].sec_start && sector_num <= pcfx_sector_groups[i].sec_end)
            return i;

    return PCFX_NUM_SECTOR_GROUPS - 1;
}

int PCFX_CDSectorsPerRevolution(int sector)
{
    return pcfx_sector_groups[pcfx_find_sector_group(sector)].sec_per_revolution;
}

static float pcfx_track_delta(int start_sector, int target_sector)
{
    const int start_index = pcfx_find_sector_group(start_sector);
    const int target_index = pcfx_find_sector_group(target_sector);
    float track_difference;

    if(target_index == start_index)
    {
        track_difference = (float)abs(target_sector - start_sector) / (float)pcfx_sector_groups[target_index].sec_per_revolution;
    }
    else if(target_index > start_index)
    {
        track_difference = (float)(pcfx_sector_groups[start_index].sec_end - start_sector) / (float)pcfx_sector_groups[start_index].sec_per_revolution;
        track_difference += (float)(target_sector - pcfx_sector_groups[target_index].sec_start) / (float)pcfx_sector_groups[target_index].sec_per_revolution;
        track_difference += 1606.48f * (float)(target_index - start_index - 1);
    }
    else
    {
        track_difference = (float)(start_sector - pcfx_sector_groups[start_index].sec_start) / (float)pcfx_sector_groups[start_index].sec_per_revolution;
        track_difference += (float)(pcfx_sector_groups[target_index].sec_end - target_sector) / (float)pcfx_sector_groups[target_index].sec_per_revolution;
        track_difference += 1606.48f * (float)(start_index - target_index - 1);
    }

    if(track_difference < 0.0f)
        track_difference = -track_difference;
    return track_difference;
}

/*
 * Return the PCE head-travel curve scaled to the value that matched PC-FX
 * hardware in the Queen of Queens side-by-side comparison. The read-delay
 * plumbing applies this only to image-backed PC-FX drives.
 */
/* ---- measured seek model ---------------------------------------------------------------------
 * DIAG5 lab on a real PC-FX (NEC CD-ROM DRIVE:FX 1.1), 8-sector reads inside the 1350..17500 area.  Total
 * read time minus ~16 fields of command latency minus the transfer gives the positioning time below, in
 * fields (1/60 s).  The drive is MUCH slower than the earlier retail calibration (long forward seeks
 * 1.5-2.6 s; short backward seeks ~0.1 s; outward seeks slower than inward ones).  Points are
 * (sector distance, fields); linear in between.  PCFXEMU_CD_SEEK_OLD=1 selects the old calibration. */
typedef struct { float d; float f; } SeekNode;
static const SeekNode seek_fwd[] = {            /* target ahead of the head */
    { 0, 0 }, { 64, 0 }, { 90, 12 }, { 1000, 50 }, { 4000, 95 }, { 8000, 95 }, { 16100, 100 }, { 120000, 190 }, { 330000, 320 } };
static const SeekNode seek_back[] = {           /* target behind the head (also: re-reading what was just read) */
    { 0, 4.5f }, { 1, 4.5f }, { 300, 12 }, { 8000, 33 }, { 12300, 40 }, { 16200, 30 }, { 120000, 90 }, { 330000, 150 } };

static float seek_interp(const SeekNode *n, int count, float d)
{
    for(int i = 1; i < count; i++)
        if(d <= n[i].d)
            return n[i - 1].f + (n[i].f - n[i - 1].f) * (d - n[i - 1].d) / (n[i].d - n[i - 1].d);
    return n[count - 1].f;
}

static float PCFX_CDSeekMS_Old(int start_sector, int target_sector);

/* ---- disc media profile ---------------------------------------------------------------------------
 * The measured model above came from burned CD-Rs (DIAG5, the FE_game labs).  A CD-R's weaker reflection makes the
 * same drive seek, lock and settle far more slowly than on a pressed disc: retail games load much faster on a console
 * than those lab figures predict (Queen of Queens' boot and loads, PDG's 60 fps capture of a retail console, 2026-11).
 * PCFX_CD_MEDIA_PRESSED (default) uses PDG's retail fit; PCFX_CD_MEDIA_CDR the lab model.  PCFXEMU_CD_MEDIA=cdr|pressed
 * or PCFX_SetCDMedia() selects. */
static int cd_media = -1;

void PCFX_SetCDMedia(int media)
{
    cd_media = media == PCFX_CD_MEDIA_CDR ? PCFX_CD_MEDIA_CDR : PCFX_CD_MEDIA_PRESSED;
}

int PCFX_GetCDMedia(void)
{
    if(cd_media < 0)
    {
        const char *e = getenv("PCFXEMU_CD_MEDIA");
        cd_media = (e && (e[0] == 'c' || e[0] == 'C')) ? PCFX_CD_MEDIA_CDR : PCFX_CD_MEDIA_PRESSED;
    }
    return cd_media;
}

/* Dave Shadoff's PC Engine seek curve exactly as PDG's seektime_pce.cpp computes it (its integer divisions included):
 * the retail table below is indexed by its values. */
static float pce_curve_ms(int start_sector, int target_sector)
{
    const int si = pcfx_find_sector_group(start_sector), ti = pcfx_find_sector_group(target_sector);
    const int d = abs(target_sector - start_sector);
    float tracks;
    if(ti == si)
        tracks = (float)(d / pcfx_sector_groups[ti].sec_per_revolution);
    else if(ti > si)
        tracks = (float)((pcfx_sector_groups[si].sec_end - start_sector) / pcfx_sector_groups[si].sec_per_revolution
               + (target_sector - pcfx_sector_groups[ti].sec_start) / pcfx_sector_groups[ti].sec_per_revolution)
               + 1606.48f * (float)(ti - si - 1);
    else
        tracks = (float)((start_sector - pcfx_sector_groups[si].sec_start) / pcfx_sector_groups[si].sec_per_revolution
               + (pcfx_sector_groups[ti].sec_end - target_sector) / pcfx_sector_groups[ti].sec_per_revolution)
               + 1606.48f * (float)(si - ti - 1);
    const float rot = pcfx_sector_groups[ti].rotation_ms_1x;
    if(d <= 3) return 100.0f + rot * 0.75f;
    if(d < 7) return 150.0f + rot * 0.75f;
    if(tracks <= 80.0f) return 283.0f + rot * 0.75f;
    if(tracks <= 160.0f) return 366.0f + rot * 0.75f;
    if(tracks <= 644.0f) return 366.0f + rot * 0.75f + (tracks - 161.0f) * 16.66f / 80.0f;
    return 600.0f + rot * 0.5f + (tracks - 644.0f) * 16.66f / 195.0f;
}

/* Retail (pressed disc) seek: PDG pcfx-pdg-mednafen scsicd.cpp, pcfx.cd_seek_model 1 (2026-11-27/30).  x is the PC Engine
 * curve for this seek less its value for a same-spot read; rows are console figures from PDG's diagnostic discs D1/D5 and,
 * for 2000..21000 sectors, nine Queen of Queens load gaps on a retail console (every gap within 0.1 s).  Linear between
 * rows, extrapolated past the last. */
static float PCFX_CDSeekMS_Pressed(int start_sector, int target_sector)
{
    static const float fwd[][2] = { { 0, 0 }, { 183, 140 }, { 285, 215 }, { 592, 240 }, { 678, 494 }, { 1003, 542 }, { 1283, 667 } };
    static const float back[][2] = { { 0, 110 }, { 183, 140 }, { 274, 228 }, { 530, 582 }, { 1183, 786 } };
    const bool is_back = target_sector < start_sector;
    const float (*t)[2] = is_back ? back : fwd;
    const int n = is_back ? 5 : 7;
    float x = pce_curve_ms(start_sector, target_sector) - pce_curve_ms(start_sector, start_sector);
    int i = 1;
    if(x < 0.0f) x = 0.0f;
    while(i < n - 1 && x > t[i][0]) i++;
    return t[i - 1][1] + (x - t[i - 1][0]) * (t[i][1] - t[i - 1][1]) / (t[i][0] - t[i - 1][0]);
}

float PCFX_CDSeekMS(int start_sector, int target_sector)
{
    if(PCFX_GetCDMedia() == PCFX_CD_MEDIA_PRESSED)
        return PCFX_CDSeekMS_Pressed(start_sector, target_sector);
    static int model = -1;
    if(model < 0)
    {
        const char *e = getenv("PCFXEMU_CD_SEEK_OLD");
        model = (e && e[0] && e[0] != '0') ? 0 : 1;
    }
    if(!model)
        return PCFX_CDSeekMS_Old(start_sector, target_sector);

    const int delta = target_sector - start_sector;
    float fields;
    if(delta > 0)
        fields = seek_interp(seek_fwd, (int)(sizeof(seek_fwd) / sizeof(seek_fwd[0])), (float)delta);
    else
        fields = seek_interp(seek_back, (int)(sizeof(seek_back) / sizeof(seek_back[0])), (float)(-delta));
    static float scale = -1.0f;
    if(scale < 0.0f) { const char *e = getenv("PCFXEMU_CD_SEEK_SCALE"); scale = (e && e[0]) ? (float)atof(e) / 100.0f : 0.90f; }
    return fields * scale * (1000.0f / 60.0f);
}

static float PCFX_CDSeekMS_Old(int start_sector, int target_sector)
{
    const int sector_delta = abs(target_sector - start_sector);
    const int target_group = pcfx_find_sector_group(target_sector);
    const float tracks = pcfx_track_delta(start_sector, target_sector);
    const float rotation_ms = pcfx_sector_groups[target_group].rotation_ms_1x;
    float milliseconds;

    if(sector_delta <= 3)
        milliseconds = (6.0f * 1000.0f / 60.0f) + rotation_ms * 0.75f;
    else if(sector_delta < 7)
        milliseconds = (9.0f * 1000.0f / 60.0f) + rotation_ms * 0.75f;
    else if(tracks <= 80.0f)
        milliseconds = (17.0f * 1000.0f / 60.0f) + rotation_ms * 0.75f;
    else if(tracks <= 160.0f)
        milliseconds = (22.0f * 1000.0f / 60.0f) + rotation_ms * 0.75f;
    else if(tracks <= 644.0f)
        milliseconds = (22.0f * 1000.0f / 60.0f) + rotation_ms * 0.75f +
                       (tracks - 161.0f) * 16.66f / 80.0f;
    else
        milliseconds = (36.0f * 1000.0f / 60.0f) + rotation_ms * 0.50f +
                       (tracks - 644.0f) * 16.66f / 195.0f;

    return milliseconds * PCFX_HARDWARE_CALIBRATION;
}
