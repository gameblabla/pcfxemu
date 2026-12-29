#include "pcfx_headless.h"

#include <stdarg.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <strings.h>
#include <stdbool.h>
#include <zlib.h>


#include "shared.h"
#include "menu.h"
#include "config.h"
#include "settings.h"
#include "pcfx_lzh.h"
#include "king.h"

void pcfx_headless_set_paths(const char* bios_dir, const char* save_dir);
void pcfx_headless_input_set_pad(uint16_t state);
void pcfx_headless_input_set_pad_player(unsigned player, uint16_t state);
uint16_t pcfx_headless_input_get_pad(void);
uint16_t pcfx_headless_input_get_pad_player(unsigned player);
void pcfx_headless_input_set_mouse(int32_t dx, int32_t dy, uint16_t buttons);
const void* pcfx_headless_video_pixels(int* width, int* height, int* pitch_pixels);
int pcfx_headless_video_bytes_per_pixel(void);
int pcfx_headless_video_pixel_format(void);
const uint16_t* pcfx_headless_video_rgb565(int* width, int* height, int* pitch_pixels);
const uint8_t* pcfx_headless_video_rgba8888(int* width, int* height, int* pitch_pixels);
void pcfx_headless_video_get_display_rect(int* x, int* y, int* width, int* height);
void pcfx_headless_video_set_width_mode(int mode);
int pcfx_headless_video_get_width_mode(void);
void pcfx_headless_video_set_analog_mode(int mode);
int pcfx_headless_video_get_analog_mode(void);
int pcfx_headless_video_field_half_line_offset(void);
const void* pcfx_headless_video_raw_pixels(int* width, int* height, int* pitch_pixels);

extern void Emu_Init(void);
extern void Load_Configuration(void);
extern void Clean(void);
void PCFX_SetHuC6273Enabled(bool enabled);
bool PCFX_GetHuC6273Enabled(void);
void PCFX_SetPreferFXGABIOS(bool enabled);
void PCFX_SetSystemMode(int mode);
void PCFX_SetHLEBIOSMode(int mode);
int PCFX_GetHLEBIOSMode(void);
bool PCFX_IsUsingHLEBIOS(void);
void PCFX_SetControllerType(uint8_t type);
uint8_t PCFX_GetControllerType(void);
void PCFX_SetControllerTypePort(unsigned port, uint8_t type);
uint8_t PCFX_GetControllerTypePort(unsigned port);
void PCFX_SoftReset(void);
void PCFX_SetBIOSPatches(uint32_t flags);
uint32_t PCFX_GetBIOSPatches(void);
void PCFX_SetCDSpeed(uint_fast32_t speed);
uint_fast32_t PCFX_GetCDSpeed(void);
void PCFX_SetSeekAudioDelay(bool enabled);
void PCFX_SetPaletteDots(bool enabled);
bool PCFX_GetSeekAudioDelay(void);
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
void PCFX_SetADPCMCompatOptions(int buggy_codec_mode, bool suppress_channel_reset_clicks);
int PCFX_GetADPCMBuggyCodecMode(void);
bool PCFX_GetADPCMEmulateBuggyCodec(void);
bool PCFX_GetADPCMSuppressChannelResetClicks(void);
#endif
extern int Load_Game_Memory(char* path);
extern int Load_PCfxBoot_Memory(char* path);
extern int Load_BIOS_Memory(void);
extern int PCFX_SwapCD(const char* path);
extern void Emulation_Run(void);
extern void Init_Video(void);
extern uint32_t Audio_Init(void);
extern void Video_Close(void);
extern void Audio_Close(void);
extern bool SaveState(char* path, uint_fast8_t state);
bool PCFX_StateSerialize(void* data, size_t size);
bool PCFX_StateUnserialize(const void* data, size_t size);
size_t PCFX_StateSerializeSize(void);
bool PCFX_StateSerializeMalloc(uint8_t **out_data, size_t *out_size);
extern char GameName_emu[256];
#include "mednafen/pcfx/rainbow.h"
#include "mednafen/cdrom/cdromif.h"
void PCFX_Headless_CoreClose(void);
uint8_t* PCFX_Headless_CoreRAM(size_t* size);
uint8_t* PCFX_Headless_CoreSaveRAM(size_t* size);
void PCFX_Headless_CoreSetFXBMP(int plugged);

struct PCFX_Headless
{
    bool initialized;
    bool loaded;
    bool enable_3d_hardware;
    uint64_t frame_count;
    uint64_t audio_frame_count;
    FILE* y4m;
    FILE* wav;
    uint64_t wav_data_bytes;
    char error[512];
    PCFX_HeadlessAudioCallback audio_callback;
    void* audio_callback_userdata;
};

static PCFX_Headless* g_active;

static int set_error(PCFX_Headless* emu, const char* fmt, ...)
{
    if(!emu)
        return 0;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(emu->error, sizeof(emu->error), fmt, ap);
    va_end(ap);
    return 0;
}

static bool file_exists(const char* path)
{
    struct stat st;
    return path && !stat(path, &st) && S_ISREG(st.st_mode);
}

