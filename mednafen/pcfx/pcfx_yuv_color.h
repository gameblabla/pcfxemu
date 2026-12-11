/* HuC6261 final DAC signal conversion for PC-FX emulator display.
 *
 * The DAC receives full-range Y, U and V, with unsigned U/V biased by 128
 * (HuC6261 manual 2.8: linear 8-bit DACs, 80H colourless; 4-bit palette
 * chroma gets 0000 appended).  KING, RAINBOW and palette graphics share
 * this final conversion.
 *
 * The manual gives no RGB coefficients.  The full-range BT.601 (JPEG) YCbCr
 * inverse is used, as Mednafen does:
 *  - RAINBOW is a JPEG decoder, so its Y/U/V are JPEG Cb/Cr by definition,
 *    and games' video looks right on a console through the same DAC;
 *  - PDG's capture fit of a retail console (18,428 flat patches, Queen of
 *    Queens, 2026-12) found one chroma gain for U and V together (0.93,
 *    0.99 on BIOS graphics) with hue within 1.1 degrees.  The analog-YUV
 *    inverse used from v24 to v27 (V->R 1.140, U->B 2.032) scales U up 15%
 *    and V down 19% against it and rotates every hue;
 *  - Same Game FX's cubes against a console capture (2026-12-11).
 */
#ifndef PCFX_YUV_COLOR_H
#define PCFX_YUV_COLOR_H

#include <math.h>

typedef struct
{
 int r, g, b;
} PCFX_YUVColorOffsets;

/* The single supported final-output color transform. For the common default
 * floating-point mode (FE_TONEAREST), lrint rounds to nearest, ties-to-even.
 * The 65536-entry chroma offset table is constructed at initialization, not
 * per pixel.
 */
static inline PCFX_YUVColorOffsets PCFX_AnalogYUVOffsets(unsigned ur,
                                                         unsigned vr)
{
 const int u = (int)ur - 128;
 const int v = (int)vr - 128;
 PCFX_YUVColorOffsets out;
 out.r = (int)lrint(1.402000 * v);
 out.g = (int)lrint(-0.344136 * u - 0.714136 * v);
 out.b = (int)lrint(1.772000 * u);
 return out;
}

static inline unsigned PCFX_YUVPalettePacked(unsigned yuv844)
{
 /* Palette YUV844: zero-fill low chroma nibbles, not sign-extend or remap. */
 return ((yuv844 & 0xFF00u) << 8) |
        ((yuv844 & 0x00F0u) << 8) |
        ((yuv844 & 0x000Fu) << 4);
}
#endif
