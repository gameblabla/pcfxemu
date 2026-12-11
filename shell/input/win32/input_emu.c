#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "input_emu.h"
#include "input_win32.h"
#include "config.h"
#ifdef PCFX_WIN32_HAVE_SDL3
#include "pcfx_sdl3_input.h"
#else
#include <mmsystem.h>   /* WinMM joystick API (32-bit / XP-compatible build) */
#endif

extern uint8_t exit_vb;
extern uint32_t emulator_state;

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

static HWND g_hwnd;
static POINT g_prev_mouse;
static int g_mouse_valid;
static int32_t g_mouse_dx;
static int32_t g_mouse_dy;

static uint32_t g_keymap[PCFX_WIN32_PLAYERS][PCFX_WIN32_BUTTONS];
static uint32_t g_padmap[PCFX_WIN32_PLAYERS][PCFX_WIN32_BUTTONS];
static int g_pad_device[PCFX_WIN32_PLAYERS] = { PCFX_WIN32_PAD_AUTO, PCFX_WIN32_PAD_AUTO };
static int g_gamepad_enabled = 1;
static int g_stick_as_dpad = 1;

static const char* const g_button_names[PCFX_WIN32_BUTTONS] = {
    "Up", "Down", "Left", "Right",
    "I / A", "II / B", "III / C", "IV / X", "V / Y", "VI / Z",
    "Run / Start", "Select", "Mouse Left", "Mouse Right"
};

/* PC-FX pad bit for pad-button index 0..11 (Up, Down, Left, Right, I..VI,
 * Run, Select). */
static const uint16_t g_button_bits[12] = {
    256, 1024, 2048, 512,
    1, 2, 4, 8, 16, 32,
    128, 64
};

#define PAD_AXES          6
#define PAD_AXIS_DEADZONE 16000
#define PAD_CODE_COUNT    (32 + PAD_AXES * 2 + 4)

/* -------------------------------------------------------------------------
 * Gamepad backend
 *
 * Each backend fills g_pad[] once per poll: which slots are connected, their
 * buttons as a bitmask, six axes in -32768..32767 and (WinMM only) the POV
 * hat. Bindings are then tested against that cache.
 * ------------------------------------------------------------------------- */

typedef struct PadState
{
    int present;
    uint32_t buttons;
    int pov;                 /* hundredths of a degree, -1 = centred / none */
    int16_t axis[PAD_AXES];
    char name[64];
} PadState;

static PadState g_pad[PCFX_WIN32_MAX_PADS];

#ifdef PCFX_WIN32_HAVE_SDL3

/* SDL_GamepadButton order. */
static const char* const g_sdl_button_names[] = {
    "South (A)", "East (B)", "West (X)", "North (Y)", "Back", "Guide", "Start",
    "L-Stick Click", "R-Stick Click", "L Shoulder", "R Shoulder",
    "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "Misc 1",
    "R Paddle 1", "L Paddle 1", "R Paddle 2", "L Paddle 2", "Touchpad",
    "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6"
};
/* SDL_GamepadAxis order, negative then positive direction. */
static const char* const g_axis_names[PAD_AXES * 2] = {
    "L-Stick Left", "L-Stick Right", "L-Stick Up", "L-Stick Down",
    "R-Stick Left", "R-Stick Right", "R-Stick Up", "R-Stick Down",
    "L Trigger -", "L Trigger", "R Trigger -", "R Trigger"
};

static void backend_poll(void)
{
    PCFX_Win32_SDL3_Poll();
    for(int d = 0; d < PCFX_WIN32_MAX_PADS; d++)
    {
        PadState* ps = &g_pad[d];
        const char* name = PCFX_Win32_SDL3_PadName(d);
        memset(ps, 0, sizeof(*ps));
        ps->pov = -1;
        if(!name)
            continue;
        ps->present = 1;
        snprintf(ps->name, sizeof(ps->name), "%s", name);
        ps->buttons = PCFX_Win32_SDL3_PadButtonMask(d);
        for(int a = 0; a < PAD_AXES; a++)
            ps->axis[a] = (int16_t)PCFX_Win32_SDL3_PadAxis(d, a);
    }
}