static bool dir_exists(const char* path)
{
    struct stat st;
    return path && !stat(path, &st) && S_ISDIR(st.st_mode);
}

static bool has_huexe_extension(const char* path)
{
    if(!path)
        return false;
    const char* dot = strrchr(path, '.');
    return dot && (!strcasecmp(dot, ".ex") || !strcasecmp(dot, ".exe"));
}

static bool resolve_homebrew_path(const char* input, char* out, size_t out_size)
{
    if(!input || !out || out_size == 0)
        return false;
    if(CDIF_IsPhysicalPath_C(input) || file_exists(input))
    {
        snprintf(out, out_size, "%s", input);
        return true;
    }
    if(!dir_exists(input))
        return false;

    DIR* dp = opendir(input);
    if(!dp)
        return false;
    char best[1024];
    best[0] = 0;
    struct dirent* ent = NULL;
    while((ent = readdir(dp)))
    {
        if(ent->d_name[0] == '.')
            continue;
        if(!has_huexe_extension(ent->d_name))
            continue;
        char candidate[1024];
        snprintf(candidate, sizeof(candidate), "%s/%s", input, ent->d_name);
        if(file_exists(candidate) && (!best[0] || strcmp(candidate, best) < 0))
            snprintf(best, sizeof(best), "%s", candidate);
    }
    closedir(dp);
    if(!best[0])
        return false;
    snprintf(out, out_size, "%s", best);
    return true;
}

static void make_game_name(const char* path)
{
    const char* slash = strrchr(path, '/');
#ifdef _WIN32
    const char* bslash = strrchr(path, '\\');
    if(!slash || (bslash && bslash > slash)) slash = bslash;
#endif
    const char* base = slash ? slash + 1 : path;
    snprintf(GameName_emu, sizeof(GameName_emu), "%.*s", (int)sizeof(GameName_emu) - 1, base ? base : "pcfx");
}

static void rgb565_to_rgb(uint16_t p, uint8_t* r, uint8_t* g, uint8_t* b)
{
    *r = (uint8_t)((((p >> 11) & 0x1f) * 255 + 15) / 31);
    *g = (uint8_t)((((p >> 5) & 0x3f) * 255 + 31) / 63);
    *b = (uint8_t)(((p & 0x1f) * 255 + 15) / 31);
}

static uint8_t clamp_u8(int v)
{
    if(v < 0) return 0;
    if(v > 255) return 255;
    return (uint8_t)v;
}

