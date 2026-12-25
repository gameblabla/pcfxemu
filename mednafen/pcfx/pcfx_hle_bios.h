#ifndef PCFX_HLE_BIOS_H
#define PCFX_HLE_BIOS_H

#include <stdbool.h>
#include <stdint.h>
#include "../cdrom/cdromif.h"

#ifdef __cplusplus
extern "C" {
#endif

/* V810 TRAP immediates used by the HLE BIOS ROM stubs.
 * Ranges 0x10..0x1B are already used by PCFX_PIOTrap in shell/emu/core.c. */
enum
{
    PCFX_HLE_TRAP_RESET      = 0x1C,
    PCFX_HLE_TRAP_SOFT_RESET = 0x1D,
    PCFX_HLE_TRAP_SYSFUNC    = 0x1E,
    PCFX_HLE_TRAP_FONT_ADRS  = 0x1F
};

/* Host callbacks provided by shell/emu/core.c so this module stays decoupled
 * from static emulator globals. */
typedef struct PCFX_HLEBIOSCallbacks
{
    uint8_t *ram;               /* 2 MiB main RAM */
    uint32_t ram_size;
    uint8_t *bios_rom;          /* 1 MiB BIOS ROM at 0xFFF00000 */
    uint8_t *backup_ram;        /* 32 KiB internal SRAM (compact byte view) */
    uint32_t backup_ram_size;
    uint8_t *ex_backup_ram;     /* 32 KiB FX-BMP card (compact byte view) */
    uint32_t ex_backup_ram_size;
    bool (*fxbmp_plugged)(void);
    CDIF *(*get_cd)(void);
    void (*init_hardware)(void); /* Reset VDC/KING/IRQ/timer to post-BIOS boot_exec state */
} PCFX_HLEBIOSCallbacks;

/* Populate the 1 MiB BIOSROM image with HLE entry stubs, ROM tables, clean-room
 * ANK bitmap fonts, and V810 CPU interrupt/exception vectors. */
void PCFX_HLEBIOS_BuildROM(uint8_t *bios_rom);

/* Register callbacks and mark the HLE BIOS active/inactive. */
void PCFX_HLEBIOS_Init(const PCFX_HLEBIOSCallbacks *cb);
void PCFX_HLEBIOS_Shutdown(void);
bool PCFX_HLEBIOS_IsActive(void);

/* Reset HLE runtime state (open file handles, heap, mount table) on system reset. */
void PCFX_HLEBIOS_Reset(void);

/* Handle a V810 TRAP instruction when the HLE BIOS is active.
 * Returns true if the trap was consumed by the HLE BIOS. */
bool PCFX_HLEBIOS_HandleTrap(uint32_t trap_id);

#ifdef __cplusplus
}
#endif

#endif /* PCFX_HLE_BIOS_H */
