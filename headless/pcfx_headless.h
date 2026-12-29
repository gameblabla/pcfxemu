#ifndef PCFX_HEADLESS_H
#define PCFX_HEADLESS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PCFX_Headless PCFX_Headless;
typedef void (*PCFX_HeadlessAudioCallback)(void* userdata, const int16_t* samples, uint32_t frames);

enum
{
    PCFX_PAD_A      = 1u << 0,
    PCFX_PAD_B      = 1u << 1,
    PCFX_PAD_C      = 1u << 2,
    PCFX_PAD_X      = 1u << 3,
    PCFX_PAD_Y      = 1u << 4,
    PCFX_PAD_Z      = 1u << 5,
    PCFX_PAD_SELECT = 1u << 6,
    PCFX_PAD_START  = 1u << 7,
    PCFX_PAD_UP     = 1u << 8,
    PCFX_PAD_RIGHT  = 1u << 9,
    PCFX_PAD_DOWN   = 1u << 10,
    PCFX_PAD_LEFT   = 1u << 11
};

typedef struct PCFX_HeadlessConfig
{
    const char* bios_dir;
    const char* save_dir;
    int sound_rate;
    int disable_3d_hardware; /* Nonzero disables the optional HuC6273/Aurora 3D chip. Default is enabled for every BIOS/system mode. */
    int prefer_fxga_bios; /* 0 = force PC-FX, 1 = force PC-FXGA, 2 = Auto based on media. */
    int hle_bios; /* 0 = auto (real BIOS, fallback to HLE), 1 = force HLE, 2 = real BIOS only. */
    uint32_t bios_patch_flags; /* PCFX_BIOS_PATCH_* flags; applied in memory to known original console BIOS dumps. */
    int cd_speed; /* 1, 2, 4, 8, or 16. 0 = default 2x. */
    int disable_seek_audio_delay; /* Nonzero disables TODO-marked PC-FX SEEK/audio command delays. Default is enabled. */
    int adpcm_buggy_codec_mode; /* PCFX_ADPCM_BUGGY_* when PCFX_ADPCM_COMPAT_OPTIONS is enabled. */
    int adpcm_suppress_reset_clicks; /* nonzero = suppress ADPCM channel-reset clicks. */
} PCFX_HeadlessConfig;

PCFX_Headless* pcfx_headless_create(const PCFX_HeadlessConfig* config);
void pcfx_headless_destroy(PCFX_Headless* emu);

int pcfx_headless_load_cd(PCFX_Headless* emu, const char* cd_path);
/* Load a raw PCFXBoot V810 image at RAM $8000 and start it directly. */
int pcfx_headless_load_pcfxboot(PCFX_Headless* emu, const char* boot_path);
int pcfx_headless_boot_bios(PCFX_Headless* emu);
int pcfx_headless_swap_disc(PCFX_Headless* emu, const char* cd_path);
int pcfx_headless_run_frame(PCFX_Headless* emu);
int pcfx_headless_run_frames(PCFX_Headless* emu, uint64_t frames);
int pcfx_headless_soft_reset(PCFX_Headless* emu);
void pcfx_headless_set_audio_callback(PCFX_Headless* emu, PCFX_HeadlessAudioCallback callback, void* userdata);

void pcfx_headless_set_pad(PCFX_Headless* emu, unsigned player, uint16_t buttons);
uint16_t pcfx_headless_get_pad(PCFX_Headless* emu, unsigned player);
void pcfx_headless_set_mouse(PCFX_Headless* emu, int32_t dx, int32_t dy, uint16_t buttons);
void pcfx_headless_set_controller_type(PCFX_Headless* emu, uint8_t type);
uint8_t pcfx_headless_get_controller_type(PCFX_Headless* emu);
/* Per-port controller type (port 0/1): 0 = gamepad, 1 = PC-FX mouse. */
void pcfx_headless_set_controller_type_port(PCFX_Headless* emu, unsigned port, uint8_t type);
/* plugged 0: no FX-BMP in the slot (its window reads open bus, 0xFF, and takes no writes); 1 by default */
void pcfx_headless_set_fxbmp(PCFX_Headless* emu, int plugged);
uint8_t pcfx_headless_get_controller_type_port(PCFX_Headless* emu, unsigned port);

