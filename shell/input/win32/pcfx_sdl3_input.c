/* SDL3 gamepad input backend for the Win64 PCFXEmu frontend.
 * See pcfx_sdl3_input.h. Compiled only when PCFX_WIN32_HAVE_SDL3 is defined. */

#include "pcfx_sdl3_input.h"
#include "input_win32.h"   /* PCFX_WIN32_MAX_PADS */

#define SDL_MAIN_HANDLED 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>   /* SDL_SetMainReady() */

#include <stdio.h>
#include <string.h>

static int          g_ready;                       /* SDL gamepad subsystem up */
static int          g_quit;                        /* SDL_EVENT_QUIT seen */
/* Stable device slots: a pad keeps its slot while it stays connected, and a
 * newly connected pad takes the lowest free slot. "Pad 1" in the UI is slot 0. */
static SDL_Gamepad *g_pads[PCFX_WIN32_MAX_PADS];
static char         g_status[128] = "SDL3 gamepad input disabled";

/* Give a freshly connected gamepad the first free device slot. */
static void assign_gamepad(SDL_JoystickID id)
{
    if(!SDL_IsGamepad(id))
        return;
    for(int p = 0; p < PCFX_WIN32_MAX_PADS; p++)
    {
        if(g_pads[p] && SDL_GetGamepadID(g_pads[p]) == id)
            return; /* already open */
    }
    for(int p = 0; p < PCFX_WIN32_MAX_PADS; p++)
    {
        if(!g_pads[p])
        {
            g_pads[p] = SDL_OpenGamepad(id);
            return;
        }
    }
}

static void remove_gamepad(SDL_JoystickID id)
{
    for(int p = 0; p < PCFX_WIN32_MAX_PADS; p++)
    {
        if(g_pads[p] && SDL_GetGamepadID(g_pads[p]) == id)
        {
            SDL_CloseGamepad(g_pads[p]);
            g_pads[p] = NULL;
        }
    }
}

int PCFX_Win32_SDL3_Init(void)
{
    if(g_ready)
        return 1;

    SDL_SetMainReady();
    /* SDL_INIT_GAMEPAD implies SDL_INIT_JOYSTICK and pulls in the event queue. */
    if(!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
    {
        const char *err = SDL_GetError();
        snprintf(g_status, sizeof(g_status), "SDL3 gamepad init failed: %s",
                 (err && err[0]) ? err : "unknown");
        return 0;
    }
    g_ready = 1;

    /* Open pads that are already connected at startup. */
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    if(ids)
    {
        for(int i = 0; i < count; i++)
            assign_gamepad(ids[i]);
        SDL_free(ids);
    }

    int opened = 0;
    for(int p = 0; p < PCFX_WIN32_MAX_PADS; p++)
        if(g_pads[p])
            opened++;
    snprintf(g_status, sizeof(g_status), "SDL3 gamepad input: %d pad%s connected",
             opened, opened == 1 ? "" : "s");
    return 1;
}

void PCFX_Win32_SDL3_Shutdown(void)
{
    if(!g_ready)
        return;
    for(int p = 0; p < PCFX_WIN32_MAX_PADS; p++)
    {
        if(g_pads[p])
        {
            SDL_CloseGamepad(g_pads[p]);
            g_pads[p] = NULL;
        }
    }
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    g_ready = 0;
    strcpy(g_status, "SDL3 gamepad input disabled");
}

void PCFX_Win32_SDL3_Poll(void)
{
    if(!g_ready)
        return;

    SDL_Event ev;
    while(SDL_PollEvent(&ev))
    {
        switch(ev.type)
        {
            case SDL_EVENT_QUIT:
                g_quit = 1;
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                assign_gamepad(ev.gdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                remove_gamepad(ev.gdevice.which);
                break;
            default:
                break;
        }
    }
    SDL_UpdateGamepads();
}

int PCFX_Win32_SDL3_PadPresent(int slot)
{
    return g_ready && slot >= 0 && slot < PCFX_WIN32_MAX_PADS && g_pads[slot] != NULL;
}

const char *PCFX_Win32_SDL3_PadName(int slot)
{
    if(!PCFX_Win32_SDL3_PadPresent(slot))
        return NULL;
    const char *name = SDL_GetGamepadName(g_pads[slot]);
    return (name && name[0]) ? name : "Gamepad";
}

uint32_t PCFX_Win32_SDL3_PadButtonMask(int slot)
{
    if(!PCFX_Win32_SDL3_PadPresent(slot))
        return 0;
    uint32_t mask = 0;
    for(int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; b++)
        if(SDL_GetGamepadButton(g_pads[slot], (SDL_GamepadButton)b))
            mask |= 1u << b;
    return mask;
}

int PCFX_Win32_SDL3_PadAxis(int slot, int axis)
{
    if(!PCFX_Win32_SDL3_PadPresent(slot) || axis < 0 || axis >= SDL_GAMEPAD_AXIS_COUNT)
        return 0;
    return SDL_GetGamepadAxis(g_pads[slot], (SDL_GamepadAxis)axis);
}

int PCFX_Win32_SDL3_QuitRequested(void)
{
    return g_quit;
}

const char *PCFX_Win32_SDL3_Status(void)
{
    return g_status;
}