static void backend_defaults(uint32_t map[PCFX_WIN32_BUTTONS])
{
    static const uint32_t def[PCFX_WIN32_BUTTONS] = {
        PCFX_PADC_BUTTON(11), PCFX_PADC_BUTTON(12), PCFX_PADC_BUTTON(13), PCFX_PADC_BUTTON(14),
        PCFX_PADC_BUTTON(0), PCFX_PADC_BUTTON(1), PCFX_PADC_BUTTON(2),
        PCFX_PADC_BUTTON(3), PCFX_PADC_BUTTON(9), PCFX_PADC_BUTTON(10),
        PCFX_PADC_BUTTON(6), PCFX_PADC_BUTTON(4),
        PCFX_PADC_BUTTON(0), PCFX_PADC_BUTTON(1)
    };
    memcpy(map, def, sizeof(def));
}

const char* PCFX_Win32_InputGamepadBackendName(void) { return "SDL3"; }
const char* PCFX_Win32_InputGamepadBackendId(void) { return "SDL3"; }

#else /* WinMM joystick backend */

static const char* const g_axis_names[PAD_AXES * 2] = {
    "Axis X-", "Axis X+", "Axis Y-", "Axis Y+", "Axis Z-", "Axis Z+",
    "Axis R-", "Axis R+", "Axis U-", "Axis U+", "Axis V-", "Axis V+"
};

static JOYCAPSA g_winmm_caps[PCFX_WIN32_MAX_PADS];
static int g_winmm_caps_ok[PCFX_WIN32_MAX_PADS];
static unsigned g_winmm_rescan;

static int16_t winmm_norm(DWORD v, UINT lo, UINT hi)
{
    if(hi <= lo)
        return 0;
    long c = (long)(((double)v - lo) * 65535.0 / (double)(hi - lo) - 32768.0);
    if(c < -32768) c = -32768;
    if(c > 32767) c = 32767;
    return (int16_t)c;
}

static void backend_poll(void)
{
    /* joyGetDevCaps is slow on some drivers; refresh it every ~2 s (or when a
     * read fails) instead of every frame. */
    int rescan = (g_winmm_rescan++ % 120) == 0;
    for(int d = 0; d < PCFX_WIN32_MAX_PADS; d++)
    {
        PadState* ps = &g_pad[d];
        UINT id = JOYSTICKID1 + d;
        memset(ps, 0, sizeof(*ps));
        ps->pov = -1;
        if(rescan)
            g_winmm_caps_ok[d] = joyGetDevCapsA(id, &g_winmm_caps[d], sizeof(g_winmm_caps[d])) == JOYERR_NOERROR;
        if(!g_winmm_caps_ok[d])
            continue;

        JOYINFOEX ji;
        memset(&ji, 0, sizeof(ji));
        ji.dwSize = sizeof(ji);
        ji.dwFlags = JOY_RETURNALL;
        if(joyGetPosEx(id, &ji) != JOYERR_NOERROR)
        {
            g_winmm_caps_ok[d] = 0;
            continue;
        }

        const JOYCAPSA* c = &g_winmm_caps[d];
        ps->present = 1;
        snprintf(ps->name, sizeof(ps->name), "%s", c->szPname[0] ? c->szPname : "Joystick");
        ps->buttons = ji.dwButtons;
        if((c->wCaps & JOYCAPS_HASPOV) && ji.dwPOV != JOY_POVCENTERED && ji.dwPOV <= 36000)
            ps->pov = (int)ji.dwPOV;
        ps->axis[0] = winmm_norm(ji.dwXpos, c->wXmin, c->wXmax);
        ps->axis[1] = winmm_norm(ji.dwYpos, c->wYmin, c->wYmax);
        if(c->wCaps & JOYCAPS_HASZ) ps->axis[2] = winmm_norm(ji.dwZpos, c->wZmin, c->wZmax);
        if(c->wCaps & JOYCAPS_HASR) ps->axis[3] = winmm_norm(ji.dwRpos, c->wRmin, c->wRmax);
        if(c->wCaps & JOYCAPS_HASU) ps->axis[4] = winmm_norm(ji.dwUpos, c->wUmin, c->wUmax);
        if(c->wCaps & JOYCAPS_HASV) ps->axis[5] = winmm_norm(ji.dwVpos, c->wVmin, c->wVmax);
    }
}

