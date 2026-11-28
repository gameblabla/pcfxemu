#ifndef VIDEO_BLIT_H
#define VIDEO_BLIT_H

#include <stdint.h>
#include "surface.h"

#define HOST_WIDTH_RESOLUTION 1024
#define HOST_HEIGHT_RESOLUTION 480
#define BACKBUFFER_WIDTH_RESOLUTION 1024
#define BACKBUFFER_HEIGHT_RESOLUTION 480

#ifdef __cplusplus
extern "C" {
#endif

extern const uint32_t internal_pitch;
extern MDFN_Pixel* __restrict__ internal_pix;

void Init_Video(void);
void Set_Video_Menu(void);
void Set_Video_InGame(void);
void Video_Close(void);
void Update_Video_Menu(void);
void Update_Video_Ingame(void);
void Clear_Video(void);

void pcfx_headless_video_set_full_width(int full_width);
void pcfx_headless_video_set_interlaced(int interlaced);
/* Last actually mixed field, not next-field TETSU status at vertical rollover. */
void pcfx_headless_video_note_field(int odd);
int pcfx_headless_video_last_field_is_odd(void);
/* Interlaced: the framebuffer rows (0 even, 1 odd) a field's lines go to, and those of the last mixed field. */
int pcfx_headless_video_field_row(int odd);
int pcfx_headless_video_last_field_row(void);
int pcfx_headless_video_is_interlaced(void);
void pcfx_headless_video_set_display_width(int width);
/* Output: 0=auto native dots with mixed-clock preservation (default),
 * 1=force 256/341 dots, 2=1024 ticks in 7MHz mode. */
void pcfx_headless_video_set_width_mode(int mode);
int pcfx_headless_video_get_width_mode(void);
/* Approximate bandwidth filter, presentation only. Raw mixer stays untouched. */
void pcfx_headless_video_set_analog_mode(int mode);
int pcfx_headless_video_get_analog_mode(void);
/* +0.5 field-line spacing for the field on the lower rows (the odd field). */
int pcfx_headless_video_field_half_line_offset(void);
const MDFN_Pixel* pcfx_headless_video_raw_pixels(int* width, int* height, int* pitch_pixels);
const MDFN_Pixel* pcfx_headless_video_pixels(int* width, int* height, int* pitch_pixels);
int pcfx_headless_video_bytes_per_pixel(void);
int pcfx_headless_video_pixel_format(void);
const uint16_t* pcfx_headless_video_rgb565(int* width, int* height, int* pitch_pixels);
/* Full framebuffer as tightly-packed 8-bit R,G,B,A bytes (4 per pixel), correct
 * for any compiled pixel format.  pitch_pixels is in pixels; stride is 4x that. */
const uint8_t* pcfx_headless_video_rgba8888(int* width, int* height, int* pitch_pixels);
void pcfx_headless_video_get_display_rect(int* x, int* y, int* w, int* h);

#ifdef __cplusplus
}
#endif

#endif
