#ifndef PCFX_WIN32_INPUT_H
#define PCFX_WIN32_INPUT_H

#include <stdint.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PCFX_WIN32_PLAYERS 2
#define PCFX_WIN32_BUTTONS 14

const char* PCFX_Win32_InputButtonName(int button);
void PCFX_Win32_InputDefaults(void);
void PCFX_Win32_InputSetMapping(int player, int button, uint32_t vk);
uint32_t PCFX_Win32_InputGetMapping(int player, int button);
void PCFX_Win32_InputVKName(uint32_t vk, char* out, unsigned out_size);
void PCFX_Win32_InputSetWindow(HWND hwnd);
void PCFX_Win32_InputResetMouse(void);

/* Gamepad input.
 *
 * The 64-bit build reads pads through SDL3 (XInput/DirectInput/HID); the
 * 32-bit XP-compatible build uses the WinMM joystick API, since modern SDL3
 * does not run on Windows XP. Both feed the same binding layer: every PC-FX
 * button of each player has one gamepad binding (a button, an axis direction
 * or a hat direction), and each player reads one pad (Auto = the player's
 * Nth connected pad, None, or a specific pad slot). */
#define PCFX_WIN32_MAX_PADS  8
#define PCFX_WIN32_PAD_AUTO  (-1)
#define PCFX_WIN32_PAD_NONE  (-2)

/* Binding codes. 0 = unbound. */
#define PCFX_PADC_BUTTON(n)     (0x100u | (uint32_t)(n))
#define PCFX_PADC_AXIS(a, pos)  (0x200u | ((uint32_t)(a) << 1) | ((pos) ? 1u : 0u))
#define PCFX_PADC_HAT(d)        (0x300u | (uint32_t)(d))   /* 0 up, 1 right, 2 down, 3 left */

void PCFX_Win32_InputSetGamepadEnabled(int enabled);
int  PCFX_Win32_InputGetGamepadEnabled(void);
const char* PCFX_Win32_InputGamepadBackendName(void);
/* Short id for config sections ("SDL3" / "WinMM"): binding codes of one
 * backend mean nothing to the other. */
const char* PCFX_Win32_InputGamepadBackendId(void);

void     PCFX_Win32_InputSetPadMapping(int player, int button, uint32_t code);
uint32_t PCFX_Win32_InputGetPadMapping(int player, int button);
void     PCFX_Win32_InputPadCodeName(uint32_t code, char* out, unsigned out_size);
int      PCFX_Win32_InputPadCodeValid(uint32_t code);

void PCFX_Win32_InputSetPadDevice(int player, int device);  /* AUTO, NONE or slot */
int  PCFX_Win32_InputGetPadDevice(int player);
/* Slot actually read for a player right now, or -1. */
int  PCFX_Win32_InputResolvePadDevice(int player);
/* 1 and the pad's name if slot is connected, else 0. */
int  PCFX_Win32_InputPadDeviceName(int slot, char* out, unsigned out_size);
uint32_t PCFX_Win32_InputPadPresentMask(void);

void PCFX_Win32_InputSetStickAsDpad(int enabled);
int  PCFX_Win32_InputGetStickAsDpad(void);

/* Refresh pad state (hotplug included); the dialogs call this from a timer. */
void PCFX_Win32_InputPollPads(void);
/* Binding capture: Begin records what is already held on every pad, then
 * Poll returns the first binding that becomes active afterwards, or 0. */
void     PCFX_Win32_InputPadCaptureBegin(void);
uint32_t PCFX_Win32_InputPadCapturePoll(void);

int PCFX_Win32_InputButtonDown(int player, int button);

#ifdef __cplusplus
}
#endif

#endif
