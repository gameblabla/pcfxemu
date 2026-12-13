/* Per-game compatibility patches, applied to console RAM from the shell.
   See pcfx_game_patches.h. */

#include "../../mednafen/pcfx/pcfx_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcfx_game_patches.h"
#include "mednafen/cdrom/cdromif.h"

#define PCFX_GAME_PATCH_MAX_SITES 4

typedef struct PCFXPatchSite
{
 uint32_t addr;          /* console RAM address */
 uint8_t len;
 uint8_t original[8];
 uint8_t patched[8];
} PCFXPatchSite;

typedef struct PCFXGameId
{
 const char *title;
 /* Boot header (PC-FX CD boot format): data-track sector 0 begins with
    "PC-FX:Hu_CD-ROM"; sector 1 is the program header.  Its first 0x40
    bytes hold the title (Shift-JIS, padded) and the program's load sector,
    sector count, load address and entry address.  Those bytes, and a hash of
    the whole 2048-byte sector, identify the disc. */
 uint8_t header_head[0x40];
 uint64_t header_fnv64;
} PCFXGameId;

typedef struct PCFXGamePatch
{
 PCFXGamePatchInfo info;
 const PCFXGameId *game;
 unsigned site_count;
 PCFXPatchSite sites[PCFX_GAME_PATCH_MAX_SITES];
} PCFXGamePatch;

/* ---- Database ---------------------------------------------------------- */

static const PCFXGameId GameNNyuu =
{
 "N-nyuu (PC-FXGA)",
 {
  /* Title "えぬにゅー" (Shift-JIS) */
  0x82, 0xf1, 0x81, 0x5b, 0x82, 0xc9, 0x82, 0xe3, 0x81, 0x5b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  /* sector 2, 0x150 sectors, load 0x8000, entry 0x8000 */
  0x02, 0x00, 0x00, 0x00, 0x50, 0x01, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
  /* maker "NHE", "たいにゃん" */
  0x4e, 0x48, 0x45, 0x00, 0x82, 0xbd, 0x82, 0xa2, 0x82, 0xc9, 0x82, 0xe1, 0x82, 0xf1, 0x00, 0x00,
 },
 0x653768f00f8b61a4ull,
};

static const PCFXGamePatch Patches[] =
{
 {
  {
   "nnyuu-progressive",
   "N-nyuu (PC-FXGA)",
   "Progressive video",
   "The game selects interlaced video (HuC6261 R00 = 0x03C2) but draws one "
   "240-line picture for both fields. Select non-interlaced output instead, "
   "so the 3D figures do not comb or shimmer when they move."
  },
  &GameNNyuu,
  2,
  {
   /* Register table loaded by the SDK's VCE init (jal 0x1BE40): R00 = 0x0002
      (interlace) -> 0x0000. */
   { 0x0001E5DC, 4, { 0x02, 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0x00, 0x00 } },
   /* Video setup at 0xA6A4: movhi 1 / movea -12350 gives r6 = 0xCFC2, the
      argument of the R00 low-byte update (mask 0xCF, value 0xC2): value
      0xC2 -> 0xC0, scan mode 10 (interlace) -> 00 (non-interlace). */
   { 0x0000A6A8, 4, { 0xC6, 0xA0, 0xC2, 0xCF }, { 0xC6, 0xA0, 0xC0, 0xCF } },
  },
 },
};

#define PATCH_COUNT (sizeof(Patches) / sizeof(Patches[0]))

/* ---- State ------------------------------------------------------------- */

static bool PatchDisabled[PATCH_COUNT];
static bool PatchApplied[PATCH_COUNT];
static const PCFXGameId *LoadedGame;

unsigned PCFX_GamePatchCount(void)
{
 return (unsigned)PATCH_COUNT;
}

const PCFXGamePatchInfo *PCFX_GamePatchGetInfo(unsigned index)
{
 return index < PATCH_COUNT ? &Patches[index].info : NULL;
}

void PCFX_GamePatchSetEnabled(unsigned index, bool enabled)
{
 if(index < PATCH_COUNT)
  PatchDisabled[index] = !enabled;
}

bool PCFX_GamePatchGetEnabled(unsigned index)
{
 return index < PATCH_COUNT && !PatchDisabled[index];
}

bool PCFX_GamePatchMatchesLoadedGame(unsigned index)
{
 return index < PATCH_COUNT && LoadedGame && Patches[index].game == LoadedGame;
}

bool PCFX_GamePatchIsApplied(unsigned index)
{
 return index < PATCH_COUNT && PatchApplied[index];
}

const char *PCFX_GamePatchLoadedGame(void)
{
 return LoadedGame ? LoadedGame->title : NULL;
}

void PCFX_GamePatchSetDisabledList(const char *ids)
{
 for(unsigned i = 0; i < PATCH_COUNT; i++)
  PatchDisabled[i] = false;
 if(!ids)
  return;
 const char *p = ids;
 while(*p)
 {
  while(*p == ',' || *p == ' ' || *p == '\t')
   p++;
  const char *e = p;
  while(*e && *e != ',' && *e != ' ' && *e != '\t')
   e++;
  const size_t n = (size_t)(e - p);
  for(unsigned i = 0; n && i < PATCH_COUNT; i++)
   if(strlen(Patches[i].info.id) == n && !memcmp(Patches[i].info.id, p, n))
    PatchDisabled[i] = true;
  p = e;
 }
}

