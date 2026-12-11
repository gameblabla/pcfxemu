#ifndef PCFX_GAME_PATCHES_H
#define PCFX_GAME_PATCHES_H

/* Per-game compatibility patches ("hot patches").

   A small built-in database of fixes applied to a game's code or data in
   console RAM, outside the emulated hardware: the core is not changed, the
   game simply runs slightly different instructions.  A disc is identified
   from its boot header (PC-FX:Hu_CD-ROM sector and the program header that
   follows it); a patch is applied only while the RAM it replaces holds the
   exact original bytes, and is undone the same way when switched off.

   Every frontend lists the patches in its own "Game patches" section; the
   enabled set is kept as a list of disabled patch ids, so new patches are on
   by default. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PCFXGamePatchInfo
{
 const char *id;          /* stable config key, e.g. "nnyuu-progressive" */
 const char *game;        /* game title as shown in menus */
 const char *name;        /* short patch name */
 const char *description; /* one or two sentences */
} PCFXGamePatchInfo;

unsigned PCFX_GamePatchCount(void);
const PCFXGamePatchInfo *PCFX_GamePatchGetInfo(unsigned index);

void PCFX_GamePatchSetEnabled(unsigned index, bool enabled);
bool PCFX_GamePatchGetEnabled(unsigned index);

/* True when the loaded disc is the game this patch is for. */
bool PCFX_GamePatchMatchesLoadedGame(unsigned index);
/* True when the patch is currently written into RAM. */
bool PCFX_GamePatchIsApplied(unsigned index);
/* Title of the identified game, or NULL. */
const char *PCFX_GamePatchLoadedGame(void);

/* Config helpers: comma-separated ids of the patches that are switched off.
   Unknown ids are ignored; the returned string is static. */
void PCFX_GamePatchSetDisabledList(const char *ids);
const char *PCFX_GamePatchGetDisabledList(void);

/* Bitmask form (bit n = patch n enabled) for frontends with integer config. */
uint32_t PCFX_GamePatchGetEnabledMask(void);
void PCFX_GamePatchSetEnabledMask(uint32_t mask);

/* Called by the shell (shell/emu/core.c), not by frontends. */
struct CDIF;
void PCFX_GamePatchIdentifyDiscs(struct CDIF *const *cdifs, unsigned count);
void PCFX_GamePatchForget(void);
void PCFX_GamePatchService(uint8_t *ram, size_t ram_size);

#ifdef __cplusplus
}
#endif

#endif