static void backend_defaults(uint32_t map[PCFX_WIN32_BUTTONS])
{
    /* WinMM button order is device-dependent; this matches the common layout. */
    static const uint32_t def[PCFX_WIN32_BUTTONS] = {
        PCFX_PADC_HAT(0), PCFX_PADC_HAT(2), PCFX_PADC_HAT(3), PCFX_PADC_HAT(1),
        PCFX_PADC_BUTTON(0), PCFX_PADC_BUTTON(1), PCFX_PADC_BUTTON(2),
        PCFX_PADC_BUTTON(3), PCFX_PADC_BUTTON(4), PCFX_PADC_BUTTON(5),
        PCFX_PADC_BUTTON(7), PCFX_PADC_BUTTON(6),
        PCFX_PADC_BUTTON(0), PCFX_PADC_BUTTON(1)
    };
    memcpy(map, def, sizeof(def));
}

const char* PCFX_Win32_InputGamepadBackendName(void) { return "WinMM joystick"; }
const char* PCFX_Win32_InputGamepadBackendId(void) { return "WinMM"; }

#endif /* PCFX_WIN32_HAVE_SDL3 */


void PCFX_Win32_InputPollPads(void)
{
    backend_poll();
}

static void gamepad_poll(void)
{
    if(!g_gamepad_enabled)
        return;
    backend_poll();
}

int PCFX_Win32_InputPadCodeValid(uint32_t code)
{
    switch(code & 0xF00u)
    {
        case 0x100: return (code & 0xFFu) < 32;
        case 0x200: return (code & 0xFFu) < PAD_AXES * 2;
        case 0x300: return (code & 0xFFu) < 4;
        default:    return 0;
    }
}

static int pad_code_active(const PadState* ps, uint32_t code)
{
    if(!ps->present || !PCFX_Win32_InputPadCodeValid(code))
        return 0;
    uint32_t n = code & 0xFFu;
    switch(code & 0xF00u)
    {
        case 0x100:
            return (ps->buttons >> n) & 1u;
        case 0x200:
        {
            int v = ps->axis[n >> 1];
            return (n & 1) ? v > PAD_AXIS_DEADZONE : v < -PAD_AXIS_DEADZONE;
        }
        case 0x300:
        {
            int pov = ps->pov;
            if(pov < 0)
                return 0;
            switch(n)
            {
                case 0: return pov > 27000 || pov < 9000;
                case 1: return pov > 0 && pov < 18000;
                case 2: return pov > 9000 && pov < 27000;
                default: return pov > 18000;
            }
        }
    }
    return 0;
}

static uint32_t pad_code_from_index(int i)
{
    if(i < 32)
        return PCFX_PADC_BUTTON(i);
    i -= 32;
    if(i < PAD_AXES * 2)
        return 0x200u | (uint32_t)i;
    return PCFX_PADC_HAT(i - PAD_AXES * 2);
}

int PCFX_Win32_InputResolvePadDevice(int player)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS)
        return -1;
    int dev = g_pad_device[player];
    if(dev == PCFX_WIN32_PAD_NONE)
        return -1;
    if(dev >= 0)
        return (dev < PCFX_WIN32_MAX_PADS && g_pad[dev].present) ? dev : -1;
    /* Auto: player N takes the Nth connected pad. */
    int seen = 0;
    for(int d = 0; d < PCFX_WIN32_MAX_PADS; d++)
    {
        if(!g_pad[d].present)
            continue;
        if(seen++ == player)
            return d;
    }
    return -1;
}