const char *PCFX_GamePatchGetDisabledList(void)
{
 static char buf[1024];
 size_t o = 0;
 buf[0] = 0;
 for(unsigned i = 0; i < PATCH_COUNT; i++)
 {
  if(!PatchDisabled[i])
   continue;
  const size_t n = strlen(Patches[i].info.id);
  if(o + n + 2 >= sizeof(buf))
   break;
  if(o)
   buf[o++] = ',';
  memcpy(buf + o, Patches[i].info.id, n);
  o += n;
  buf[o] = 0;
 }
 return buf;
}

uint32_t PCFX_GamePatchGetEnabledMask(void)
{
 uint32_t m = 0;
 for(unsigned i = 0; i < PATCH_COUNT && i < 32; i++)
  if(!PatchDisabled[i])
   m |= 1u << i;
 return m;
}

void PCFX_GamePatchSetEnabledMask(uint32_t mask)
{
 for(unsigned i = 0; i < PATCH_COUNT && i < 32; i++)
  PatchDisabled[i] = !(mask & (1u << i));
}

/* ---- Identification ---------------------------------------------------- */

static uint64_t Fnv64(const uint8_t *p, size_t n)
{
 uint64_t h = 0xCBF29CE484222325ull;
 for(size_t i = 0; i < n; i++)
 {
  h ^= p[i];
  h *= 0x100000001B3ull;
 }
 return h;
}

static const PCFXGameId *const KnownGames[] = { &GameNNyuu };

static const PCFXGameId *IdentifyOne(CDIF *cdif)
{
 TOC toc;
 uint8_t sec0[2048], sec1[2048];

 CDIF_ReadTOC_C(cdif, &toc);
 for(unsigned t = toc.first_track; t >= 1 && t <= toc.last_track && t <= 99; t++)
 {
  if(!(toc.tracks[t].control & 0x4))
   continue;
  const int32_t lba = (int32_t)toc.tracks[t].lba;
  if(CDIF_ReadSector_C(cdif, sec0, lba, 1, true) <= 0 ||
     CDIF_ReadSector_C(cdif, sec1, lba + 1, 1, true) <= 0)
   return NULL;
  if(memcmp(sec0, "PC-FX:Hu_CD-ROM", 15))
   return NULL;

  const uint64_t h = Fnv64(sec1, sizeof(sec1));
  if(pcfx_env.gamepatch_debug)
  {
   fprintf(stderr, "[gamepatch] data track %u lba %d header fnv64=%016llx head:", t, (int)lba,
           (unsigned long long)h);
   for(unsigned i = 0; i < 0x40; i++)
    fprintf(stderr, "%s%02x", (i & 15) ? " " : "\n  ", sec1[i]);
   fprintf(stderr, "\n");
  }
  for(unsigned g = 0; g < sizeof(KnownGames) / sizeof(KnownGames[0]); g++)
   if(KnownGames[g]->header_fnv64 == h && !memcmp(KnownGames[g]->header_head, sec1, 0x40))
    return KnownGames[g];
  return NULL;
 }
 return NULL;
}

void PCFX_GamePatchForget(void)
{
 LoadedGame = NULL;
 for(unsigned i = 0; i < PATCH_COUNT; i++)
  PatchApplied[i] = false;
}

void PCFX_GamePatchIdentifyDiscs(CDIF *const *cdifs, unsigned count)
{
 PCFX_GamePatchForget();
 for(unsigned i = 0; i < count && !LoadedGame; i++)
  if(cdifs[i])
   LoadedGame = IdentifyOne(cdifs[i]);
 if(LoadedGame && pcfx_env.gamepatch_debug)
  fprintf(stderr, "[gamepatch] identified %s\n", LoadedGame->title);
}

/* ---- Applying ---------------------------------------------------------- */

static bool SiteHas(const uint8_t *ram, size_t ram_size, const PCFXPatchSite *s, const uint8_t *bytes)
{
 return (size_t)s->addr + s->len <= ram_size && !memcmp(ram + s->addr, bytes, s->len);
}

void PCFX_GamePatchService(uint8_t *ram, size_t ram_size)
{
 if(!ram)
  return;
 for(unsigned i = 0; i < PATCH_COUNT; i++)
 {
  const PCFXGamePatch *p = &Patches[i];
  const bool want = !PatchDisabled[i] && LoadedGame && p->game == LoadedGame;
  bool applied = false;
  for(unsigned k = 0; k < p->site_count; k++)
  {
   const PCFXPatchSite *s = &p->sites[k];
   if(want && SiteHas(ram, ram_size, s, s->original))
   {
    memcpy(ram + s->addr, s->patched, s->len);
    if(pcfx_env.gamepatch_debug)
     fprintf(stderr, "[gamepatch] %s: patched %06x\n", p->info.id, (unsigned)s->addr);
   }
   else if(!want && SiteHas(ram, ram_size, s, s->patched) && PatchApplied[i])
    memcpy(ram + s->addr, s->original, s->len);
   if(want && SiteHas(ram, ram_size, s, s->patched))
    applied = true;
  }
  PatchApplied[i] = applied;
 }
}