static int write_y4m_frame(PCFX_Headless* emu)
{
    if(!emu || !emu->y4m)
        return 1;

    int w = 0, h = 0, pitch = 0;
    const uint16_t* pix = pcfx_headless_video_rgb565(&w, &h, &pitch);
    if(!pix)
        return set_error(emu, "no video buffer available");

    if(fputs("FRAME\n", emu->y4m) < 0)
        return set_error(emu, "failed to write Y4M frame marker");

    const size_t plane_size = (size_t)w * (size_t)h;
    uint8_t* y = (uint8_t*)malloc(plane_size * 3);
    if(!y)
        return set_error(emu, "out of memory writing Y4M frame");
    uint8_t* u = y + plane_size;
    uint8_t* v = u + plane_size;

    for(int yy = 0; yy < h; yy++)
    {
        for(int xx = 0; xx < w; xx++)
        {
            uint8_t r, g, b;
            rgb565_to_rgb(pix[yy * pitch + xx], &r, &g, &b);
            const size_t off = (size_t)yy * (size_t)w + (size_t)xx;
            y[off] = clamp_u8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
            u[off] = clamp_u8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            v[off] = clamp_u8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
    }

    bool ok = fwrite(y, 1, plane_size * 3, emu->y4m) == plane_size * 3;
    free(y);
    if(!ok)
        return set_error(emu, "failed to write Y4M frame payload");
    return 1;
}

static void put_le16(FILE* fp, uint16_t v)
{
    fputc(v & 0xff, fp);
    fputc((v >> 8) & 0xff, fp);
}

static void put_le32(FILE* fp, uint32_t v)
{
    fputc(v & 0xff, fp);
    fputc((v >> 8) & 0xff, fp);
    fputc((v >> 16) & 0xff, fp);
    fputc((v >> 24) & 0xff, fp);
}

static void write_wav_header(FILE* fp, uint64_t data_bytes)
{
    const uint32_t clipped_data = data_bytes > 0xffffffffULL ? 0xffffffffU : (uint32_t)data_bytes;
    const uint32_t riff_size = clipped_data > 0xfffffff7U ? 0xffffffffU : clipped_data + 36U;
    fseek(fp, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, fp);
    put_le32(fp, riff_size);
    fwrite("WAVEfmt ", 1, 8, fp);
    put_le32(fp, 16);
    put_le16(fp, 1);       // PCM
    put_le16(fp, 2);       // stereo
    put_le32(fp, SOUND_OUTPUT_FREQUENCY);
    put_le32(fp, SOUND_OUTPUT_FREQUENCY * 2 * 2);
    put_le16(fp, 4);       // block align
    put_le16(fp, 16);      // bits
    fwrite("data", 1, 4, fp);
    put_le32(fp, clipped_data);
}

void pcfx_headless_audio_write(const int16_t* samples, uint32_t frames)
{
    PCFX_Headless* emu = g_active;
    if(!emu || !samples || !frames)
        return;
    emu->audio_frame_count += frames;
    if(emu->audio_callback)
        emu->audio_callback(emu->audio_callback_userdata, samples, frames);
    if(emu->wav)
    {
        const size_t bytes = (size_t)frames * 2u * sizeof(int16_t);
        fwrite(samples, 1, bytes, emu->wav);
        emu->wav_data_bytes += bytes;
    }
}

PCFX_Headless* pcfx_headless_create(const PCFX_HeadlessConfig* config)
{
    if(g_active)
        return NULL;

    PCFX_Headless* emu = (PCFX_Headless*)calloc(1, sizeof(PCFX_Headless));
    if(!emu)
        return NULL;

    const char* bios_dir = (config && config->bios_dir) ? config->bios_dir : ".";
    const char* save_dir = (config && config->save_dir) ? config->save_dir : bios_dir;
    pcfx_headless_set_paths(bios_dir, save_dir);
    emu->enable_3d_hardware = !(config && config->disable_3d_hardware);
    PCFX_SetHuC6273Enabled(emu->enable_3d_hardware);
    PCFX_SetSystemMode(config ? config->prefer_fxga_bios : 0);
    PCFX_SetHLEBIOSMode(config ? config->hle_bios : 0);
    pcfx_headless_set_bios_patches(emu, config ? config->bios_patch_flags : 0u);
    pcfx_headless_set_cd_speed(emu, (config && config->cd_speed) ? (uint32_t)config->cd_speed : 2u);
    PCFX_SetSeekAudioDelay(!(config && config->disable_seek_audio_delay));
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
    pcfx_headless_set_adpcm_compat(emu,
        config ? config->adpcm_buggy_codec_mode : PCFX_ADPCM_BUGGY_AUTO,
        config ? config->adpcm_suppress_reset_clicks : 1);
#endif

    g_active = emu;
    Emu_Init();
    Init_Video();
    Audio_Init();
    emu->initialized = true;
    return emu;
}

void pcfx_headless_destroy(PCFX_Headless* emu)
{
    if(!emu)
        return;
    pcfx_headless_close_y4m(emu);
    pcfx_headless_close_wav(emu);
    KING_SetIllegalColorCheck(false);
    if(emu->initialized)
    {
        if(emu->loaded)
            Clean();
        PCFX_Headless_CoreClose();
        Audio_Close();
        Video_Close();
    }
    if(g_active == emu)
        g_active = NULL;
    free(emu);
}

int pcfx_headless_boot_bios(PCFX_Headless* emu)
{
    if(!emu)
        return 0;
    if(emu != g_active)
        return set_error(emu, "this build supports one active emulator instance at a time");
    make_game_name("PC-FXGA BIOS");
    if(!Load_BIOS_Memory())
        return set_error(emu, "failed to boot BIOS from --bios-dir: %s", home_path);
    Load_Configuration();
    emu->loaded = true;
    return 1;
}

int pcfx_headless_load_cd(PCFX_Headless* emu, const char* cd_path)
{
    if(!emu)
        return 0;
    if(emu != g_active)
        return set_error(emu, "this build supports one active emulator instance at a time");
    if(!cd_path || !cd_path[0])
        return pcfx_headless_boot_bios(emu);
    char resolved_path[1024];
    const char* name_path = NULL;
#if !defined(PCFX_WASM)
    /* LZH/LHA archive (PC-FXGA programs with their data files): unpack to
     * <save dir>/lzhmedia_<archive> and load the disc image or executable
     * found in it; the archive name stays the game name. */
    char extracted[4096];
    if(PCFX_LzhIsArchivePath(cd_path))
    {
        char dest[4096], id[256], err[512];
        const char* base = strrchr(cd_path, '/');
#ifdef _WIN32
        const char* bs = strrchr(cd_path, '\\');
        if(!base || (bs && bs > base)) base = bs;
#endif
        snprintf(id, sizeof(id), "%s", base ? base + 1 : cd_path);
        char* dot = strrchr(id, '.');
        if(dot && dot != id) *dot = 0;
        snprintf(dest, sizeof(dest), "%s/lzhmedia_%s", save_path[0] ? save_path : ".", id);
        if(!PCFX_LzhExtractMedia(cd_path, dest, extracted, sizeof(extracted), err, sizeof(err)))
            return set_error(emu, "%s: %s", cd_path, err);
        name_path = cd_path;
        cd_path = extracted;
    }
#endif
    if(!resolve_homebrew_path(cd_path, resolved_path, sizeof(resolved_path)))
        return set_error(emu, "game path is not a regular file or a directory containing .EX/.EXE: %s", cd_path ? cd_path : "(null)");
    make_game_name(name_path ? name_path : resolved_path);
    if(!Load_Game_Memory(resolved_path))
        return set_error(emu, "failed to load game or BIOS from --bios-dir: %s", home_path);
    Load_Configuration();
    emu->loaded = true;
    return 1;
}

int pcfx_headless_load_pcfxboot(PCFX_Headless* emu, const char* boot_path)
{
    if(!emu)
        return 0;
    if(emu != g_active)
        return set_error(emu, "this build supports one active emulator instance at a time");
    char resolved_path[1024];
    if(!resolve_homebrew_path(boot_path, resolved_path, sizeof(resolved_path)))
        return set_error(emu, "PCFXBoot path is not a regular file: %s", boot_path ? boot_path : "(null)");
    make_game_name(resolved_path);
    if(!Load_PCfxBoot_Memory(resolved_path))
        return set_error(emu, "failed to load raw PCFXBoot image or BIOS from --bios-dir: %s", home_path);
    Load_Configuration();
    emu->loaded = true;
    return 1;
}

int pcfx_headless_swap_disc(PCFX_Headless* emu, const char* cd_path)
{
    if(!emu || !emu->loaded)
        return set_error(emu, "no running CD machine to swap");
    if(emu != g_active)
        return set_error(emu, "this build supports one active emulator instance at a time");
    char resolved_path[1024];
    if(!cd_path || (!CDIF_IsPhysicalPath_C(cd_path) && !file_exists(cd_path)))
        return set_error(emu, "swap-disc path is not a regular file or physical CD selector: %s", cd_path ? cd_path : "(null)");
    snprintf(resolved_path, sizeof(resolved_path), "%s", cd_path);
    if(!PCFX_SwapCD(resolved_path))
        return set_error(emu, "failed to swap virtual CD to: %s", resolved_path);
    make_game_name(resolved_path);
    emu->audio_frame_count = 0;
    return 1;
}


void pcfx_headless_set_audio_callback(PCFX_Headless* emu, PCFX_HeadlessAudioCallback callback, void* userdata)
{
    if(!emu)
        return;
    emu->audio_callback = callback;
    emu->audio_callback_userdata = userdata;
}

int pcfx_headless_run_frame(PCFX_Headless* emu)
{
    if(!emu || !emu->loaded)
        return set_error(emu, "no CD loaded");
    Emulation_Run();
    emu->frame_count++;
    if(emu->y4m && !write_y4m_frame(emu))
        return 0;
    return 1;
}

int pcfx_headless_run_frames(PCFX_Headless* emu, uint64_t frames)
{
    for(uint64_t i = 0; i < frames; i++)
        if(!pcfx_headless_run_frame(emu))
            return 0;
    return 1;
}

void pcfx_headless_set_pad(PCFX_Headless* emu, unsigned player, uint16_t buttons)
{
    (void)emu;
    pcfx_headless_input_set_pad_player(player, buttons);
}

uint16_t pcfx_headless_get_pad(PCFX_Headless* emu, unsigned player)
{
    (void)emu;
    return pcfx_headless_input_get_pad_player(player);
}

void pcfx_headless_set_mouse(PCFX_Headless* emu, int32_t dx, int32_t dy, uint16_t buttons)
{
    (void)emu;
    pcfx_headless_input_set_mouse(dx, dy, buttons);
}

void pcfx_headless_set_controller_type(PCFX_Headless* emu, uint8_t type)
{
    (void)emu;
    PCFX_SetControllerType(type == 1 ? 1 : 0);
}

uint8_t pcfx_headless_get_controller_type(PCFX_Headless* emu)
{
    (void)emu;
    return PCFX_GetControllerType();
}

void pcfx_headless_set_controller_type_port(PCFX_Headless* emu, unsigned port, uint8_t type)
{
    (void)emu;
    PCFX_SetControllerTypePort(port, type == 1 ? 1 : 0);
}

void pcfx_headless_set_fxbmp(PCFX_Headless* emu, int plugged)
{
    (void)emu;
    PCFX_Headless_CoreSetFXBMP(plugged);
}

uint8_t pcfx_headless_get_controller_type_port(PCFX_Headless* emu, unsigned port)
{
    (void)emu;
    return PCFX_GetControllerTypePort(port);
}

int pcfx_headless_soft_reset(PCFX_Headless* emu)
{
    if(!emu || !emu->loaded)
        return set_error(emu, "no system loaded");
    PCFX_SoftReset();
    emu->frame_count = 0;
    return 1;
}

void pcfx_headless_set_horizontal_width_mode(PCFX_Headless* emu, int mode)
{
    (void)emu;
    pcfx_headless_video_set_width_mode(mode);
}

int pcfx_headless_get_horizontal_width_mode(PCFX_Headless* emu)
{
    (void)emu;
    return pcfx_headless_video_get_width_mode();
}

void pcfx_headless_set_vdc_phase(PCFX_Headless* emu, int ticks)
{
    (void)emu;
    KING_SetVDCHSyncPhase(ticks);
}
int pcfx_headless_get_vdc_phase(PCFX_Headless* emu)
{
    (void)emu;
    return KING_GetVDCHSyncPhase();
}
void pcfx_headless_set_analog_mode(PCFX_Headless* emu, int mode)
{
    (void)emu;
    pcfx_headless_video_set_analog_mode(mode);
}
void pcfx_headless_set_chroma_filter(PCFX_Headless* emu, int on)
{
    (void)emu;
    KING_SetChromaFilter(on != 0);
    pcfx_headless_video_set_analog_mode(pcfx_headless_video_get_analog_mode());
}
int pcfx_headless_get_chroma_filter(PCFX_Headless* emu)
{
    (void)emu;
    return KING_GetChromaFilter() ? 1 : 0;
}
int pcfx_headless_get_analog_mode(PCFX_Headless* emu)
{
    (void)emu;
    return pcfx_headless_video_get_analog_mode();
}

int pcfx_headless_set_illegal_color_check(PCFX_Headless* emu, int enabled)
{
    (void)emu;
    return KING_SetIllegalColorCheck(enabled != 0) ? 1 : 0;
}

static PCFX_HeadlessIllegalColor illegal_color(uint32_t yuv, uint64_t pixels)
{
    PCFX_HeadlessIllegalColor c;
    int rgb[3];
    c.yuv = yuv;
    c.excess = KING_IllegalColorExcess(yuv, rgb);
    c.r = rgb[0];
    c.g = rgb[1];
    c.b = rgb[2];
    c.pixels = pixels;
    return c;
}

void pcfx_headless_take_illegal_colors(PCFX_Headless* emu, PCFX_HeadlessIllegalFrame* out)
{
    static const char* const layers[8] = {
        "backdrop", "KING BG0", "KING BG1", "KING BG2", "KING BG3", "VDC BG", "VDC sprites", "RAINBOW"
    };
    KING_IllegalColors k;
    (void)emu;
    KING_TakeIllegalColors(&k);
    out->pixels = k.pixels;
    out->worst = illegal_color(k.yuv, 0);
    out->layer = layers[k.layer & 7];
    out->x = k.x;
    out->line = k.line;
    out->width = k.width;
}

size_t pcfx_headless_top_illegal_colors(PCFX_Headless* emu, PCFX_HeadlessIllegalColor* out, size_t max)
{
    const uint32* counts = KING_GetIllegalColorCounts();
    size_t all = 0, have = 0;
    (void)emu;
    if(!counts)
        return 0;
    for(uint32_t yuv = 0; yuv < (1u << 24); yuv++)
    {
        size_t at;
        if(!counts[yuv])
            continue;
        all++;
        if(have < max)
            have++;
        else if(!max || counts[yuv] <= out[max - 1].pixels)
            continue;
        for(at = have - 1; at && out[at - 1].pixels < counts[yuv]; at--)
            out[at] = out[at - 1];
        out[at] = illegal_color(yuv, counts[yuv]);
    }
    return all;
}

int pcfx_headless_get_field_half_line_offset(PCFX_Headless* emu)
{
    (void)emu;
    return pcfx_headless_video_field_half_line_offset();
}

const void* pcfx_headless_get_raw_pixels(const PCFX_Headless* emu,
        int* width, int* height, int* pitch_pixels)
{
    (void)emu;
    return pcfx_headless_video_raw_pixels(width, height, pitch_pixels);
}

const void* pcfx_headless_get_pixels(const PCFX_Headless* emu, int* width, int* height, int* pitch_pixels, int* pixel_format, int* bytes_per_pixel)
{
    (void)emu;
    if(pixel_format) *pixel_format = pcfx_headless_video_pixel_format();
    if(bytes_per_pixel) *bytes_per_pixel = pcfx_headless_video_bytes_per_pixel();
    return pcfx_headless_video_pixels(width, height, pitch_pixels);
}

const uint16_t* pcfx_headless_get_rgb565(const PCFX_Headless* emu, int* width, int* height, int* pitch_pixels)
{
    (void)emu;
    return pcfx_headless_video_rgb565(width, height, pitch_pixels);
}

void pcfx_headless_get_display_rect(const PCFX_Headless* emu, int* x, int* y, int* width, int* height)
{
    (void)emu;
    pcfx_headless_video_get_display_rect(x, y, width, height);
}

uint64_t pcfx_headless_frame_count(const PCFX_Headless* emu)
{
    return emu ? emu->frame_count : 0;
}

uint64_t pcfx_headless_audio_frame_count(const PCFX_Headless* emu)
{
    return emu ? emu->audio_frame_count : 0;
}

const char* pcfx_headless_last_error(const PCFX_Headless* emu)
{
    return (emu && emu->error[0]) ? emu->error : "";
}

int pcfx_headless_using_fast_video(const PCFX_Headless* emu)
{
    (void)emu;
    return RAINBOW_IsFastBackend() ? 1 : 0;
}

int pcfx_headless_3d_hardware_enabled(const PCFX_Headless* emu)
{
    return emu ? (emu->enable_3d_hardware ? 1 : 0) : (PCFX_GetHuC6273Enabled() ? 1 : 0);
}

void pcfx_headless_set_bios_patches(PCFX_Headless* emu, uint32_t flags)
{
    (void)emu;
    PCFX_SetBIOSPatches(flags);
}

void pcfx_headless_set_hle_bios(PCFX_Headless* emu, int mode)
{
    (void)emu;
    PCFX_SetHLEBIOSMode(mode);
}

int pcfx_headless_get_hle_bios(PCFX_Headless* emu)
{
    (void)emu;
    return PCFX_GetHLEBIOSMode();
}

int pcfx_headless_is_using_hle_bios(const PCFX_Headless* emu)
{
    (void)emu;
    return PCFX_IsUsingHLEBIOS() ? 1 : 0;
}

uint32_t pcfx_headless_get_bios_patches(PCFX_Headless* emu)
{
    (void)emu;
    return PCFX_GetBIOSPatches();
}

void pcfx_headless_set_cd_speed(PCFX_Headless* emu, uint32_t speed)
{
    (void)emu;
    if(speed != 1u && speed != 2u && speed != 4u && speed != 8u && speed != 16u)
        speed = 2u;
    PCFX_SetCDSpeed((uint_fast32_t)speed);
}

uint32_t pcfx_headless_get_cd_speed(PCFX_Headless* emu)
{
    (void)emu;
    return (uint32_t)PCFX_GetCDSpeed();
}

void pcfx_headless_set_palette_dots(PCFX_Headless* emu, int enabled)
{
    (void)emu;
    PCFX_SetPaletteDots(enabled != 0);
}

void pcfx_headless_set_seek_audio_delay(PCFX_Headless* emu, int enabled)
{
    (void)emu;
    PCFX_SetSeekAudioDelay(enabled != 0);
}

int pcfx_headless_get_seek_audio_delay(PCFX_Headless* emu)
{
    (void)emu;
    return PCFX_GetSeekAudioDelay() ? 1 : 0;
}

void pcfx_headless_set_adpcm_compat(PCFX_Headless* emu, int buggy_codec_mode, int suppress_reset_clicks)
{
    (void)emu;
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
    if(buggy_codec_mode < PCFX_ADPCM_BUGGY_AUTO || buggy_codec_mode > PCFX_ADPCM_BUGGY_ON)
        buggy_codec_mode = PCFX_ADPCM_BUGGY_AUTO;
    PCFX_SetADPCMCompatOptions(buggy_codec_mode, suppress_reset_clicks != 0);
#else
    (void)buggy_codec_mode;
    (void)suppress_reset_clicks;
#endif
}

int pcfx_headless_get_adpcm_buggy_codec_mode(PCFX_Headless* emu)
{
    (void)emu;
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
    return PCFX_GetADPCMBuggyCodecMode();
#else
    return PCFX_ADPCM_BUGGY_AUTO;
#endif
}

int pcfx_headless_get_adpcm_suppress_reset_clicks(PCFX_Headless* emu)
{
    (void)emu;
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
    return PCFX_GetADPCMSuppressChannelResetClicks() ? 1 : 0;
#else
    return 1;
#endif
}

int pcfx_headless_get_adpcm_effective_buggy_codec(PCFX_Headless* emu)
{
    (void)emu;
#ifdef PCFX_ADPCM_COMPAT_OPTIONS
    return PCFX_GetADPCMEmulateBuggyCodec() ? 1 : 0;
#else
    return 0;
#endif
}

int pcfx_headless_save_screenshot_ppm(PCFX_Headless* emu, const char* path)
{
    if(!emu || !path)
        return 0;
    int w = 0, h = 0, pitch = 0;
    const uint16_t* pix = pcfx_headless_video_rgb565(&w, &h, &pitch);
    if(!pix)
        return set_error(emu, "no video buffer available");
    int rx = 0, ry = 0, rw = w, rh = h;
    pcfx_headless_video_get_display_rect(&rx, &ry, &rw, &rh);
    if(rx < 0 || ry < 0 || rw <= 0 || rh <= 0 || rx + rw > w || ry + rh > h)
    {
        rx = 0; ry = 0; rw = w; rh = h;
    }
    FILE* fp = fopen(path, "wb");
    if(!fp)
        return set_error(emu, "failed to open screenshot for write: %s", path);
    fprintf(fp, "P6\n%d %d\n255\n", rw, rh);
    for(int yy = 0; yy < rh; yy++)
    {
        for(int xx = 0; xx < rw; xx++)
        {
            uint8_t rgb[3];
            rgb565_to_rgb(pix[(ry + yy) * pitch + (rx + xx)], &rgb[0], &rgb[1], &rgb[2]);
            fwrite(rgb, 1, 3, fp);
        }
    }
    const bool ok = !ferror(fp);
    fclose(fp);
    if(!ok)
        return set_error(emu, "failed while writing screenshot: %s", path);
    return 1;
}

static void png_put_u32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Write one PNG chunk (length, type, data, CRC32-of-type-and-data). */
static int png_write_chunk(FILE* fp, const char type[4], const uint8_t* data, size_t len)
{
    uint8_t hdr[4];
    png_put_u32(hdr, (uint32_t)len);
    if(fwrite(hdr, 1, 4, fp) != 4) return 0;
    if(fwrite(type, 1, 4, fp) != 4) return 0;
    if(len && fwrite(data, 1, len, fp) != len) return 0;

    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, (const Bytef*)type, 4);
    if(len) crc = crc32(crc, (const Bytef*)data, (uInt)len);
    uint8_t crcbe[4];
    png_put_u32(crcbe, (uint32_t)crc);
    return fwrite(crcbe, 1, 4, fp) == 4;
}