static uint16_t gamepad_pad_mask(unsigned player)
{
    if(!g_gamepad_enabled || player >= PCFX_WIN32_PLAYERS)
        return 0;
    int dev = PCFX_Win32_InputResolvePadDevice((int)player);
    if(dev < 0)
        return 0;
    const PadState* ps = &g_pad[dev];
    uint16_t mask = 0;
    for(int b = 0; b < 12; b++)
        if(pad_code_active(ps, g_padmap[player][b]))
            mask |= g_button_bits[b];
    if(g_stick_as_dpad)
    {
        if(ps->axis[0] < -PAD_AXIS_DEADZONE) mask |= g_button_bits[2];
        if(ps->axis[0] >  PAD_AXIS_DEADZONE) mask |= g_button_bits[3];
        if(ps->axis[1] < -PAD_AXIS_DEADZONE) mask |= g_button_bits[0];
        if(ps->axis[1] >  PAD_AXIS_DEADZONE) mask |= g_button_bits[1];
    }
    return mask;
}

static int gamepad_button_down(unsigned player, int button)
{
    if(!g_gamepad_enabled || player >= PCFX_WIN32_PLAYERS || button < 0 || button >= PCFX_WIN32_BUTTONS)
        return 0;
    if(button < 12)
        return (gamepad_pad_mask(player) & g_button_bits[button]) ? 1 : 0;
    int dev = PCFX_Win32_InputResolvePadDevice((int)player);
    return dev >= 0 && pad_code_active(&g_pad[dev], g_padmap[player][button]);
}

void PCFX_Win32_InputSetPadMapping(int player, int button, uint32_t code)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS || button < 0 || button >= PCFX_WIN32_BUTTONS)
        return;
    g_padmap[player][button] = PCFX_Win32_InputPadCodeValid(code) ? code : 0;
}

uint32_t PCFX_Win32_InputGetPadMapping(int player, int button)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS || button < 0 || button >= PCFX_WIN32_BUTTONS)
        return 0;
    return g_padmap[player][button];
}

void PCFX_Win32_InputPadCodeName(uint32_t code, char* out, unsigned out_size)
{
    if(!out || !out_size)
        return;
    if(!PCFX_Win32_InputPadCodeValid(code))
    {
        snprintf(out, out_size, "Unmapped");
        return;
    }
    uint32_t n = code & 0xFFu;
    switch(code & 0xF00u)
    {
        case 0x100:
#ifdef PCFX_WIN32_HAVE_SDL3
            if(n < ARRAY_SIZE(g_sdl_button_names))
            {
                snprintf(out, out_size, "%s", g_sdl_button_names[n]);
                return;
            }
#endif
            snprintf(out, out_size, "Button %u", (unsigned)n + 1);
            return;
        case 0x200:
            snprintf(out, out_size, "%s", g_axis_names[n]);
            return;
        default:
        {
            static const char* const hat[4] = { "POV Up", "POV Right", "POV Down", "POV Left" };
            snprintf(out, out_size, "%s", hat[n]);
            return;
        }
    }
}

void PCFX_Win32_InputSetPadDevice(int player, int device)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS)
        return;
    if(device != PCFX_WIN32_PAD_AUTO && device != PCFX_WIN32_PAD_NONE &&
       (device < 0 || device >= PCFX_WIN32_MAX_PADS))
        device = PCFX_WIN32_PAD_AUTO;
    g_pad_device[player] = device;
}

int PCFX_Win32_InputGetPadDevice(int player)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS)
        return PCFX_WIN32_PAD_AUTO;
    return g_pad_device[player];
}

int PCFX_Win32_InputPadDeviceName(int slot, char* out, unsigned out_size)
{
    if(slot < 0 || slot >= PCFX_WIN32_MAX_PADS || !g_pad[slot].present)
        return 0;
    if(out && out_size)
        snprintf(out, out_size, "%s", g_pad[slot].name);
    return 1;
}

