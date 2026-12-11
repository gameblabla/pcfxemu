#ifndef PCFX_WIN32_SDL3_INPUT_H
#define PCFX_WIN32_SDL3_INPUT_H

/* SDL3 gamepad input for the 64-bit Win32 (Win64) PCFXEmu frontend.
 *
 * The native frontend keeps its own window, D3D11/GDI video and WASAPI/waveOut
 * audio; SDL3 is the gamepad source, OR-combined with the keyboard path in
 * shell/input/win32/input_emu.c. This mirrors how GP32emu ships a native Win64
 * frontend that uses SDL3 purely for joystick input. SDL3 natively covers
 * XInput/DirectInput/HID controllers, so no separate XInput code is needed.
 *
 * Everything here is compiled only when PCFX_WIN32_HAVE_SDL3 is defined
 * (the 64-bit build of Makefile.win32). The 32-bit legacy build uses the WinMM
 * joystick API instead, since modern SDL3 does not run on Windows XP.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialise the SDL3 gamepad subsystem and open any already-connected pads.
 * Returns 1 when SDL3 gamepad input is available, 0 otherwise. Safe to call
 * more than once; a failed init leaves every other entry point a no-op. */
int  PCFX_Win32_SDL3_Init(void);

/* Release open gamepads and shut the SDL3 subsystem down. */
void PCFX_Win32_SDL3_Shutdown(void);

/* Pump SDL events (handling gamepad hotplug) and refresh gamepad state.
 * Call once per input frame before reading pad buttons. */
void PCFX_Win32_SDL3_Poll(void);

/* Raw access to device slots 0..PCFX_WIN32_MAX_PADS-1. Slot numbers are
 * stable while a pad stays connected. The PC-FX mapping (bindings, which pad
 * drives which player) lives in shell/input/win32/input_emu.c. */
int         PCFX_Win32_SDL3_PadPresent(int slot);
const char *PCFX_Win32_SDL3_PadName(int slot);          /* NULL if empty */
uint32_t    PCFX_Win32_SDL3_PadButtonMask(int slot);    /* bit n = SDL_GamepadButton n */
int         PCFX_Win32_SDL3_PadAxis(int slot, int axis); /* SDL_GamepadAxis, -32768..32767 */

/* 1 if SDL delivered a quit request (e.g. via an SDL_EVENT_QUIT), else 0.
 * The native window normally owns shutdown, so this is a fallback only. */
int  PCFX_Win32_SDL3_QuitRequested(void);

/* One-line status string suitable for the About box / log. */
const char *PCFX_Win32_SDL3_Status(void);

#ifdef __cplusplus
}
#endif

#endif /* PCFX_WIN32_SDL3_INPUT_H */