static int write_png(PCFX_Headless* emu, const char* path, const uint8_t* rgba, int rw, int rh, int pitch)
{
    /* Raw image for zlib: each scanline is a filter byte (0 = None) followed by
     * rw RGBA pixels, cropped from the pitch-wide source. */
    const size_t raw_stride = (size_t)rw * 4u + 1u;
    const size_t raw_size = raw_stride * (size_t)rh;
    uint8_t* raw = (uint8_t*)malloc(raw_size);
    if(!raw)
        return set_error(emu, "out of memory writing screenshot");
    for(int yy = 0; yy < rh; yy++)
    {
        uint8_t* row = raw + (size_t)yy * raw_stride;
        row[0] = 0;
        memcpy(row + 1, rgba + (size_t)yy * (size_t)pitch * 4u, (size_t)rw * 4u);
    }

    uLongf comp_len = compressBound((uLong)raw_size);
    uint8_t* comp = (uint8_t*)malloc(comp_len);
    if(!comp)
    {
        free(raw);
        return set_error(emu, "out of memory writing screenshot");
    }
    if(compress2(comp, &comp_len, raw, (uLong)raw_size, Z_BEST_SPEED) != Z_OK)
    {
        free(raw);
        free(comp);
        return set_error(emu, "screenshot compression failed");
    }
    free(raw);

    FILE* fp = fopen(path, "wb");
    if(!fp)
    {
        free(comp);
        return set_error(emu, "failed to open screenshot for write: %s", path);
    }

    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    int ok = fwrite(sig, 1, 8, fp) == 8;

    uint8_t ihdr[13];
    png_put_u32(ihdr + 0, (uint32_t)rw);
    png_put_u32(ihdr + 4, (uint32_t)rh);
    ihdr[8] = 8;   /* bit depth */
    ihdr[9] = 6;   /* colour type: truecolour with alpha (RGBA) */
    ihdr[10] = 0;  /* compression: deflate */
    ihdr[11] = 0;  /* filter method */
    ihdr[12] = 0;  /* interlace: none */
    ok = ok && png_write_chunk(fp, "IHDR", ihdr, sizeof(ihdr));
    ok = ok && png_write_chunk(fp, "IDAT", comp, (size_t)comp_len);
    ok = ok && png_write_chunk(fp, "IEND", NULL, 0);

    free(comp);
    if(ferror(fp))
        ok = 0;
    if(fclose(fp) != 0)
        ok = 0;
    if(!ok)
        return set_error(emu, "failed while writing screenshot: %s", path);
    return 1;
}