uint32_t PCFX_Win32_InputPadPresentMask(void)
{
    uint32_t m = 0;
    for(int d = 0; d < PCFX_WIN32_MAX_PADS; d++)
        if(g_pad[d].present)
            m |= 1u << d;
    return m;
}

void PCFX_Win32_InputSetStickAsDpad(int enabled)
{
    g_stick_as_dpad = enabled ? 1 : 0;
}

int PCFX_Win32_InputGetStickAsDpad(void)
{
    return g_stick_as_dpad;
}

/* One bit per (pad, code index) held when capture began. */
static uint64_t g_capture_baseline[PCFX_WIN32_MAX_PADS];

void PCFX_Win32_InputPadCaptureBegin(void)
{
    backend_poll();
    for(int d = 0; d < PCFX_WIN32_MAX_PADS; d++)
    {
        g_capture_baseline[d] = 0;
        for(int i = 0; i < PAD_CODE_COUNT; i++)
            if(pad_code_active(&g_pad[d], pad_code_from_index(i)))
                g_capture_baseline[d] |= (uint64_t)1 << i;
    }
}

uint32_t PCFX_Win32_InputPadCapturePoll(void)
{
    backend_poll();
    for(int d = 0; d < PCFX_WIN32_MAX_PADS; d++)
    {
        for(int i = 0; i < PAD_CODE_COUNT; i++)
        {
            uint64_t bit = (uint64_t)1 << i;
            int active = pad_code_active(&g_pad[d], pad_code_from_index(i));
            if(!active)
                g_capture_baseline[d] &= ~bit;   /* released: may be captured next time */
            else if(!(g_capture_baseline[d] & bit))
                return pad_code_from_index(i);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */

const char* PCFX_Win32_InputButtonName(int button)
{
    if(button < 0 || button >= PCFX_WIN32_BUTTONS)
        return "?";
    return g_button_names[button];
}

void PCFX_Win32_InputSetWindow(HWND hwnd)
{
    g_hwnd = hwnd;
    PCFX_Win32_InputResetMouse();
}

void PCFX_Win32_InputResetMouse(void)
{
    g_mouse_valid = 0;
    g_mouse_dx = 0;
    g_mouse_dy = 0;
}

void PCFX_Win32_InputDefaults(void)
{
    memset(g_keymap, 0, sizeof(g_keymap));

    g_keymap[0][0] = VK_UP;
    g_keymap[0][1] = VK_DOWN;
    g_keymap[0][2] = VK_LEFT;
    g_keymap[0][3] = VK_RIGHT;
    g_keymap[0][4] = 'Z';
    g_keymap[0][5] = 'X';
    g_keymap[0][6] = 'C';
    g_keymap[0][7] = 'A';
    g_keymap[0][8] = 'S';
    g_keymap[0][9] = 'D';
    g_keymap[0][10] = VK_RETURN;
    g_keymap[0][11] = VK_RSHIFT;
    g_keymap[0][12] = 'Z';
    g_keymap[0][13] = 'X';

    g_keymap[1][0] = 'I';
    g_keymap[1][1] = 'K';
    g_keymap[1][2] = 'J';
    g_keymap[1][3] = 'L';
    g_keymap[1][4] = VK_NUMPAD1;
    g_keymap[1][5] = VK_NUMPAD2;
    g_keymap[1][6] = VK_NUMPAD3;
    g_keymap[1][7] = VK_NUMPAD4;
    g_keymap[1][8] = VK_NUMPAD5;
    g_keymap[1][9] = VK_NUMPAD6;
    g_keymap[1][10] = VK_NUMPAD0;
    g_keymap[1][11] = VK_DECIMAL;
    g_keymap[1][12] = VK_NUMPAD1;
    g_keymap[1][13] = VK_NUMPAD2;

    for(int i = 0; i < PCFX_WIN32_BUTTONS && i < 19; i++)
        option.config_buttons[i] = g_keymap[0][i];

    for(int p = 0; p < PCFX_WIN32_PLAYERS; p++)
    {
        backend_defaults(g_padmap[p]);
        g_pad_device[p] = PCFX_WIN32_PAD_AUTO;
    }
    g_stick_as_dpad = 1;
}

void PCFX_Win32_InputSetMapping(int player, int button, uint32_t vk)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS || button < 0 || button >= PCFX_WIN32_BUTTONS)
        return;
    g_keymap[player][button] = vk;
    if(player == 0 && button < 19)
        option.config_buttons[button] = vk;
}

uint32_t PCFX_Win32_InputGetMapping(int player, int button)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS || button < 0 || button >= PCFX_WIN32_BUTTONS)
        return 0;
    return g_keymap[player][button];
}