enum
{
    PCFX_PIXEL_FORMAT_RGB565 = 1,
    PCFX_PIXEL_FORMAT_RGBA8888 = 2,
    PCFX_PIXEL_FORMAT_ARGB8888 = 3,
    PCFX_PIXEL_FORMAT_XRGB8888 = 4,
    PCFX_PIXEL_FORMAT_RGB555 = 5
};

/* Width mode only affects output conversion. Internal 21MHz mixing is lossless. */
enum { PCFX_OUTPUT_AUTO = 0, PCFX_OUTPUT_DOTS = 1, PCFX_OUTPUT_CLOCK = 2 };
void pcfx_headless_set_horizontal_width_mode(PCFX_Headless* emu, int mode);
int pcfx_headless_get_horizontal_width_mode(PCFX_Headless* emu);
/* Diagnostic analog display filter: 0=off, 1=component, 2=S-Video. Not DAC calibrated. */
void pcfx_headless_set_analog_mode(PCFX_Headless* emu, int mode);
int pcfx_headless_get_analog_mode(PCFX_Headless* emu);

/* "Illegal" colours: those shown whose Y, U and V make a red, green or blue outside 0..255. An LCD or a screenshot
 * clamps them; the console's video signal does not, and CRTs smear them. */
typedef struct PCFX_HeadlessIllegalColor
{
    uint32_t yuv;      /* 0xYYUUVV */
    int r, g, b;       /* not clamped */
    int excess;        /* how far the furthest of the three is outside 0..255 */
    uint64_t pixels;   /* output pixels shown in it */
} PCFX_HeadlessIllegalColor;

typedef struct PCFX_HeadlessIllegalFrame
{
    uint64_t pixels;                  /* illegal output pixels; 0: the rest means nothing */
    PCFX_HeadlessIllegalColor worst;  /* (its pixels: 0) */
    const char* layer;                /* where the worst is: the layer in front, */
    unsigned x, line, width;          /* x of width output pixels, line 0..239 */
} PCFX_HeadlessIllegalFrame;

/* Off by default; switching it on starts the counts over. Returns 0 if out of memory. */
int pcfx_headless_set_illegal_color_check(PCFX_Headless* emu, int enabled);
/* What was shown since the last call. */
void pcfx_headless_take_illegal_colors(PCFX_Headless* emu, PCFX_HeadlessIllegalFrame* out);
/* The most shown ones since the check went on, most pixels first. Returns how many there are in all. */
size_t pcfx_headless_top_illegal_colors(PCFX_Headless* emu, PCFX_HeadlessIllegalColor* out, size_t max);
/* Console chroma bandwidth (composite/S-Video encoder, U/V only): 1=on, 0=raw digital colour (default). */
void pcfx_headless_set_chroma_filter(PCFX_Headless* emu, int on);
int pcfx_headless_get_chroma_filter(PCFX_Headless* emu);
/* VDC HSYNC alignment in TETSU master clocks; default historical 18. */
void pcfx_headless_set_vdc_phase(PCFX_Headless* emu, int ticks);
int pcfx_headless_get_vdc_phase(PCFX_Headless* emu);
/* 0=odd field no offset, 1=even field +half scanline; not analog sync waveform. */
int pcfx_headless_get_field_half_line_offset(PCFX_Headless* emu);
const void* pcfx_headless_get_raw_pixels(const PCFX_Headless* emu,
        int* width, int* height, int* pitch_pixels);