/* Save the visible display area as an 8-bit RGBA PNG.  Colour is taken through
 * the format-agnostic RGBA accessor, so it is correct for every build format
 * (RGB565, RGBA8888, ...) and every graphics mode (PC-FX BIOS, Doom, ...); the
 * display rect crops out of the 512-wide framebuffer so the pitch is honoured. */
int pcfx_headless_save_screenshot_png(PCFX_Headless* emu, const char* path)
{
    if(!emu || !path)
        return 0;
    int w = 0, h = 0, pitch = 0;
    const uint8_t* rgba = pcfx_headless_video_rgba8888(&w, &h, &pitch);
    if(!rgba)
        return set_error(emu, "no video buffer available");
    int rx = 0, ry = 0, rw = w, rh = h;
    pcfx_headless_video_get_display_rect(&rx, &ry, &rw, &rh);
    if(rx < 0 || ry < 0 || rw <= 0 || rh <= 0 || rx + rw > w || ry + rh > h)
    {
        rx = 0; ry = 0; rw = w; rh = h;
    }

    return write_png(emu, path, rgba + ((size_t)ry * (size_t)pitch + (size_t)rx) * 4u, rw, rh, pitch);
}

int pcfx_headless_write_png(PCFX_Headless* emu, const char* path, const uint8_t* rgba, int width, int height)
{
    return emu && path && rgba && width > 0 && height > 0 && write_png(emu, path, rgba, width, height, width);
}