void PCFX_Win32_InputVKName(uint32_t vk, char* out, unsigned out_size)
{
    if(!out || !out_size)
        return;
    if(!vk)
    {
        snprintf(out, out_size, "Unmapped");
        return;
    }

    UINT scan = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    LONG lparam = (LONG)(scan << 16);
    switch(vk)
    {
        case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
        case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
        case VK_INSERT: case VK_DELETE:
        case VK_DIVIDE: case VK_NUMLOCK:
            lparam |= 0x01000000;
            break;
        default:
            break;
    }
    if(GetKeyNameTextA(lparam, out, (int)out_size) <= 0)
        snprintf(out, out_size, "VK 0x%02lX", (unsigned long)vk);
}

void PCFX_Win32_InputSetGamepadEnabled(int enabled)
{
    g_gamepad_enabled = enabled ? 1 : 0;
}

int PCFX_Win32_InputGetGamepadEnabled(void)
{
    return g_gamepad_enabled;
}

static int key_down(uint32_t vk)
{
    if(!vk)
        return 0;
    return (GetAsyncKeyState((int)vk) & 0x8000) ? 1 : 0;
}

int PCFX_Win32_InputButtonDown(int player, int button)
{
    if(player < 0 || player >= PCFX_WIN32_PLAYERS || button < 0 || button >= PCFX_WIN32_BUTTONS)
        return 0;
    gamepad_poll();
    return key_down(g_keymap[player][button]) || gamepad_button_down((unsigned)player, button);
}

void Read_General_Input(void)
{
    if(key_down(VK_F12))
        exit_vb = 1;

    gamepad_poll();

    if(!g_hwnd)
        return;

    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(g_hwnd, &pt);
    if(g_mouse_valid)
    {
        g_mouse_dx = pt.x - g_prev_mouse.x;
        g_mouse_dy = pt.y - g_prev_mouse.y;
    }
    else
    {
        g_mouse_dx = 0;
        g_mouse_dy = 0;
        g_mouse_valid = 1;
    }
    g_prev_mouse = pt;
}

uint16_t Read_Pad_Input_Player(unsigned player)
{
    if(player >= PCFX_WIN32_PLAYERS)
        return 0;

    uint16_t button = 0;
    for(int i = 0; i < 12; i++)
    {
        if(key_down(g_keymap[player][i]))
            button |= g_button_bits[i];
    }
    button |= gamepad_pad_mask(player);
    return button;
}

uint16_t Read_Pad_Input(void)
{
    return Read_Pad_Input_Player(0);
}

int32_t Read_Mouse_X(void)
{
    return g_mouse_dx;
}

int32_t Read_Mouse_Y(void)
{
    return g_mouse_dy;
}

uint16_t Read_Mouse_buttons(void)
{
    uint16_t button = 0;
    if(key_down(g_keymap[0][12]) || (GetAsyncKeyState(VK_LBUTTON) & 0x8000))
        button |= 1;
    if(key_down(g_keymap[0][13]) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000))
        button |= 2;
    if(gamepad_button_down(0, 12))
        button |= 1;
    if(gamepad_button_down(0, 13))
        button |= 2;
    return button;
}