const void* pcfx_headless_get_pixels(const PCFX_Headless* emu, int* width, int* height, int* pitch_pixels, int* pixel_format, int* bytes_per_pixel);
const uint16_t* pcfx_headless_get_rgb565(const PCFX_Headless* emu, int* width, int* height, int* pitch_pixels);
void pcfx_headless_get_display_rect(const PCFX_Headless* emu, int* x, int* y, int* width, int* height);
uint64_t pcfx_headless_frame_count(const PCFX_Headless* emu);
uint64_t pcfx_headless_audio_frame_count(const PCFX_Headless* emu);
const char* pcfx_headless_last_error(const PCFX_Headless* emu);
int pcfx_headless_using_fast_video(const PCFX_Headless* emu);
int pcfx_headless_3d_hardware_enabled(const PCFX_Headless* emu);

/* Core runtime options shared by SDL3/WASM/Win32 frontends. */
#ifndef PCFX_BIOS_PATCH_SHORTINTRO
#define PCFX_BIOS_PATCH_SHORTINTRO 0x01u
#define PCFX_BIOS_PATCH_ENGLISH 0x02u
#define PCFX_BIOS_PATCH_AUTOLAUNCH 0x04u
#endif

#ifndef PCFX_ADPCM_BUGGY_AUTO
#define PCFX_ADPCM_BUGGY_AUTO 0
#define PCFX_ADPCM_BUGGY_OFF  1
#define PCFX_ADPCM_BUGGY_ON   2
#endif

void pcfx_headless_set_bios_patches(PCFX_Headless* emu, uint32_t flags);
uint32_t pcfx_headless_get_bios_patches(PCFX_Headless* emu);
void pcfx_headless_set_hle_bios(PCFX_Headless* emu, int mode);
int pcfx_headless_get_hle_bios(PCFX_Headless* emu);
int pcfx_headless_is_using_hle_bios(const PCFX_Headless* emu);
void pcfx_headless_set_cd_speed(PCFX_Headless* emu, uint32_t speed);
uint32_t pcfx_headless_get_cd_speed(PCFX_Headless* emu);
void pcfx_headless_set_seek_audio_delay(PCFX_Headless* emu, int enabled);
/* Palette-write dots on the active line; without a call the core follows PCFX_PALETTE_DOTS (default on). */
void pcfx_headless_set_palette_dots(PCFX_Headless* emu, int enabled);
int pcfx_headless_get_seek_audio_delay(PCFX_Headless* emu);
void pcfx_headless_set_adpcm_compat(PCFX_Headless* emu, int buggy_codec_mode, int suppress_reset_clicks);
int pcfx_headless_get_adpcm_buggy_codec_mode(PCFX_Headless* emu);
int pcfx_headless_get_adpcm_suppress_reset_clicks(PCFX_Headless* emu);
int pcfx_headless_get_adpcm_effective_buggy_codec(PCFX_Headless* emu);

int pcfx_headless_save_screenshot_ppm(PCFX_Headless* emu, const char* path);
/* Save the visible display as an 8-bit RGBA PNG (preferred; correct colour and
 * pitch for every build format and graphics mode). */
int pcfx_headless_save_screenshot_png(PCFX_Headless* emu, const char* path);
/* Any RGBA image as PNG, and a malloc'd copy of the visible display. */
int pcfx_headless_write_png(PCFX_Headless* emu, const char* path, const uint8_t* rgba, int width, int height);
uint8_t* pcfx_headless_copy_rgba(PCFX_Headless* emu, int* width, int* height);
int pcfx_headless_open_y4m(PCFX_Headless* emu, const char* path);
int pcfx_headless_close_y4m(PCFX_Headless* emu);
int pcfx_headless_open_wav(PCFX_Headless* emu, const char* path);
int pcfx_headless_close_wav(PCFX_Headless* emu);

/* Read one RAM word for read-only frame cadence diagnostics. Offset is from RAM start. */
int pcfx_headless_read_ram_u32(const PCFX_Headless* emu, size_t offset, uint32_t* value);
int pcfx_headless_dump_memory(PCFX_Headless* emu, const char* region, const char* path);
int pcfx_headless_save_state(PCFX_Headless* emu, const char* path);
int pcfx_headless_load_state(PCFX_Headless* emu, const char* path);

#ifdef __cplusplus
}
#endif

#endif