uint8_t* pcfx_headless_copy_rgba(PCFX_Headless* emu, int* width, int* height)
{
    int w = 0, h = 0, pitch = 0;
    const uint8_t* rgba = emu ? pcfx_headless_video_rgba8888(&w, &h, &pitch) : NULL;
    int rx = 0, ry = 0, rw = w, rh = h;
    if(!rgba) return NULL;
    pcfx_headless_video_get_display_rect(&rx, &ry, &rw, &rh);
    if(rx < 0 || ry < 0 || rw <= 0 || rh <= 0 || rx + rw > w || ry + rh > h) { rx = 0; ry = 0; rw = w; rh = h; }
    uint8_t* out = (uint8_t*)malloc((size_t)rw * (size_t)rh * 4u);
    if(!out) return NULL;
    for(int y = 0; y < rh; y++)
        memcpy(out + (size_t)y * (size_t)rw * 4u, rgba + ((size_t)(ry + y) * (size_t)pitch + (size_t)rx) * 4u, (size_t)rw * 4u);
    *width = rw; *height = rh;
    return out;
}

int pcfx_headless_open_y4m(PCFX_Headless* emu, const char* path)
{
    if(!emu || !path)
        return 0;
    pcfx_headless_close_y4m(emu);
    emu->y4m = fopen(path, "wb");
    if(!emu->y4m)
        return set_error(emu, "failed to open Y4M for write: %s", path);
    int w = 0, h = 0, pitch = 0;
    pcfx_headless_video_rgb565(&w, &h, &pitch);
    fprintf(emu->y4m, "YUV4MPEG2 W%d H%d F60000:1001 Ip A1:1 C444\n", w, h);
    return ferror(emu->y4m) ? set_error(emu, "failed to write Y4M header: %s", path) : 1;
}

int pcfx_headless_close_y4m(PCFX_Headless* emu)
{
    if(!emu || !emu->y4m)
        return 1;
    const int ret = fclose(emu->y4m);
    emu->y4m = NULL;
    return ret == 0 ? 1 : set_error(emu, "failed to close Y4M file");
}

int pcfx_headless_open_wav(PCFX_Headless* emu, const char* path)
{
    if(!emu || !path)
        return 0;
    pcfx_headless_close_wav(emu);
    emu->wav = fopen(path, "wb+");
    if(!emu->wav)
        return set_error(emu, "failed to open WAV for write: %s", path);
    emu->wav_data_bytes = 0;
    write_wav_header(emu->wav, 0);
    fseek(emu->wav, 44, SEEK_SET);
    return 1;
}

int pcfx_headless_close_wav(PCFX_Headless* emu)
{
    if(!emu || !emu->wav)
        return 1;
    write_wav_header(emu->wav, emu->wav_data_bytes);
    const int ret = fclose(emu->wav);
    emu->wav = NULL;
    return ret == 0 ? 1 : set_error(emu, "failed to close WAV file");
}

int pcfx_headless_read_ram_u32(const PCFX_Headless* emu, size_t offset, uint32_t* value)
{
    size_t size = 0;
    const uint8_t* ram = emu ? PCFX_Headless_CoreRAM(&size) : NULL;
    if(!ram || !value || offset > size || size - offset < 4) return 0;
    *value = (uint32_t)ram[offset] | ((uint32_t)ram[offset+1]<<8) |
             ((uint32_t)ram[offset+2]<<16) | ((uint32_t)ram[offset+3]<<24);
    return 1;
}

int pcfx_headless_dump_memory(PCFX_Headless* emu, const char* region, const char* path)
{
    if(!emu || !region || !path)
        return 0;
    const uint8_t* data = NULL;
    size_t size = 0;
    uint8_t* owned = NULL;

    if(!strcmp(region, "ram"))
        data = PCFX_Headless_CoreRAM(&size);
    else if(!strcmp(region, "saveram") || !strcmp(region, "bram"))
        data = PCFX_Headless_CoreSaveRAM(&size);
    else if(!strcmp(region, "state"))
    {
        if(!PCFX_StateSerializeMalloc(&owned, &size) || !owned || !size)
        {
            free(owned);
            return set_error(emu, "state serialization failed");
        }
        data = owned;
    }
    else
        return set_error(emu, "unknown memory region '%s' (supported: ram, saveram, state)", region);

    if(!data || !size)
    {
        free(owned);
        return set_error(emu, "memory region '%s' is unavailable", region);
    }

    FILE* fp = fopen(path, "wb");
    if(!fp)
    {
        free(owned);
        return set_error(emu, "failed to open memory dump for write: %s", path);
    }
    const bool ok = fwrite(data, 1, size, fp) == size;
    fclose(fp);
    free(owned);
    if(!ok)
        return set_error(emu, "failed while writing memory dump: %s", path);
    return 1;
}

int pcfx_headless_save_state(PCFX_Headless* emu, const char* path)
{
    if(!emu || !path)
        return 0;
    char mutable_path[1024];
    snprintf(mutable_path, sizeof(mutable_path), "%s", path);
    if(!SaveState(mutable_path, 0))
        return set_error(emu, "failed to save state: %s", path);
    return 1;
}

int pcfx_headless_load_state(PCFX_Headless* emu, const char* path)
{
    if(!emu || !path)
        return 0;
    if(!file_exists(path))
        return set_error(emu, "state file does not exist: %s", path);
    char mutable_path[1024];
    snprintf(mutable_path, sizeof(mutable_path), "%s", path);
    if(!SaveState(mutable_path, 1))
        return set_error(emu, "failed to load state: %s", path);
    return 1;
}
